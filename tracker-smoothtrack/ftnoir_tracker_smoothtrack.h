/* Copyright (c) 2025-2026 CyberoniOntoni
 *
 * Permission to use, copy, modify, and/or distribute this
 * software for any purpose with or without fee is hereby granted,
 * provided that the above copyright notice and this permission
 * notice appear in all copies.
 */

#pragma once
#include "api/plugin-api.hpp"
#include "options/options.hpp"
#include "ui_smoothtrack-controls.h"
#include "adb_client.h"

#include <QMutex>
#include <QTcpSocket>
#include <QTcpServer>
#include <QThread>
#include <cmath>
#include <future>
#include <memory>

#if defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
extern "C" {
#include <usbmuxd.h>
}
#endif

using namespace options;

// SmoothTrack's iOS app always listens on this port for USB connections.
// It isn't a setting: a wrong value only makes the phone refuse the
// connection with no clear error. An old saved "port" value is ignored.
static constexpr quint16 smoothtrack_ios_port = 47047;

enum device_platform
{
    PLATFORM_IOS = 0,
    PLATFORM_ANDROID = 1,
};

struct settings : opts
{
    value<int> platform;
    value<int> android_port;   // Android port (4242)
    value<QString> adb_path;   // Custom ADB executable path
    value<int> add_yaw, add_pitch, add_roll;

    settings()
        : opts("smoothtrack-tracker")
#if defined(OPENTRACK_SMOOTHTRACK_HAVE_USBMUXD)
        , platform(b, "platform", PLATFORM_IOS)
#else
        , platform(b, "platform", PLATFORM_ANDROID)
#endif
        , android_port(b, "android-port", 4242)
        , adb_path(b, "adb-path", "")
        , add_yaw(b, "add-yaw", 0)
        , add_pitch(b, "add-pitch", 0)
        , add_roll(b, "add-roll", 0)
    {
    }
};

class smoothtrack : protected QThread, public ITracker
{
    Q_OBJECT
public:
    smoothtrack();
    ~smoothtrack() override;
    module_status start_tracker(QFrame*) override;
    void data(double* data) override;

protected:
    void run() override;

private:
    bool connect_ios(bool first, QString* error_detail);
    bool connect_android(bool first, QString* error_detail);
    void release_connection();

    // made, used and released on the worker thread only
    std::unique_ptr<QTcpSocket> sock;
    std::unique_ptr<adb_client> adb;
    std::promise<QString> first_connection; // empty when the first connection worked
    QString adb_exe;
    double last_recv_pose[6]{};
    // fixed when tracking starts, read by the worker thread
    int platform = PLATFORM_IOS;
    quint16 android_port = 4242;
    QMutex mutex;
    settings s;
};

class dialog_smoothtrack : public ITrackerDialog
{
    Q_OBJECT
public:
    dialog_smoothtrack();
    void register_tracker(ITracker*) override {}
    void unregister_tracker() override {}

private:
    Ui::UISmoothTrackControls ui;
    settings s;
private slots:
    void doOK();
    void doCancel();
};

class smoothtrack_metadata : public Metadata
{
    Q_OBJECT

    QString name() { return tr("SmoothTrack (USB)"); }
    QIcon icon() { return QIcon(":/images/opentrack.png"); }
};
