/* Copyright (c) 2025-2026 CyberoniOntoni
 *
 * Permission to use, copy, modify, and/or distribute this
 * software for any purpose with or without fee is hereby granted,
 * provided that the above copyright notice and this permission
 * notice appear in all copies.
 */

#include "ftnoir_tracker_smoothtrack.h"
#include "rate_monitor.hpp"
#include "api/plugin-api.hpp"

#include <QDebug>
#include <QElapsedTimer>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstddef>
#include <iterator>

#ifdef _WIN32
#   include <winsock2.h>
static void close_native_fd(qintptr fd)
{
    if (fd >= 0)
        ::closesocket(static_cast<SOCKET>(fd));
}
#else
#   include <unistd.h>
static void close_native_fd(qintptr fd)
{
    if (fd >= 0)
        ::close(static_cast<int>(fd));
}
#endif

smoothtrack::smoothtrack() = default;

smoothtrack::~smoothtrack()
{
    requestInterruption();
    wait();

    // only left when the worker never ran
    if (adb)
        adb->stop();
}

#if defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
static qintptr connect_usbmuxd(uint16_t port, QString* error_detail)
{
    usbmuxd_device_info_t* device_list = nullptr;
    const int device_count = usbmuxd_get_device_list(&device_list);

    if (device_count < 1)
    {
        if (device_list)
            usbmuxd_device_list_free(&device_list);
        if (error_detail)
            *error_detail = QObject::tr("No iOS device found via usbmuxd");
        return -1;
    }

    const uint32_t device_handle = device_list[0].handle;
    usbmuxd_device_list_free(&device_list);

    const int fd = usbmuxd_connect(device_handle, port);
    if (fd < 0)
    {
        if (error_detail)
            *error_detail = QObject::tr("usbmuxd_connect failed for port %1 (code %2)")
                                .arg(port)
                                .arg(fd);
        return -1;
    }

    return static_cast<qintptr>(fd);
}

// libusbmuxd can block for up to 15 s when usbmuxd doesn't answer, and it
// can't be interrupted. So the attempt runs on a helper thread, and the
// tracker stops waiting for it once tracking is stopped. A late result is
// closed by the helper. The module stays loaded for the app's lifetime, so
// the helper can outlive the tracker.
static qintptr connect_usbmuxd_stoppable(uint16_t port, QString* error_detail,
                                         const std::function<bool()>& stopped)
{
    struct attempt
    {
        std::mutex lock;
        std::condition_variable done_cv;
        bool done = false;
        bool abandoned = false;
        qintptr fd = -1;
        QString detail;
    };
    auto state = std::make_shared<attempt>();

    std::thread([state, port] {
        QString detail;
        const qintptr fd = connect_usbmuxd(port, &detail);
        std::lock_guard<std::mutex> guard(state->lock);
        if (state->abandoned)
        {
            close_native_fd(fd);
            return;
        }
        state->fd = fd;
        state->detail = detail;
        state->done = true;
        state->done_cv.notify_all();
    }).detach();

    std::unique_lock<std::mutex> guard(state->lock);
    while (!state->done_cv.wait_for(guard, std::chrono::milliseconds(100), [&] { return state->done; }))
    {
        if (stopped())
        {
            state->abandoned = true;
            *error_detail = QStringLiteral("stopped");
            return -1;
        }
    }
    *error_detail = state->detail;
    return state->fd;
}
#endif

module_status smoothtrack::start_tracker(QFrame*)
{
    platform = int(s.platform) == PLATFORM_ANDROID ? PLATFORM_ANDROID : PLATFORM_IOS;
    android_port = static_cast<quint16>(int(s.android_port));

    if (platform == PLATFORM_ANDROID)
    {
        adb_exe = adb_client::find_adb(QString(s.adb_path));
        if (adb_exe.isEmpty())
        {
            return error(tr("ADB executable not found.\n"
                            "Please place adb in OpenTrack directory, on system PATH, "
                            "or specify its location in SmoothTrack settings."));
        }
        // the worker calls start() on it, so the relay process belongs to the worker
        adb = std::make_unique<adb_client>();
    }
#if !defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
    else
        return error(tr("iOS USB support was not compiled in this build (libusbmuxd missing)."));
#endif

    // The worker thread makes the first connection as well as later ones, so
    // the socket, the listener and the relay process are all made and used on
    // that one thread. Wait here for the first result, as before.
    std::future<QString> first = first_connection.get_future();
    start();
    const QString err = first.get();
    if (!err.isEmpty())
    {
        wait();
        return error(err);
    }
    return status_ok();
}

// The connect functions run on the worker thread. "first" is the connection
// made when tracking starts, whose errors go to the user with troubleshooting
// steps; later ones are reconnects, whose errors go to the log.

