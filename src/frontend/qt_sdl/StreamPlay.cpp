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
#include <QCloseEvent>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHostAddress>
#include <QKeyEvent>
#include <QMessageBox>
#include <QMouseEvent>
#include <QNetworkInterface>
#include <QPainter>
#include <QVBoxLayout>

#include "main.h"
#include "Config.h"
#include "StreamPlay.h"

using namespace melonDS;

StreamServer streamServer;

StreamHostDialog* StreamHostDialog::current = nullptr;
StreamWindow* StreamWindow::current = nullptr;


// --- HOST -------------------------------------------------------------------


void StreamHostDialog::open(MainWindow* parent)
{
    if (!current)
    {
        auto cfg = Config::GetGlobalTable();
        if (cfg.GetInt("Emu.ConsoleType") != 0 || !cfg.GetBool("Emu.ExternalBIOSEnable"))
        {
            QMessageBox::warning(parent, "melonDS",
                "Download Play needs the DS menu.\n\n"
                "In Emu settings, set the console type to DS, then enable external BIOS/firmware files and select your own.");
            return;
        }

        QString err = parent->getEmuInstance()->verifySetup();
        if (!err.isEmpty())
        {
            QMessageBox::critical(parent, "melonDS", err);
            return;
        }

        if (!streamServer.Start())
        {
            QMessageBox::critical(parent, "melonDS",
                QString("Couldn't start the shared game. Network port %1 may already be in use.").arg(kStreamPort));
            return;
        }

        current = new StreamHostDialog(parent);
        broadcastMPInterface();
    }

    current->show();
    current->raise();
    current->activateWindow();
}

void StreamHostDialog::stopHosting()
{
    if (!current) return;
    delete current;
}

StreamHostDialog::StreamHostDialog(MainWindow* parent) : QDialog(parent)
{
    setWindowTitle("Shared game - melonDS");
    setMinimumWidth(480);

    QString addresses;
    for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces())
    {
        auto flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning) ||
             (flags & QNetworkInterface::IsLoopBack))
            continue;

        for (const QNetworkAddressEntry& entry : iface.addressEntries())
        {
            QHostAddress ip = entry.ip();
            if (ip.protocol() != QAbstractSocket::IPv4Protocol || ip.isLinkLocal()) continue;
            addresses += QString("<br><b>%1</b> (%2)").arg(ip.toString(), iface.humanReadableName().toHtmlEscaped());
        }
    }
    if (addresses.isEmpty()) addresses = "<br>No network connection found.";

    auto layout = new QVBoxLayout(this);

    auto info = new QLabel(
        "Friends choose <b>System &gt; Multiplayer &gt; Join shared game</b> and enter your address:" + addresses +
        "<br><br>Each friend gets their own DS on their own screen. It runs on this computer, so they don't need any game or BIOS files.");
    info->setWordWrap(true);
    info->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(info);

    playerList = new QTreeWidget();
    playerList->setRootIsDecorated(false);
    playerList->setHeaderLabels({"Player", "Name", "Status", "Ping", "Speed"});
    layout->addWidget(playerList);

    auto buttons = new QDialogButtonBox();
    removeButton = buttons->addButton("Remove player", QDialogButtonBox::ActionRole);
    removeButton->setAutoDefault(false);
    auto stop = buttons->addButton("Stop sharing", QDialogButtonBox::DestructiveRole);
    stop->setAutoDefault(false);
    buttons->addButton("Hide", QDialogButtonBox::RejectRole)->setDefault(true);
    layout->addWidget(buttons);

    connect(removeButton, &QPushButton::clicked, this, &StreamHostDialog::onRemove);
    connect(playerList, &QTreeWidget::currentItemChanged, this, [=](QTreeWidgetItem* item)
    {
        removeButton->setEnabled(item && item->data(0, Qt::UserRole).toInt() >= 0);
    });
    connect(stop, &QPushButton::clicked, this, &StreamHostDialog::onStop);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::hide);
    connect(&pollTimer, &QTimer::timeout, this, &StreamHostDialog::onPoll);

    updateList();
    pollTimer.start(50);
}

