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
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include <enet/enet.h>
#include <zstd.h>

#ifdef __APPLE__
#include <pthread.h>
#endif

#include "Stream.h"
#include "Platform.h"

namespace melonDS
{

using Platform::Log;
using Platform::LogLevel;

namespace
{

const u32 kMagic = 0x5353444D; // MDSS
const u32 kVersion = 2;

enum { Msg_Hello = 1, Msg_Welcome, Msg_Input, Msg_Image, Msg_Audio };
enum { Chan_Control = 0, Chan_Image, Chan_Audio, Chan_Max };
enum { Bye_Left = 0, Bye_Version, Bye_Full, Bye_Kicked };

// how many past images both sides remember. An image is sent as the difference
// to the newest one the guest confirmed, so a lost image never holds up others.
const u32 kHistory = 64;
const u32 kMaxRefAge = 48;

// an image counts as late when it takes this much longer to be confirmed than usual (ms)
const u32 kLateSlow = 45;   // the connection is filling up: send fewer images
const u32 kLateStuck = 120; // images aren't getting through: send one that ENet repeats until it does

// guests up to build 4 stop receiving after losing 4MB of images (see ConfigureHost).
// Before it gets that far, we only send them images that ENet repeats until they arrive
const u32 kConnect_NoLossLimit = 1;
const u32 kMaxLostBytes = 2 << 20;

const int kMaxAudioBlock = 2048;

u32 NowMS()
{
    static const auto start = std::chrono::steady_clock::now();
    return (u32)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count() + 1;
}

void RaiseThreadPriority()
{
#ifdef __APPLE__
    // otherwise macOS may delay our timers when the window is in the background
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

void Put8(std::vector<u8>& v, u8 x) { v.push_back(x); }
void Put16(std::vector<u8>& v, u16 x) { v.push_back(x & 0xFF); v.push_back(x >> 8); }
void Put32(std::vector<u8>& v, u32 x) { Put16(v, x & 0xFFFF); Put16(v, x >> 16); }

struct Reader
{
    const u8* Data;
    size_t Len;
    bool OK = true;

    bool Need(size_t n) { if (Len < n) OK = false; return OK; }
    u8 Get8() { if (!Need(1)) return 0; u8 r = *Data; Data++; Len--; return r; }
    u16 Get16() { u16 r = Get8(); return r | (Get8() << 8); }
    u32 Get32() { u32 r = Get16(); return r | ((u32)Get16() << 16); }
};

// --- IMA ADPCM: 4 bits per sample, plenty for DS sound ---

const int kStepTable[89] = {
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
    157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,
    1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,
    10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767 };
const int kIndexTable[8] = {-1,-1,-1,-1,2,4,6,8};

struct ADPCM
{
    int Pred = 0, Index = 0;

    void Step(int nib)
    {
        int step = kStepTable[Index];
        int diff = step >> 3;
        if (nib & 1) diff += step >> 2;
        if (nib & 2) diff += step >> 1;
        if (nib & 4) diff += step;
        Pred = std::clamp(Pred + ((nib & 8) ? -diff : diff), -32768, 32767);
        Index = std::clamp(Index + kIndexTable[nib & 7], 0, 88);
    }

    int Encode(int sample)
    {
        int step = kStepTable[Index];
        int diff = sample - Pred;
        int nib = 0;
        if (diff < 0) { nib = 8; diff = -diff; }
        if (diff >= step) { nib |= 4; diff -= step; }
        if (diff >= (step >> 1)) { nib |= 2; diff -= step >> 1; }
        if (diff >= (step >> 2)) nib |= 1;
        Step(nib);
        return nib;
    }
};

void ConfigurePeer(ENetPeer* peer)
{
    // never let ENet discard packets on its own when the ping goes up
    enet_peer_throttle_configure(peer, ENET_PEER_PACKET_THROTTLE_INTERVAL, ENET_PEER_PACKET_THROTTLE_SCALE, 0);
    peer->packetThrottle = ENET_PEER_PACKET_THROTTLE_SCALE;
    enet_peer_timeout(peer, 0, 4000, 8000);
}

void ConfigureHost(ENetHost* host)
{
    host->maximumPacketSize = 1 << 20;
    // ENet counts images that lost a packet towards this limit forever, even after discarding them.
    // Once it is reached, everything we receive gets ignored, so there must not be a limit
    host->maximumWaitingData = (size_t)-1;
    enet_socket_set_option(host->socket, ENET_SOCKOPT_RCVBUF, 2 << 20);
    enet_socket_set_option(host->socket, ENET_SOCKOPT_SNDBUF, 2 << 20);
}

void SendTo(ENetPeer* peer, int channel, bool reliable, const std::vector<u8>& data)
{
    ENetPacket* pkt = enet_packet_create(data.data(), data.size(),
        reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT);
    if (!pkt) return;
    if (enet_peer_send(peer, channel, pkt) < 0)
        enet_packet_destroy(pkt);
}

}


// --- HOST -------------------------------------------------------------------


bool StreamServer::Start(int port)
{
    if (Running) return false;
    if (enet_initialize() != 0) return false;

    ENetAddress addr;
    addr.host = ENET_HOST_ANY;
    addr.port = port;
    Host = enet_host_create(&addr, kStreamMaxGuests + 2, Chan_Max, 0, 0);
    if (!Host)
    {
        enet_deinitialize();
        return false;
    }

    ConfigureHost(Host);
    OutQueue.clear();
    Events.clear();
    KickMask = 0;
    for (Guest& guest : Guests) guest.Name.clear();
    Running = true;
    Network = std::thread(&StreamServer::NetworkFunc, this);
    return true;
}

void StreamServer::Stop()
{
    if (!Running) return;
    Running = false;
    if (Network.joinable()) Network.join();

    for (Guest& guest : Guests)
    {
        StopEncoder(guest);
        if (guest.Peer) enet_peer_disconnect_now(guest.Peer, Bye_Left);
        guest.Peer = nullptr;
        guest.Active = false;
    }

    enet_host_flush(Host);
    enet_host_destroy(Host);
    Host = nullptr;
    enet_deinitialize();
}

bool StreamServer::PollEvent(Event& ev)
{
    std::lock_guard<std::mutex> lock(EventLock);
    if (Events.empty()) return false;
    ev = Events.front();
    Events.pop_front();
    return true;
}

std::vector<StreamServer::GuestInfo> StreamServer::GetGuests()
{
    std::lock_guard<std::mutex> lock(FrameLock);
    std::vector<GuestInfo> ret;
    for (int i = 0; i < kStreamMaxGuests; i++)
    {
        Guest& guest = Guests[i];
        if (guest.Active)
            ret.push_back({i, guest.Name, guest.Ping, guest.Kbps, guest.FPS});
    }
    return ret;
}

void StreamServer::Kick(int slot)
{
    KickMask |= (1 << slot);
}

void StreamServer::Forget(int slot)
{
    std::lock_guard<std::mutex> lock(FrameLock);
    Guests[slot].Name.clear();
}

StreamInput StreamServer::GetInput(int slot)
{
    std::lock_guard<std::mutex> lock(InputLock);
    Guest& guest = Guests[slot];

    // Latch holds anything pressed since the last call, so that a tap which
    // starts and ends between two frames still reaches the game
    StreamInput ret = guest.Input;
    ret.Keys &= guest.Latch.Keys;
    if (!ret.Touch && guest.Latch.Touch) ret = {ret.Keys, true, guest.Latch.X, guest.Latch.Y, ret.Mic};
    ret.Mic = std::max(ret.Mic, guest.Latch.Mic);
    guest.Latch = StreamInput();
    guest.PendingInputTime = guest.InputTime;
    return ret;
}

void StreamServer::PushFrame(int slot, const u32* top, const u32* bottom, const s16* audio, int numsamples, bool micwanted)
{
    if (!Running) return;
    Guest& guest = Guests[slot];

    {
        std::lock_guard<std::mutex> lock(FrameLock);
        if (!guest.Active) return;

        if (top && bottom)
        {
            guest.Pending.resize(kStreamPixels);
            u16* dst = guest.Pending.data();
            for (const u32* src : {top, bottom})
                for (int i = 0; i < kStreamPixels / 2; i++)
                {
                    u32 c = src[i];
                    *dst++ = ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
                }
            guest.HasPending = true;
            guest.MicWanted = micwanted;
        }

        if (numsamples > 0)
            guest.AudioQueue.insert(guest.AudioQueue.end(), audio, audio + numsamples * 2);
    }
    guest.FrameCond.notify_one();
}

void StreamServer::Queue(Outgoing&& out)
{
    std::lock_guard<std::mutex> lock(OutLock);
    OutQueue.push_back(std::move(out));
}

void StreamServer::EncoderFunc(int slot)
{
    RaiseThreadPriority();
    Guest& guest = Guests[slot];

    ZSTD_CCtx* ctx = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_compressionLevel, 1);
    ZSTD_CCtx_setParameter(ctx, ZSTD_c_windowLog, 19);

