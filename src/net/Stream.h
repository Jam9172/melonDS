/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/
#ifndef STREAM_H
#define STREAM_H

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "types.h"

// Streamed multiplayer: the host runs every player's console, so the consoles
// can talk to each other at full speed over LocalMP. Each guest is only sent
// its own console's screens and sound, and sends back its buttons and touches.
// Network latency then delays a guest's input instead of slowing the game down.

struct _ENetHost;
struct _ENetPeer;

namespace melonDS
{

const int kStreamPort = 7065;
const int kStreamMaxGuests = 3;
const int kStreamPixels = 256 * 192 * 2;
const int kStreamAudioRate = 48000;

struct StreamInput
{
    u32 Keys = 0xFFF; // a clear bit is a pressed button
    bool Touch = false;
    u8 X = 0, Y = 0;
    u8 Mic = 0; // how loud the guest is blowing or talking
};

// one image: both screens as RGB565, top screen first
struct StreamImage
{
    u32 ID = 0;
    std::vector<u16> Pixels;
};

class StreamServer
{
public:
    struct Event
    {
        enum { Joined, Left } Type;
        int Slot;
        std::string Name;
    };

    struct GuestInfo
    {
        int Slot;
        std::string Name;
        int Ping;
        int Kbps;
        int FPS;
    };

    ~StreamServer() { Stop(); }

    bool Start(int port = kStreamPort);
    void Stop();
    bool IsRunning() const { return Running; }

    // UI thread
    bool PollEvent(Event& ev);
    std::vector<GuestInfo> GetGuests();
    void Kick(int slot);
    // guests who rejoin get their old slot back, until it is forgotten
    void Forget(int slot);

    // emulator threads
    StreamInput GetInput(int slot);
    void PushFrame(int slot, const u32* top, const u32* bottom, const s16* audio, int numsamples, bool micwanted);

private:
    struct Outgoing
    {
        int Slot;
        int Channel;
        bool Reliable;
        std::vector<u8> Data;
    };

    struct Guest
    {
        _ENetPeer* Peer = nullptr;
        bool NoLossLimit = false;
        bool Active = false;
        std::string Name;

        // input, protected by InputLock
        StreamInput Input, Latch;
        u32 InputTime = 0;
        u32 AckedFrame = 0;

        // latest image from the emulator, protected by FrameLock
        std::vector<u16> Pending;
        bool HasPending = false;
        bool MicWanted = false;
        u32 PendingInputTime = 0;
        std::condition_variable FrameCond;
        std::thread Encoder;
        bool EncoderRun = false;

        u32 AudioSeq = 0;
        std::vector<u8> LastAudio;
        std::vector<s16> AudioQueue;

        std::atomic<u32> BytesSent {0}, FramesSent {0};
        int Kbps = 0, FPS = 0, Ping = 0;
    };

    void NetworkFunc();
    void EncoderFunc(int slot);
    void Queue(Outgoing&& out);
    void StopEncoder(Guest& guest);
    void Drop(int slot);

    std::atomic<bool> Running {false};
    _ENetHost* Host = nullptr;
    std::thread Network;
    Guest Guests[kStreamMaxGuests];

    std::mutex InputLock, FrameLock, OutLock, EventLock;
    std::deque<Outgoing> OutQueue;
    std::deque<Event> Events;
    std::atomic<u32> KickMask {0};
};

class StreamClient
{
public:
    enum State { Idle, Connecting, Connected, Failed, Ended };

    struct Stats
    {
        int FPS = 0;      // images shown per second
        int Kbps = 0;
        int Ping = 0;
        int Delay = 0;    // ms from sending input to seeing an image made with it
        u32 Lost = 0;     // images that never arrived or could not be decoded
        u32 Underruns = 0;
    };

    ~StreamClient() { Disconnect(); }

    bool Connect(const std::string& address, const std::string& name, int port = kStreamPort);
    void Disconnect();
    State GetState() const { return CurState; }
    std::string GetError();

    void SetInput(const StreamInput& input);
    // whether the game is listening to the mic right now
    bool IsMicWanted() const { return MicWanted; }

    // copies the newest image as 0xFFRRGGBB if it is newer than lastid
    bool GetImage(u32* top, u32* bottom, u32& lastid);
    void ReadAudio(s16* out, int numsamples);
    Stats GetStats();

private:
    void NetworkFunc();
    void HandleImage(const u8* data, size_t len);
    void HandleAudio(const u8* data, size_t len);
    void Fail(const std::string& error, State state = Failed);

    std::atomic<State> CurState {Idle};
    std::atomic<bool> Running {false}, MicWanted {false};
    _ENetHost* Host = nullptr;
    _ENetPeer* Peer = nullptr;
    std::thread Network;
    std::string Name, Error;

    std::mutex InputLock, ImageLock, AudioLock, InfoLock;
    StreamInput Input;
    u32 KeyTime[12] = {};
    u32 TouchTime = 0;

    std::vector<StreamImage> History;
    void* Decoder = nullptr;
    u32 NewestID = 0;

    std::deque<s16> Audio;
    u32 AudioNext = 0;
    bool AudioPlaying = false;
    int AudioTarget = kStreamAudioRate * 50 / 1000;
    double AudioPos = 0;

    Stats CurStats;
    u32 CountFrames = 0, CountBytes = 0;
};

}

#endif // STREAM_H