StreamHostDialog::~StreamHostDialog()
{
    pollTimer.stop();
    for (int i = 0; i < kStreamMaxGuests; i++)
        removeConsole(i);

    streamServer.Stop();
    current = nullptr;
    broadcastMPInterface();
}

void StreamHostDialog::onPoll()
{
    StreamServer::Event ev;
    bool changed = false;
    while (streamServer.PollEvent(ev))
    {
        Player& player = players[ev.Slot];
        changed = true;

        if (ev.Type == StreamServer::Event::Joined)
        {
            player.connected = true;
            player.name = QString::fromStdString(ev.Name);
            // if this player lost the connection, they get their console back as they left it
            if (player.instance < 0)
                startConsole(ev.Slot, player.name);
        }
        else
        {
            player.connected = false;
        }

        ((MainWindow*)parentWidget())->getEmuInstance()->osdAddMessage(0, "%s %s",
            ev.Name.c_str(), player.connected ? "joined" : "lost connection");
    }

    // a console that was turned off (some games do this when leaving Download Play) starts again
    for (Player& player : players)
    {
        if (player.instance < 0 || !player.connected) continue;
        EmuInstance* inst = getEmuInstance(player.instance);
        if (inst && !inst->emuIsActive())
        {
            QString err;
            inst->getEmuThread()->bootFirmware(err);
        }
    }

    if (changed || ++updateCount >= 20)
    {
        updateCount = 0;
        if (changed || isVisible()) updateList();
    }
}

void StreamHostDialog::startConsole(int slot, const QString& name)
{
    int id = createEmuInstance(slot, name);
    if (id < 0)
    {
        streamServer.Kick(slot);
        return;
    }
    players[slot].instance = id;

    QString err;
    if (!getEmuInstance(id)->getEmuThread()->bootFirmware(err))
    {
        removeConsole(slot);
        streamServer.Kick(slot);
        QMessageBox::critical(this, "melonDS", err);
    }
}

void StreamHostDialog::removeConsole(int slot)
{
    int id = players[slot].instance;
    if (id < 0) return;
    players[slot].instance = -1;

    // if our own console is paused, this one may be stuck waiting for it: don't let that take long
    MPInterface& mp = MPInterface::Get();
    int timeout = mp.GetRecvTimeout();
    mp.SetRecvTimeout(0);
    deleteEmuInstance(id);
    mp.SetRecvTimeout(timeout);
}

void StreamHostDialog::onRemove()
{
    auto item = playerList->currentItem();
    if (!item) return;

    int slot = item->data(0, Qt::UserRole).toInt();
    if (slot < 0) return;

    streamServer.Kick(slot);
    streamServer.Forget(slot);
    removeConsole(slot);
    updateList();
}

void StreamHostDialog::onStop()
{
    for (const Player& player : players)
    {
        if (!player.connected) continue;
        auto res = QMessageBox::question(this, "melonDS", "Stop sharing? This disconnects everyone who joined.");
        if (res != QMessageBox::Yes) return;
        break;
    }

    // we can't delete the dialog while it is handling the click
    pollTimer.stop();
    QTimer::singleShot(0, parentWidget(), []{ stopHosting(); });
}