    std::vector<StreamImage> history(kHistory);
    std::vector<u16> pixels;
    std::vector<s16> audio;
    std::vector<u8> packed(ZSTD_compressBound(kStreamPixels * 2));
    ADPCM coder[2];
    u32 frame = 0;

    // Images are split into many packets, and one lost packet loses the whole image. If we kept
    // sending at full speed while nothing gets through, we would clog the connection for good, and
    // the unfinished images would fill the guest's receive buffer until it stops accepting anything.
    std::vector<u32> senttime(kHistory);
    std::vector<u32> sentsize(kHistory);
    u32 lostbytes = 0;
    u32 lastacked = 0, repairframe = 0, repairtime = 0;
    u32 usual[2] = {1000, 1000}, usualtime = NowMS(); // shortest confirmation time, of this and the last period
    double rate = 1.0, credit = 0.0; // how many of the images we send
    u32 ratetime = 0;

    for (;;)
    {
        bool hasimage, micwanted;
        {
            std::unique_lock<std::mutex> lock(FrameLock);
            guest.FrameCond.wait(lock, [&]{ return !guest.EncoderRun || guest.HasPending || !guest.AudioQueue.empty(); });
            if (!guest.EncoderRun) break;
            hasimage = guest.HasPending;
            micwanted = guest.MicWanted;
            if (hasimage) std::swap(pixels, guest.Pending);
            guest.HasPending = false;
            audio.clear();
            std::swap(audio, guest.AudioQueue);
        }

        // sound first: it is small, and late sound is more annoying than a late image
        for (size_t pos = 0; pos < audio.size(); )
        {
            int num = std::min<int>((audio.size() - pos) / 2, kMaxAudioBlock) & ~1;
            if (num < 2) break;

            std::vector<u8> block;
            Put16(block, num);
            for (ADPCM& c : coder) { Put16(block, (u16)c.Pred); Put8(block, c.Index); }
            for (int i = 0; i < num; i++)
            {
                int l = coder[0].Encode(audio[pos++]);
                int r = coder[1].Encode(audio[pos++]);
                Put8(block, l | (r << 4));
            }

            // each packet repeats the previous block, to cover for a lost packet
            Outgoing out {slot, Chan_Audio, false, {}};
            Put8(out.Data, Msg_Audio);
            Put32(out.Data, ++guest.AudioSeq);
            out.Data.insert(out.Data.end(), block.begin(), block.end());
            out.Data.insert(out.Data.end(), guest.LastAudio.begin(), guest.LastAudio.end());
            guest.LastAudio = std::move(block);
            Queue(std::move(out));
        }

        if (!hasimage) continue;

        u32 acked, inputtime;
        {
            std::lock_guard<std::mutex> lock(InputLock);
            acked = guest.AckedFrame;
            inputtime = guest.PendingInputTime;
        }

        u32 now = NowMS();
        if (now - usualtime >= 10000)
        {
            usual[1] = usual[0];
            usual[0] = 1000;
            usualtime = now;
        }
        if (acked > lastacked && acked <= frame && (frame - acked) < kHistory)
        {
            u32 latency = now - senttime[acked % kHistory];
            if (!guest.NoLossLimit)
                for (u32 i = lastacked + 1; i < acked; i++) lostbytes += sentsize[i % kHistory];
            // repeated images take longer, so they say nothing about the connection
            if (acked != repairframe)
            {
                usual[0] = std::min(usual[0], latency);
                if (latency > std::min(usual[0], usual[1]) + kLateSlow && (now - ratetime) >= 200)
                {
                    rate = std::max(rate * 0.85, 0.15);
                    ratetime = now;
                }
            }
            lastacked = acked;
        }
        if (rate < 1.0 && (now - ratetime) >= 1000)
        {
            rate = std::min(rate + 0.1, 1.0);
            ratetime = now;
        }

        bool reliable = lostbytes > kMaxLostBytes;
        bool repair = false;
        if (repairframe && acked < repairframe)
        {
            // wait until the guest has it, anything else would only be in its way
            if (now - repairtime < 5000) continue;
            repair = true;
        }
        else if (acked == 0)
            repair = true;
        else if (acked < frame)
        {
            u32 next = acked + 1;
            u32 late = std::min({usual[0], usual[1], 500u}) + kLateStuck;
            if ((frame - acked) >= kMaxRefAge || (now - senttime[next % kHistory]) > late)
            {
                if (now - ratetime >= 200)
                {
                    rate = std::max(rate * 0.9, 0.15);
                    ratetime = now;
                }
                // if ENet is repeating them already, just wait
                if (reliable && (now - senttime[frame % kHistory]) < 5000) continue;
                repair = true;
            }
        }

        credit += rate;
        if (!repair && credit < 0.999) continue;
        credit = std::clamp(credit - 1.0, 0.0, 1.0);

        frame++;
        const StreamImage* ref = &history[acked % kHistory];
        if (acked == 0 || ref->ID != acked || (frame - acked) > kMaxRefAge)
            ref = nullptr;

        if (ref) ZSTD_CCtx_refPrefix(ctx, ref->Pixels.data(), kStreamPixels * 2);
        size_t len = ZSTD_compress2(ctx, packed.data(), packed.size(), pixels.data(), kStreamPixels * 2);
        if (ZSTD_isError(len))
        {
            Log(LogLevel::Error, "Stream: compression failed: %s\n", ZSTD_getErrorName(len));
            continue;
        }

        Outgoing out {slot, Chan_Image, repair || reliable, {}};
        out.Data.reserve(len + 16);
        Put8(out.Data, Msg_Image);
        Put32(out.Data, frame);
        Put32(out.Data, ref ? acked : 0);
        Put32(out.Data, inputtime);
        Put8(out.Data, micwanted);
        out.Data.insert(out.Data.end(), packed.begin(), packed.begin() + len);
        Queue(std::move(out));
        guest.FramesSent++;

        StreamImage& slotimg = history[frame % kHistory];
        slotimg.ID = frame;
        std::swap(slotimg.Pixels, pixels);
        senttime[frame % kHistory] = now;
        sentsize[frame % kHistory] = (repair || reliable) ? 0 : (u32)len;
        if (repair)
        {
            repairframe = frame;
            repairtime = now;
        }
    }

