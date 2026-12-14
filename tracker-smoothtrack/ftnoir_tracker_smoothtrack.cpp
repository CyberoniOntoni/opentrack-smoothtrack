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
#include <cstdio>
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

    if (server.isListening())
        server.close();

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
#endif

module_status smoothtrack::start_ios()
{
#if defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
    QString detail;
    const qintptr fd = connect_usbmuxd(smoothtrack_ios_port, &detail);
    if (fd < 0)
    {
        qDebug() << "smoothtrack:" << detail;
        return error(tr("Can't connect to SmoothTrack over USB.\n"
                        "1. SmoothTrack is running on the iOS device\n"
                        "2. Device is connected via USB and trusted\n"
                        "3. usbmuxd / Apple Mobile Device Support is available\n"
                        "4. \"Activate USB Connection\" is on in SmoothTrack settings\n"
                        "%1")
                         .arg(detail));
    }

    sock = std::make_unique<QTcpSocket>();
    if (!sock->setSocketDescriptor(fd))
    {
        const QString err = sock->errorString();
        qDebug() << "smoothtrack: setSocketDescriptor failed:" << err;
        close_native_fd(fd);
        sock.reset();
        return error(tr("Can't attach socket to usbmuxd connection — %1").arg(err));
    }

    qDebug() << "smoothtrack: connected to the iOS device over USB";
    sock->moveToThread(this);
    start();
    return status_ok();
#else
    return error(tr("iOS USB support was not compiled in this build (libusbmuxd missing)."));
#endif
}

module_status smoothtrack::start_android()
{
    if (server.isListening())
        server.close();

    const quint16 port = static_cast<quint16>(int(s.android_port));
    if (!server.listen(QHostAddress::LocalHost, port))
    {
        return error(tr("Cannot bind local TCP server on port %1 for Android relay: %2")
                         .arg(port)
                         .arg(server.errorString()));
    }

    const QString adb_exe = adb_client::find_adb(QString(s.adb_path));
    if (adb_exe.isEmpty())
    {
        server.close();
        return error(tr("ADB executable not found.\n"
                        "Please place adb in OpenTrack directory, on system PATH, "
                        "or specify its location in SmoothTrack settings."));
    }

    adb = std::make_unique<adb_client>();
    QString err_detail;
    if (!adb->start(adb_exe, int(s.android_port), int(s.android_port), &err_detail))
    {
        server.close();
        adb.reset();
        return error(err_detail);
    }

    if (!adb->is_running())
    {
        const QString detail = adb->relay_stderr();
        server.close();
        adb->stop();
        adb.reset();
        return error(detail.isEmpty() ? tr("st-relay is not running") : detail);
    }

    if (!server.waitForNewConnection(7000))
    {
        const bool still_running = adb && adb->is_running();
        const QString detail = adb ? adb->relay_stderr() : QString();
        server.close();
        if (adb)
            adb->stop();
        adb.reset();

        if (!still_running)
        {
            return error(detail.isEmpty()
                             ? tr("st-relay exited before connecting over ADB reverse (tcp:%1).").arg(port)
                             : tr("st-relay exited before connecting over ADB reverse:\n%1").arg(detail));
        }

        QString msg = tr("Timed out waiting for st-relay to connect over ADB reverse (tcp:%1).\n"
                         "1. USB debugging authorized\n"
                         "2. adb reverse and st-relay started (see details if present)\n"
                         "3. Phone SmoothTrack destination 127.0.0.1:%1 is for UDP after the relay is up, not for this step")
                          .arg(port);
        if (!detail.isEmpty())
            msg += QLatin1Char('\n') + detail;
        return error(msg);
    }

    QTcpSocket* client = server.nextPendingConnection();
    if (!client)
    {
        server.close();
        if (adb)
            adb->stop();
        adb.reset();
        return error(tr("Failed to accept Android relay connection."));
    }

    qDebug() << "smoothtrack: connected to the Android phone over ADB";
    client->setParent(nullptr);
    client->moveToThread(this);
    sock.reset(client);

    // From here the worker thread owns the connection: it reconnects with its
    // own listener and restarts the relay itself, so free the port and hand
    // it the ADB client.
    server.close();
    adb->move_to_thread(this);

    start();
    return status_ok();
}

module_status smoothtrack::start_tracker(QFrame*)
{
    platform = int(s.platform) == PLATFORM_ANDROID ? PLATFORM_ANDROID : PLATFORM_IOS;
    android_port = static_cast<quint16>(int(s.android_port));

    if (platform == PLATFORM_ANDROID)
        return start_android();
    else
        return start_ios();
}

// The reconnect functions run on the worker thread, so everything they make
// (socket, listener, relay process) belongs to it.

bool smoothtrack::reconnect_ios(QString* error_detail)
{
#if defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
    const qintptr fd = connect_usbmuxd(smoothtrack_ios_port, error_detail);
    if (fd < 0)
        return false;

    auto socket = std::make_unique<QTcpSocket>();
    if (!socket->setSocketDescriptor(fd))
    {
        *error_detail = socket->errorString();
        close_native_fd(fd);
        return false;
    }
    sock = std::move(socket);
    return true;
#else
    *error_detail = QStringLiteral("iOS USB support was not compiled in this build");
    return false;
#endif
}

bool smoothtrack::reconnect_android(QString* error_detail)
{
    if (!adb)
    {
        *error_detail = QStringLiteral("ADB client is gone");
        return false;
    }

    QTcpServer listener;
    if (!listener.listen(QHostAddress::LocalHost, android_port))
    {
        *error_detail = QStringLiteral("can't listen on port %1: %2")
                            .arg(android_port)
                            .arg(listener.errorString());
        return false;
    }

    if (!adb->restart(android_port, android_port, error_detail,
                      [this] { return isInterruptionRequested(); }))
        return false;

    QElapsedTimer waited;
    waited.start();
    while (!listener.waitForNewConnection(250))
    {
        if (isInterruptionRequested())
        {
            *error_detail = QStringLiteral("stopped");
            return false;
        }
        if (!adb->is_running())
        {
            const QString detail = adb->relay_stderr();
            *error_detail = detail.isEmpty() ? QStringLiteral("the relay on the phone exited") : detail;
            return false;
        }
        if (waited.elapsed() > 7000)
        {
            *error_detail = QStringLiteral("timed out waiting for the relay on the phone");
            return false;
        }
    }

    QTcpSocket* client = listener.nextPendingConnection();
    if (!client)
    {
        *error_detail = QStringLiteral("couldn't accept the relay connection");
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

void smoothtrack::run()
{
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
            const bool ok = platform == PLATFORM_ANDROID ? reconnect_android(&why)
                                                         : reconnect_ios(&why);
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
                std::snprintf(buf, sizeof(buf), "smoothtrack: reconnected after %lld s",
                              (long long)((now - lost_at) / 1000));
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
    if (sock)
    {
        sock->abort();
        sock.reset();
    }
    if (adb)
    {
        adb->stop();
        adb.reset();
    }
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