void StreamHostDialog::updateList()
{
    auto guests = streamServer.GetGuests();
    auto old = playerList->currentItem();
    int selected = old ? old->data(0, Qt::UserRole).toInt() : -1;

    playerList->clear();
    auto add = [&](int slot, const QStringList& columns)
    {
        auto item = new QTreeWidgetItem(playerList, columns);
        item->setData(0, Qt::UserRole, slot);
        if (slot >= 0 && slot == selected) playerList->setCurrentItem(item);
    };

    add(-1, {"1", "You", "Host", "", ""});
    for (int i = 0; i < kStreamMaxGuests; i++)
    {
        if (players[i].instance < 0) continue;

        QString ping, speed;
        for (const auto& guest : guests)
        {
            if (guest.Slot != i) continue;
            ping = QString("%1 ms").arg(guest.Ping);
            speed = QString("%1 fps, %2 Mbps").arg(guest.FPS).arg(guest.Kbps / 1000.0, 0, 'f', 1);
        }
        add(i, {QString::number(i + 2), players[i].name,
                players[i].connected ? "Connected" : "Lost connection, can rejoin", ping, speed});
    }

    for (int i = 0; i < 5; i++) playerList->resizeColumnToContents(i);
    auto item = playerList->currentItem();
    removeButton->setEnabled(item && item->data(0, Qt::UserRole).toInt() >= 0);
}


// --- GUEST ------------------------------------------------------------------


StreamJoinDialog::StreamJoinDialog(MainWindow* parent) : QDialog(parent)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle("Join shared game - melonDS");
    setMinimumWidth(360);

    auto cfg = Config::GetGlobalTable();
    QString name = cfg.GetQString("Stream.PlayerName");
    if (name.isEmpty()) name = cfg.GetQString("LAN.PlayerName");

    nameEdit = new QLineEdit(name.left(10));
    nameEdit->setMaxLength(10);
    hostEdit = new QLineEdit(cfg.GetQString("Stream.HostAddress"));
    hostEdit->setPlaceholderText("for example 192.168.1.20");

    auto form = new QFormLayout(this);
    form->addRow("Your name:", nameEdit);
    form->addRow("Host address:", hostEdit);

    auto info = new QLabel("The host sees the address in their \"Shared game\" window. "
                           "On Radmin VPN, use the host's Radmin address.");
    info->setWordWrap(true);
    form->addRow(info);

    auto buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText("Join");
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    (name.isEmpty() ? nameEdit : hostEdit)->setFocus();
}

void StreamJoinDialog::done(int r)
{
    if (r == QDialog::Accepted)
    {
        QString name = nameEdit->text().trimmed();
        QString host = hostEdit->text().trimmed();
        if (name.isEmpty() || host.isEmpty())
        {
            QMessageBox::warning(this, "melonDS", "Please enter your name and the host's address.");
            return;
        }

        auto cfg = Config::GetGlobalTable();
        cfg.SetQString("Stream.PlayerName", name);
        cfg.SetQString("Stream.HostAddress", host);
        Config::Save();

        StreamWindow::open((MainWindow*)parentWidget(), host, name);
    }

    QDialog::done(r);
}


void StreamWindow::open(MainWindow* parent, const QString& host, const QString& name)
{
    closeCurrent();
    current = new StreamWindow(parent, host, name);
    current->show();
    current->raise();
    current->activateWindow();
    current->setFocus();
    broadcastMPInterface();
}

void StreamWindow::closeCurrent()
{
    if (current) delete current;
}

StreamWindow::StreamWindow(MainWindow* parent, const QString& host, const QString& name)
    : QWidget(parent, Qt::Window), emuInstance(parent->getEmuInstance())
{
    setAttribute(Qt::WA_DeleteOnClose);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setWindowTitle("Shared game - melonDS");

    for (QImage& img : screen)
    {
        img = QImage(256, 192, QImage::Format_RGB32);
        img.fill(Qt::black);
    }

    auto& cfg = parent->getWindowConfig();
    bool wide = cfg.GetInt("ScreenLayout") == screenLayout_Horizontal;
    setMinimumSize(wide ? QSize(512, 192) : QSize(256, 384));
    resize(minimumSize() * 2);

    // our own game would play over the shared one
    auto thread = emuInstance->getEmuThread();
    if (thread->emuIsRunning())
    {
        thread->emuPause();
        resumeEmu = true;
    }

    message = "Connecting to " + host + "...";
    if (!client.Connect(host.toStdString(), name.toStdString()))
        message = QString::fromStdString(client.GetError());

    audioVolume = emuInstance->getLocalConfig().GetInt("Audio.Volume");
    SDL_AudioSpec want = {};
    want.freq = kStreamAudioRate;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 512;
    want.callback = audioCallback;
    want.userdata = this;
    audioDevice = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
    if (audioDevice) SDL_PauseAudioDevice(audioDevice, 0);

    connect(&timer, &QTimer::timeout, this, &StreamWindow::onTimer);
    timer.setTimerType(Qt::PreciseTimer);
    timer.start(3);
}

