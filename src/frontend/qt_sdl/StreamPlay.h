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
#ifndef STREAMPLAY_H
#define STREAMPLAY_H

#include <atomic>
#include <memory>

#include <QDialog>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTimer>
#include <QTreeWidget>
#include <QWidget>

#include <SDL2/SDL.h>

#include "ScreenLayout.h"
#include "Stream.h"

class EmuInstance;
class MainWindow;

extern melonDS::StreamServer streamServer;

// Host side: runs a console without a window for each guest.
// Closing the dialog only hides it; the game goes on until "Stop sharing".
class StreamHostDialog : public QDialog
{
    Q_OBJECT

public:
    static bool isHosting() { return current != nullptr; }
    static void open(MainWindow* parent);
    static void stopHosting();

private slots:
    void onPoll();
    void onRemove();
    void onStop();

private:
    explicit StreamHostDialog(MainWindow* parent);
    ~StreamHostDialog();

    void startConsole(int slot, const QString& name);
    void removeConsole(int slot);
    void updateList();

    static StreamHostDialog* current;

    QTimer pollTimer;
    QTreeWidget* playerList;
    QPushButton* removeButton;
    int updateCount = 0;

    struct Player
    {
        int instance = -1;
        bool connected = false;
        QString name;
    } players[melonDS::kStreamMaxGuests];
};

// Guest side: asks for a name and the address of the host
class StreamJoinDialog : public QDialog
{
    Q_OBJECT

public:
    explicit StreamJoinDialog(MainWindow* parent);

private slots:
    void done(int r) override;

private:
    QLineEdit* nameEdit;
    QLineEdit* hostEdit;
};

// Guest side: shows our console, which runs on the host's computer
class StreamWindow : public QWidget
{
    Q_OBJECT

public:
    static bool isOpen() { return current != nullptr; }
    static void open(MainWindow* parent, const QString& host, const QString& name);
    static void closeCurrent();

private slots:
    void onTimer();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    StreamWindow(MainWindow* parent, const QString& host, const QString& name);
    ~StreamWindow();

    void setupLayout();
    void sendInput();
    void toggleFullscreen();
    static void audioCallback(void* data, Uint8* stream, int len);
    static void micCallback(void* data, Uint8* stream, int len);
    void updateMic();

    static StreamWindow* current;

    EmuInstance* emuInstance;
    melonDS::StreamClient client;
    QString message;

    QTimer timer;
    int titleCount = 0;
    bool resumeEmu = false;

    ScreenLayout layout;
    float screenMatrix[kMaxScreenTransforms][6];
    int screenKind[kMaxScreenTransforms];
    int numScreens = 0;
    QImage screen[2];
    melonDS::u32 lastImage = 0;

    melonDS::u32 keyMask = 0xFFF;
    bool touching = false;
    int touchX = 0, touchY = 0;

    SDL_AudioDeviceID audioDevice = 0;
    int audioVolume = 256;

    // only opened while the game listens to the mic
    SDL_AudioDeviceID micDevice = 0;
    std::atomic<int> micLevel {0};
    bool micTried = false;
    bool micKey = false;
    melonDS::u32 micLastWanted = 0;
};

#endif // STREAMPLAY_H
