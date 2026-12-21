/**
 * Lollypop C++ - KDE Connect Manager
 *
 * Talks to the running kdeconnectd over the session bus
 * (org.kde.kdeconnect) using plain GIO. Enumerates paired devices and
 * tracks reachability via the daemon's deviceListChanged /
 * deviceAdded / deviceRemoved / deviceVisibilityChanged signals.
 *
 * Scope note: KDE Connect has no audio-streaming plugin and creates no
 * PulseAudio/PipeWire sink. This manager covers device discovery plus
 * ping/ring actions. Playback control from the phone already works
 * through this application's MPRIS server (kdeconnect_mprisremote).
 */

#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "services/IPlayerService.hpp"

typedef struct _GDBusConnection GDBusConnection;
typedef struct _GDBusProxy GDBusProxy;
typedef struct _GVariant GVariant;

namespace lollypop {

class KdeConnectManager {
public:
    using DevicesChangedCallback =
        std::function<void(const std::vector<KdeDeviceInfo>&)>;

    KdeConnectManager();
    ~KdeConnectManager();

    KdeConnectManager(const KdeConnectManager&) = delete;
    KdeConnectManager& operator=(const KdeConnectManager&) = delete;

    // Connect to the daemon and subscribe to device-list signals.
    // Returns false (manager stays unusable) when kdeconnectd is not
    // reachable on the session bus.
    bool start();
    void stop();

    bool available() const;

    // Synchronous re-read of the paired-device list from the daemon.
    // Fires the devices-changed callback when called from a signal.
    void refresh();

    std::vector<KdeDeviceInfo> devices() const;

    bool ping_device(const std::string& device_id);
    bool ring_device(const std::string& device_id);

    // Remote media control via the device's mprisremote object.
    bool send_media_action(const std::string& device_id, const std::string& action);
    bool seek_media(const std::string& device_id, int position_ms);
    bool set_media_volume(const std::string& device_id, int percent);
    bool set_media_player(const std::string& device_id, const std::string& player);

    void set_devices_changed_callback(DevicesChangedCallback cb);

private:
    static void on_daemon_signal(GDBusConnection* connection,
                                 const char* sender_name,
                                 const char* object_path,
                                 const char* interface_name,
                                 const char* signal_name,
                                 GVariant* parameters,
                                 void* user_data);

    void emit_devices_changed_locked(
        const std::vector<KdeDeviceInfo>& devices) const;

    mutable std::mutex mutex_;
    GDBusConnection* connection_ = nullptr;
    GDBusProxy* daemon_proxy_ = nullptr;
    unsigned int signal_ids_[4] = {0, 0, 0, 0};
    std::vector<KdeDeviceInfo> devices_;
    DevicesChangedCallback devices_changed_callback_;
    bool started_ = false;
};

}  // namespace lollypop