    ZSTD_freeCCtx(ctx);
}

void StreamServer::StopEncoder(Guest& guest)
{
    {
        std::lock_guard<std::mutex> lock(FrameLock);
        guest.EncoderRun = false;
        guest.Active = false;
    }
    guest.FrameCond.notify_all();
    if (guest.Encoder.joinable()) guest.Encoder.join();
}

void StreamServer::Drop(int slot)
{
    Guest& guest = Guests[slot];
    bool wasactive = guest.Active;
    StopEncoder(guest);
    guest.Peer = nullptr;

    if (wasactive)
    {
        std::lock_guard<std::mutex> lock(EventLock);
        Events.push_back({Event::Left, slot, guest.Name});
    }
}

void StreamServer::NetworkFunc()
{
    RaiseThreadPriority();
    u32 laststats = NowMS();

    while (Running)
    {
        ENetEvent event;
        int res = enet_host_service(Host, &event, 1);
        while (res > 0)
        {
            ENetPeer* peer = event.peer;
            int slot = (int)(intptr_t)peer->data - 1;

            if (event.type == ENET_EVENT_TYPE_CONNECT)
            {
                peer->data = nullptr;
                peer->eventData = event.data;
                ConfigurePeer(peer);
            }
            else if (event.type == ENET_EVENT_TYPE_DISCONNECT)
            {
                peer->data = nullptr;
                if (slot >= 0) Drop(slot);
            }
            else if (event.type == ENET_EVENT_TYPE_RECEIVE)
            {
                Reader in {event.packet->data, event.packet->dataLength};
                u8 type = in.Get8();

                if (type == Msg_Hello && slot < 0)
                {
                    u32 magic = in.Get32();
                    u32 version = in.Get32();
                    std::string name;
                    for (int i = 0; i < 10 && in.Len > 0; i++)
                    {
                        u8 c = in.Get8();
                        if (c >= 0x20 && c < 0x7F) name += (char)c;
                    }

                    slot = -1;
                    {
                        // best: a slot this player had before; then an unused one; then any free one
                        std::lock_guard<std::mutex> lock(FrameLock);
                        int best = 0;
                        for (int i = 0; i < kStreamMaxGuests; i++)
                        {
                            if (Guests[i].Peer) continue;
                            int score = Guests[i].Name.empty() ? 2 : (!name.empty() && Guests[i].Name == name) ? 3 : 1;
                            if (score > best) { best = score; slot = i; }
                        }
                    }

                    if (!in.OK || magic != kMagic || version != kVersion)
                        enet_peer_disconnect(peer, Bye_Version);
                    else if (slot < 0)
                        enet_peer_disconnect(peer, Bye_Full);
                    else
                    {
                        Guest& guest = Guests[slot];
                        guest.Peer = peer;
                        guest.NoLossLimit = (peer->eventData & kConnect_NoLossLimit) != 0;
                        peer->data = (void*)(intptr_t)(slot + 1);
                        if (name.empty()) name = "Player " + std::to_string(slot + 2);

                        {
                            std::lock_guard<std::mutex> lock(InputLock);
                            guest.Input = guest.Latch = StreamInput();
                            guest.InputTime = guest.PendingInputTime = 0;
                            guest.AckedFrame = 0;
                        }
                        {
                            std::lock_guard<std::mutex> lock(FrameLock);
                            guest.Name = name;
                            guest.HasPending = false;
                            guest.AudioQueue.clear();
                            guest.LastAudio.clear();
                            guest.AudioSeq = 0;
                            guest.BytesSent = guest.FramesSent = 0;
                            guest.Kbps = guest.FPS = 0;
                            guest.EncoderRun = true;
                            guest.Active = true;
                        }
                        guest.Encoder = std::thread(&StreamServer::EncoderFunc, this, slot);

                        std::vector<u8> welcome;
                        Put8(welcome, Msg_Welcome);
                        SendTo(peer, Chan_Control, true, welcome);

                        std::lock_guard<std::mutex> lock(EventLock);
                        Events.push_back({Event::Joined, slot, name});
                    }
                }
                else if (type == Msg_Input && slot >= 0)
                {
                    u32 acked = in.Get32();
                    u32 time = in.Get32();
                    StreamInput input;
                    input.Keys = in.Get16() & 0xFFF;
                    input.Touch = in.Get8() != 0;
                    input.X = in.Get8();
                    input.Y = std::min<u8>(in.Get8(), 191);
                    input.Mic = in.Get8();

                    if (in.OK)
                    {
                        std::lock_guard<std::mutex> lock(InputLock);
                        Guest& guest = Guests[slot];
                        guest.Input = input;
                        guest.Latch.Keys &= input.Keys;
                        guest.Latch.Mic = std::max(guest.Latch.Mic, input.Mic);
                        if (input.Touch) { guest.Latch.Touch = true; guest.Latch.X = input.X; guest.Latch.Y = input.Y; }
                        guest.InputTime = time;
                        guest.AckedFrame = acked;
                    }
                }
                enet_packet_destroy(event.packet);
            }

            res = enet_host_check_events(Host, &event);
        }

        std::deque<Outgoing> out;
        {
            std::lock_guard<std::mutex> lock(OutLock);
            std::swap(out, OutQueue);
        }
        for (Outgoing& msg : out)
        {
            Guest& guest = Guests[msg.Slot];
            if (!guest.Peer) continue;
            guest.BytesSent += msg.Data.size();
            SendTo(guest.Peer, msg.Channel, msg.Reliable, msg.Data);
        }
        if (!out.empty()) enet_host_flush(Host);

        u32 kick = KickMask.exchange(0);
        for (int i = 0; i < kStreamMaxGuests; i++)
            if ((kick & (1 << i)) && Guests[i].Peer)
                enet_peer_disconnect(Guests[i].Peer, Bye_Kicked);

        u32 now = NowMS();
        if (now - laststats >= 1000)
        {
            std::lock_guard<std::mutex> lock(FrameLock);
            for (Guest& guest : Guests)
            {
                guest.Kbps = (int)((u64)guest.BytesSent.exchange(0) * 8 / (now - laststats));
                guest.FPS = (int)(guest.FramesSent.exchange(0) * 1000.0 / (now - laststats) + 0.5);
                if (guest.Peer) guest.Ping = guest.Peer->roundTripTime;
            }
            laststats = now;
        }
    }
}


// --- GUEST ------------------------------------------------------------------


bool StreamClient::Connect(const std::string& address, const std::string& name, int port)
{
    Disconnect();
    if (enet_initialize() != 0) return false;

    ENetAddress addr;
    Host = enet_host_create(nullptr, 1, Chan_Max, 0, 0);
    if (!Host || enet_address_set_host(&addr, address.c_str()) != 0)
    {
        if (Host) enet_host_destroy(Host);
        Host = nullptr;
        enet_deinitialize();
        Fail("The host address isn't valid.");
        return false;
    }

    addr.port = port;
    ConfigureHost(Host);
    Peer = enet_host_connect(Host, &addr, Chan_Max, kConnect_NoLossLimit);

    Name = name;
    Input = StreamInput();
    std::fill(std::begin(KeyTime), std::end(KeyTime), 0);
    TouchTime = 0;
    History.assign(kHistory, StreamImage());
    NewestID = 0;
    Audio.clear();
    AudioNext = 0;
    AudioPlaying = false;
    CurStats = Stats();
    CountFrames = CountBytes = 0;
    Decoder = ZSTD_createDCtx();

    CurState = Connecting;
    Running = true;
    Network = std::thread(&StreamClient::NetworkFunc, this);
    return true;
}

void StreamClient::Disconnect()
{
    Running = false;
    if (Network.joinable()) Network.join();

    if (Host)
    {
        if (Peer) enet_peer_disconnect_now(Peer, Bye_Left);
        enet_host_destroy(Host);
        Host = nullptr;
        Peer = nullptr;
        ZSTD_freeDCtx((ZSTD_DCtx*)Decoder);
        Decoder = nullptr;
        enet_deinitialize();
    }
    CurState = Idle;
}

void StreamClient::Fail(const std::string& error, State state)
{
    std::lock_guard<std::mutex> lock(InfoLock);
    Error = error;
    CurState = state;
}

std::string StreamClient::GetError()
{
    std::lock_guard<std::mutex> lock(InfoLock);
    return Error;
}

StreamClient::Stats StreamClient::GetStats()
{
    std::lock_guard<std::mutex> lock(InfoLock);
    return CurStats;
}

void StreamClient::SetInput(const StreamInput& input)
{
    std::lock_guard<std::mutex> lock(InputLock);
    u32 now = NowMS();
    for (int i = 0; i < 12; i++)
        if (!(input.Keys & (1 << i)) && (Input.Keys & (1 << i))) KeyTime[i] = now;
    if (input.Touch && !Input.Touch) TouchTime = now;
    u8 x = Input.X, y = Input.Y;
    Input = input;
    if (!input.Touch) { Input.X = x; Input.Y = y; }
}

void StreamClient::HandleImage(const u8* data, size_t len)
{
    Reader in {data, len};
    in.Get8();
    u32 id = in.Get32();
    u32 refid = in.Get32();
    u32 inputtime = in.Get32();
    bool micwanted = in.Get8() != 0;
    if (!in.OK || id == 0 || id <= NewestID) return;

    ZSTD_DCtx* ctx = (ZSTD_DCtx*)Decoder;
    if (refid)
    {
        const StreamImage& ref = History[refid % kHistory];
        if (ref.ID != refid || (id - refid) >= kHistory)
        {
            std::lock_guard<std::mutex> lock(InfoLock);
            CurStats.Lost++;
            return;
        }
        ZSTD_DCtx_refPrefix(ctx, ref.Pixels.data(), kStreamPixels * 2);
    }

    std::vector<u16> pixels(kStreamPixels);
    size_t res = ZSTD_decompressDCtx(ctx, pixels.data(), kStreamPixels * 2, in.Data, in.Len);
    bool ok = !ZSTD_isError(res) && res == (size_t)kStreamPixels * 2;

    if (ok)
    {
        std::lock_guard<std::mutex> lock(ImageLock);
        StreamImage& img = History[id % kHistory];
        img.ID = id;
        img.Pixels = std::move(pixels);
    }

    std::lock_guard<std::mutex> lock(InfoLock);
    if (!ok)
    {
        ZSTD_DCtx_reset(ctx, ZSTD_reset_session_and_parameters);
        CurStats.Lost++;
        return;
    }
    if (NewestID) CurStats.Lost += id - NewestID - 1;
    NewestID = id;
    MicWanted = micwanted;
    CountFrames++;
    if (inputtime)
    {
        int delay = (int)(NowMS() - inputtime);
        CurStats.Delay = CurStats.Delay ? (CurStats.Delay * 15 + delay + 8) / 16 : delay;
    }
}

void StreamClient::HandleAudio(const u8* data, size_t len)
{
    Reader in {data, len};
    in.Get8();
    u32 seq = in.Get32();
    std::vector<s16> blocks[2];

    for (auto& block : blocks)
    {
        if (in.Len == 0) break;
        int num = in.Get16();
        ADPCM coder[2];
        for (ADPCM& c : coder)
        {
            c.Pred = (s16)in.Get16();
            c.Index = std::min<int>(in.Get8(), 88);
        }
        if (num > kMaxAudioBlock || !in.Need(num)) return;
        block.resize(num * 2);
        for (int i = 0; i < num; i++)
        {
            u8 val = in.Get8();
            coder[0].Step(val & 0xF);
            coder[1].Step(val >> 4);
            block[i*2] = coder[0].Pred;
            block[i*2+1] = coder[1].Pred;
        }
    }
    if (!in.OK) return;

    std::lock_guard<std::mutex> lock(AudioLock);
    if (AudioNext && seq < AudioNext) return;
    if (AudioNext && seq > AudioNext) // the packet before this one was lost
        Audio.insert(Audio.end(), blocks[1].begin(), blocks[1].end());
    Audio.insert(Audio.end(), blocks[0].begin(), blocks[0].end());
    AudioNext = seq + 1;

    // too far behind (for example after a network hiccup): skip ahead
    size_t limit = (AudioTarget * 3 + kStreamAudioRate / 20) * 2;
    if (Audio.size() > limit)
        Audio.erase(Audio.begin(), Audio.begin() + (Audio.size() - AudioTarget * 2));
}

void StreamClient::ReadAudio(s16* out, int numsamples)
{
    std::lock_guard<std::mutex> lock(AudioLock);
    int avail = Audio.size() / 2;

    if (!AudioPlaying && avail >= AudioTarget + numsamples) AudioPlaying = true;

    // play very slightly faster or slower to keep the buffer near its target
    double error = (double)(avail - AudioTarget) / AudioTarget;
    double speed = 1.0 + std::clamp(error * 0.01, -0.01, 0.01);

    int i = 0;
    for (; AudioPlaying && i < numsamples; i++)
    {
        int pos = (int)AudioPos;
        if (pos + 1 >= avail)
        {
            // ran dry: refill first, and keep a bit more in reserve from now on
            AudioPlaying = false;
            AudioTarget = std::min(AudioTarget + kStreamAudioRate / 100, kStreamAudioRate * 120 / 1000);
            std::lock_guard<std::mutex> lock2(InfoLock);
            CurStats.Underruns++;
            break;
        }
        double frac = AudioPos - pos;
        for (int c = 0; c < 2; c++)
            out[i*2+c] = (s16)(Audio[pos*2+c] * (1.0 - frac) + Audio[(pos+1)*2+c] * frac);
        AudioPos += speed;
    }

    int used = std::min((int)AudioPos, avail);
    Audio.erase(Audio.begin(), Audio.begin() + used * 2);
    AudioPos -= used;
    if (AudioPos > 1.0) AudioPos = 0;

    // fade out instead of stopping with a click
    s16 last[2] = {0, 0};
    if (i > 0) { last[0] = out[i*2-2]; last[1] = out[i*2-1]; }
    for (int n = 0; i < numsamples; i++, n++)
        for (int c = 0; c < 2; c++)
            out[i*2+c] = n < 128 ? last[c] * (128 - n) / 128 : 0;
}

bool StreamClient::GetImage(u32* top, u32* bottom, u32& lastid)
{
    std::lock_guard<std::mutex> lock(ImageLock);
    const StreamImage* best = nullptr;
    for (const StreamImage& img : History)
        if (img.ID > lastid && (!best || img.ID > best->ID)) best = &img;
    if (!best) return false;

    const u16* src = best->Pixels.data();
    for (u32* dst : {top, bottom})
        for (int i = 0; i < kStreamPixels / 2; i++)
        {
            u32 c = *src++;
            u32 r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
            dst[i] = 0xFF000000 | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
        }
    lastid = best->ID;
    return true;
}

void StreamClient::NetworkFunc()
{
    RaiseThreadPriority();
    u32 start = NowMS(), lastsend = 0, laststats = start, lastack = 0;
    StreamInput sent;

    while (Running)
    {
        ENetEvent event;
        int res = enet_host_service(Host, &event, 1);
        while (res > 0)
        {
            if (event.type == ENET_EVENT_TYPE_CONNECT)
            {
                ConfigurePeer(Peer);
                std::vector<u8> hello;
                Put8(hello, Msg_Hello);
                Put32(hello, kMagic);
                Put32(hello, kVersion);
                hello.insert(hello.end(), Name.begin(), Name.end());
                SendTo(Peer, Chan_Control, true, hello);
            }
            else if (event.type == ENET_EVENT_TYPE_DISCONNECT)
            {
                Peer = nullptr;
                switch (event.data)
                {
                case Bye_Version: Fail("The host is using a different version of melonDS."); break;
                case Bye_Full: Fail("The game is full."); break;
                default:
                    if (CurState == Connecting) Fail("Couldn't connect to the host.");
                    else Fail("The host ended the game, or the connection was lost.", Ended);
                }
                return;
            }
            else if (event.type == ENET_EVENT_TYPE_RECEIVE)
            {
                const u8* data = event.packet->data;
                size_t len = event.packet->dataLength;
                CountBytes += len;
                if (len > 0)
                {
                    if (data[0] == Msg_Welcome) CurState = Connected;
                    else if (data[0] == Msg_Image) HandleImage(data, len);
                    else if (data[0] == Msg_Audio) HandleAudio(data, len);
                }
                enet_packet_destroy(event.packet);
            }

            res = enet_host_check_events(Host, &event);
        }

        u32 now = NowMS();
        if (CurState == Connecting && (now - start) > 8000)
        {
            Fail("Couldn't reach the host. Check the address, and that the host's firewall allows melonDS.");
            return;
        }

        if (CurState == Connected)
        {
            StreamInput input;
            {
                std::lock_guard<std::mutex> lock(InputLock);
                input = Input;

                // hold short taps for at least 3 frames, because some games ignore shorter ones
                for (int i = 0; i < 12; i++)
                    if (KeyTime[i] && (now - KeyTime[i]) < 50) input.Keys &= ~(1 << i);
                if (TouchTime && (now - TouchTime) < 50) input.Touch = true;
            }

            bool changed = input.Keys != sent.Keys || input.Touch != sent.Touch || input.X != sent.X || input.Y != sent.Y || input.Mic != sent.Mic;
            if (changed || NewestID != lastack || (now - lastsend) >= 8)
            {
                std::vector<u8> msg;
                Put8(msg, Msg_Input);
                Put32(msg, NewestID);
                Put32(msg, now);
                Put16(msg, input.Keys);
                Put8(msg, input.Touch);
                Put8(msg, input.X);
                Put8(msg, input.Y);
                Put8(msg, input.Mic);
                SendTo(Peer, Chan_Control, false, msg);
                enet_host_flush(Host);
                sent = input;
                lastack = NewestID;
                lastsend = now;
            }
        }

        if (now - laststats >= 1000)
        {
            std::lock_guard<std::mutex> lock(InfoLock);
            CurStats.FPS = (int)(CountFrames * 1000.0 / (now - laststats) + 0.5);
            CurStats.Kbps = (int)((u64)CountBytes * 8 / (now - laststats));
            CurStats.Ping = Peer ? Peer->roundTripTime : 0;
            CountFrames = CountBytes = 0;
            laststats = now;
        }
    }
}

}