bool smoothtrack::connect_ios(bool first, QString* error_detail)
{
#if defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
    QString detail;
    const qintptr fd = connect_usbmuxd_stoppable(smoothtrack_ios_port, &detail,
                                                 [this] { return isInterruptionRequested(); });
    if (fd < 0)
    {
        if (first)
        {
            qDebug() << "smoothtrack:" << detail;
            *error_detail = tr("Can't connect to SmoothTrack over USB.\n"
                               "1. SmoothTrack is running on the iOS device\n"
                               "2. Device is connected via USB and trusted\n"
                               "3. usbmuxd / Apple Mobile Device Support is available\n"
                               "4. \"Activate USB Connection\" is on in SmoothTrack settings\n"
                               "%1")
                                .arg(detail);
        }
        else
            *error_detail = detail;
        return false;
    }

    auto socket = std::make_unique<QTcpSocket>();
    if (!socket->setSocketDescriptor(fd))
    {
        const QString err = socket->errorString();
        close_native_fd(fd);
        *error_detail = first ? tr("Can't attach socket to usbmuxd connection — %1").arg(err) : err;
        return false;
    }
    sock = std::move(socket);
    return true;
#else
    (void)first;
    *error_detail = tr("iOS USB support was not compiled in this build (libusbmuxd missing).");
    return false;
#endif
}

bool smoothtrack::connect_android(bool first, QString* error_detail)
{
    const auto stopped = [this] { return isInterruptionRequested(); };
    const quint16 port = android_port;

    if (!adb)
    {
        *error_detail = QStringLiteral("ADB client is gone");
        return false;
    }

    // a relay left from an earlier attempt could attach to the new listener,
    // so end it before listening
    if (!first)
        adb->stop_relay(stopped);
    if (stopped())
    {
        *error_detail = QStringLiteral("stopped");
        return false;
    }

    QTcpServer listener;
    if (!listener.listen(QHostAddress::LocalHost, port))
    {
        *error_detail = tr("Cannot bind local TCP server on port %1 for Android relay: %2")
                            .arg(port)
                            .arg(listener.errorString());
        return false;
    }

    QString detail;
    const bool launched = first ? adb->start(adb_exe, port, port, &detail, stopped)
                                : adb->restart(port, port, &detail, stopped);
    if (!launched)
    {
        *error_detail = detail.isEmpty() ? tr("Can't start st-relay on the phone.") : detail;
        return false;
    }

    QElapsedTimer waited;
    waited.start();
    while (!listener.waitForNewConnection(250))
    {
        if (stopped())
        {
            // the worker's cleanup ends the relay
            *error_detail = QStringLiteral("stopped");
            return false;
        }
        if (!adb->is_running())
        {
            const QString relay_err = adb->relay_stderr();
            adb->stop_relay(stopped);
            if (first)
                *error_detail = relay_err.isEmpty()
                                    ? tr("st-relay exited before connecting over ADB reverse (tcp:%1).").arg(port)
                                    : tr("st-relay exited before connecting over ADB reverse:\n%1").arg(relay_err);
            else
                *error_detail = relay_err.isEmpty() ? QStringLiteral("the relay on the phone exited") : relay_err;
            return false;
        }
        if (waited.elapsed() > 7000)
        {
            const QString relay_err = adb->relay_stderr();
            adb->stop_relay(stopped);
            if (first)
            {
                *error_detail = tr("Timed out waiting for st-relay to connect over ADB reverse (tcp:%1).\n"
                                   "1. USB debugging authorized\n"
                                   "2. adb reverse and st-relay started (see details if present)\n"
                                   "3. Phone SmoothTrack destination 127.0.0.1:%1 is for UDP after the relay is up, not for this step")
                                    .arg(port);
                if (!relay_err.isEmpty())
                    *error_detail += QLatin1Char('\n') + relay_err;
            }
            else
                *error_detail = QStringLiteral("timed out waiting for the relay on the phone");
            return false;
        }
    }

    QTcpSocket* client = listener.nextPendingConnection();
    if (!client)
    {
        adb->stop_relay(stopped);
        *error_detail = first ? tr("Failed to accept Android relay connection.")
                              : QStringLiteral("couldn't accept the relay connection");
        return false;
    }
    client->setParent(nullptr);
    sock.reset(client);
    return true;
}

// error texts can hold several lines of troubleshooting steps; the log gets the first
static std::string first_line(const QString& text)
{
    const QString line = text.section(QLatin1Char('\n'), 0, 0).trimmed();
    return line.isEmpty() ? std::string("unknown error") : line.toStdString();
}

static void log_lines(std::vector<std::string>& lines)
{
    for (const std::string& line : lines)
        qDebug().noquote() << QString::fromStdString(line);
    lines.clear();
}

void smoothtrack::release_connection()
{
    if (sock)
    {
        sock->abort();
        sock.reset();
    }
    if (adb)
    {
        // a stuck ADB server mustn't hold up Stop: give the cleanup on the
        // phone 2 s, then leave the rest
        QElapsedTimer budget;
        budget.start();
        adb->stop([&budget] { return budget.elapsed() > 2000; });
        adb.reset();
    }
}