StreamWindow::~StreamWindow()
{
    timer.stop();
    if (audioDevice) SDL_CloseAudioDevice(audioDevice);
    if (micDevice) SDL_CloseAudioDevice(micDevice);
    client.Disconnect();
    if (resumeEmu) emuInstance->getEmuThread()->emuUnpause();
    current = nullptr;
    broadcastMPInterface();
}

void StreamWindow::audioCallback(void* data, Uint8* stream, int len)
{
    auto win = (StreamWindow*)data;
    int num = len / 4;
    s16* samples = (s16*)stream;
    win->client.ReadAudio(samples, num);
    if (win->audioVolume < 256)
        for (int i = 0; i < num * 2; i++)
            samples[i] = (samples[i] * win->audioVolume) >> 8;
}

void StreamWindow::sendInput()
{
    StreamInput input;
    input.Keys = keyMask & emuInstance->joystickMask();
    input.Touch = touching;
    input.X = touchX;
    input.Y = touchY;
    bool blowing = micKey || emuInstance->joystickHotkeyDown(HK_Mic);
    input.Mic = blowing ? 255 : micLevel.load();
    client.SetInput(input);
}

void StreamWindow::micCallback(void* data, Uint8* stream, int len)
{
    auto win = (StreamWindow*)data;
    const s16* samples = (const s16*)stream;
    int peak = 0;
    for (int i = 0; i < len / 2; i++)
        peak = std::max(peak, std::abs((int)samples[i]));
    win->micLevel = std::min(peak / 128, 255);
}

void StreamWindow::updateMic()
{
    u32 now = SDL_GetTicks();
    if (client.IsMicWanted())
    {
        micLastWanted = now;
        if (micTried) return;
        micTried = true;

        auto& cfg = emuInstance->getGlobalConfig();
        if (cfg.GetInt("Mic.InputType") != micInputType_External) return;

        std::string name = cfg.GetString("Mic.Device");
        SDL_AudioSpec want = {}, have;
        want.freq = 48000;
        want.format = AUDIO_S16LSB;
        want.channels = 1;
        want.samples = 512;
        want.callback = micCallback;
        want.userdata = this;
        micDevice = SDL_OpenAudioDevice(name.empty() ? nullptr : name.c_str(), 1, &want, &have, 0);
        if (micDevice) SDL_PauseAudioDevice(micDevice, 0);
        else Platform::Log(Platform::LogLevel::Error, "Mic init failed: %s\n", SDL_GetError());
    }
    else if (micTried && (now - micLastWanted) > 3000)
    {
        if (micDevice) SDL_CloseAudioDevice(micDevice);
        micDevice = 0;
        micLevel = 0;
        micTried = false;
    }
}

void StreamWindow::onTimer()
{
    auto state = client.GetState();
    if (state == StreamClient::Connected)
    {
        sendInput();
        updateMic();

        if (client.GetImage((u32*)screen[0].bits(), (u32*)screen[1].bits(), lastImage))
        {
            message.clear();
            repaint();
        }

        if (++titleCount >= 300)
        {
            titleCount = 0;
            auto stats = client.GetStats();
            setWindowTitle(QString("[%1 fps, %2 ms ping] Shared game - melonDS").arg(stats.FPS).arg(stats.Ping));
        }
    }
    else if (state == StreamClient::Failed || state == StreamClient::Ended)
    {
        timer.stop();
        message = QString::fromStdString(client.GetError());
        setWindowTitle("Shared game - melonDS");
        update();
    }
}