void smoothtrack::run()
{
    {
        QString why;
        const bool ok = platform == PLATFORM_ANDROID ? connect_android(true, &why)
                                                     : connect_ios(true, &why);
        if (!ok)
        {
            release_connection();
            first_connection.set_value(why.isEmpty() ? tr("Can't connect to SmoothTrack.") : why);
            return;
        }
        qDebug() << (platform == PLATFORM_ANDROID ? "smoothtrack: connected to the Android phone over ADB"
                                                  : "smoothtrack: connected to the iOS device over USB");
        first_connection.set_value(QString());
    }

    QElapsedTimer clock;
    clock.start();
    rate_monitor rate;
    // a connection that keeps dropping logs at most one "lost" line per 10 s,
    // each followed by its "reconnected" line, and failed attempts one line
    // a minute
    line_limiter lost_lines(10000);
    line_limiter retry_lines(60000);
    std::vector<std::string> lines;
    qint64 lost_at = -1;
    bool lost_logged = false;
    rate.start(clock.elapsed());

    auto connection_lost = [&](const QString& why) {
        lost_at = clock.elapsed();
        lost_logged = lost_lines.push(lost_at,
                                      "smoothtrack: connection lost (" + first_line(why) + "), reconnecting",
                                      lines);
        log_lines(lines);
        if (sock)
        {
            sock->abort();
            sock.reset();
        }
    };

    while (!isInterruptionRequested())
    {
        if (!sock || sock->state() != QAbstractSocket::ConnectedState)
        {
            if (sock)
                connection_lost(sock->errorString());

            QString why;
            const bool ok = platform == PLATFORM_ANDROID ? connect_android(false, &why)
                                                         : connect_ios(false, &why);
            if (isInterruptionRequested())
                break;

            if (!ok)
            {
                retry_lines.push(clock.elapsed(),
                                 "smoothtrack: can't reconnect yet: " + first_line(why),
                                 lines);
                log_lines(lines);
                // try again in 2 s, but stop at once when tracking is stopped
                for (int i = 0; i < 20 && !isInterruptionRequested(); i++)
                    msleep(100);
                continue;
            }

            const qint64 now = clock.elapsed();
            if (lost_logged)
            {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "smoothtrack: reconnected after %.1f s",
                              double(now - lost_at) / 1000.0);
                lines.emplace_back(buf);
                log_lines(lines);
            }
            lost_at = -1;
            rate.resume(now);
            continue;
        }

        if (!sock->waitForReadyRead(100))
        {
            if (sock->state() != QAbstractSocket::ConnectedState)
                continue; // handled at the top of the loop

            // the relay runs in an adb shell, which ends when the phone is unplugged
            if (platform == PLATFORM_ANDROID && adb && !adb->is_running())
            {
                connection_lost(QStringLiteral("the relay on the phone stopped"));
                continue;
            }

            rate.tick(clock.elapsed(), lines);
            log_lines(lines);
            continue;
        }

        bool has_new_pose = false;
        double latest_pose[6]{};

        while (sock->bytesAvailable() >= static_cast<qint64>(sizeof(double[6])))
        {
            double pose[6]{};
            const qint64 sz = sock->read(reinterpret_cast<char*>(pose), sizeof(pose));

            if (sz != static_cast<qint64>(sizeof(pose)))
                break;

            bool ok = true;
            for (unsigned i = 0; i < 6; i++)
            {
                const int val = std::fpclassify(pose[i]);
                if (val == FP_NAN || val == FP_INFINITE)
                {
                    ok = false;
                    break;
                }
            }

            if (ok)
            {
                for (unsigned i = 0; i < 6; i++)
                    latest_pose[i] = pose[i];
                has_new_pose = true;
                rate.sample(clock.elapsed(), lines);
            }
            else
                rate.invalid(clock.elapsed(), lines);
        }

        log_lines(lines);

        if (has_new_pose)
        {
            QMutexLocker lock(&mutex);
            for (unsigned i = 0; i < 6; i++)
                last_recv_pose[i] = latest_pose[i];
        }
    }

    // the worker owns the connection and, on Android, the ADB client
    release_connection();
}

void smoothtrack::data(double* data)
{
    QMutexLocker lock(&mutex);
    for (int i = 0; i < 6; i++)
        data[i] = last_recv_pose[i];

    const int values[] = {
        0,
        90,
        -90,
        180,
        -180,
    };
    const int indices[] = {
        s.add_yaw,
        s.add_pitch,
        s.add_roll,
    };

    for (int i = 0; i < 3; i++)
    {
        const int k = indices[i];
        if (k >= 0 && static_cast<std::size_t>(k) < std::size(values))
            data[Yaw + i] += values[k];
    }
}

OPENTRACK_DECLARE_TRACKER(smoothtrack, dialog_smoothtrack, smoothtrack_metadata)