void StreamWindow::setupLayout()
{
    auto& cfg = ((MainWindow*)parentWidget())->getWindowConfig();
    int sizing = cfg.GetInt("ScreenSizing");
    if (sizing == screenSizing_Auto) sizing = screenSizing_Even;

    layout.Setup(width(), height(),
        static_cast<ScreenLayoutType>(cfg.GetInt("ScreenLayout")), screenRot_0Deg,
        static_cast<ScreenSizing>(sizing), cfg.GetInt("ScreenGap"),
        cfg.GetBool("IntegerScaling"), cfg.GetBool("ScreenSwap"), 1, 1);
    numScreens = layout.GetScreenTransforms(screenMatrix[0], screenKind);
}

void StreamWindow::resizeEvent(QResizeEvent* event)
{
    setupLayout();
}

void StreamWindow::paintEvent(QPaintEvent* event)
{
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);

    for (int i = 0; i < numScreens; i++)
    {
        const float* m = screenMatrix[i];
        painter.setTransform(QTransform(m[0], m[1], 0, m[2], m[3], 0, m[4], m[5], 1));
        painter.drawImage(QRect(0, 0, 256, 192), screen[screenKind[i]]);
    }

    if (!message.isEmpty())
    {
        painter.resetTransform();
        painter.fillRect(rect(), QColor(0, 0, 0, 160));
        painter.setPen(Qt::white);
        painter.drawText(rect().adjusted(20, 20, -20, -20), Qt::AlignCenter | Qt::TextWordWrap, message);
    }
}

void StreamWindow::toggleFullscreen()
{
    if (isFullScreen()) showNormal();
    else showFullScreen();
}

void StreamWindow::keyPressEvent(QKeyEvent* event)
{
    if (event->isAutoRepeat()) return;
    keyMask &= ~emuInstance->keyToButtons(event);
    sendInput(); // right away: a tap may be over before the timer fires

    if (emuInstance->keyIsHotkey(event, HK_Mic)) micKey = true;
    else if (emuInstance->keyIsHotkey(event, HK_FullscreenToggle)) toggleFullscreen();
    else if (event->key() == Qt::Key_Escape && isFullScreen()) showNormal();
}

void StreamWindow::keyReleaseEvent(QKeyEvent* event)
{
    if (event->isAutoRepeat()) return;
    keyMask |= emuInstance->keyToButtons(event);
    if (emuInstance->keyIsHotkey(event, HK_Mic)) micKey = false;
    sendInput();
}

void StreamWindow::focusOutEvent(QFocusEvent* event)
{
    keyMask = 0xFFF;
    touching = false;
    micKey = false;
    sendInput();
}

void StreamWindow::mousePressEvent(QMouseEvent* event)
{
    if (event->button() != Qt::LeftButton) return;
    int x = event->pos().x(), y = event->pos().y();
    if (!layout.GetTouchCoords(x, y, false)) return;
    touching = true;
    touchX = x;
    touchY = y;
    sendInput();
}

void StreamWindow::mouseMoveEvent(QMouseEvent* event)
{
    if (!touching) return;
    int x = event->pos().x(), y = event->pos().y();
    if (!layout.GetTouchCoords(x, y, true)) return;
    touchX = x;
    touchY = y;
}

void StreamWindow::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() != Qt::LeftButton) return;
    touching = false;
    sendInput();
}

void StreamWindow::closeEvent(QCloseEvent* event)
{
    if (client.GetState() == StreamClient::Connected)
    {
        auto res = QMessageBox::question(this, "melonDS", "Leave the shared game?");
        if (res != QMessageBox::Yes)
        {
            event->ignore();
            return;
        }
    }
    event->accept();
}
