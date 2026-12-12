/**
 * Lollypop C++ - KDE Connect Manager Implementation
 */

#include "kdeconnect_manager.hpp"

#include <gio/gio.h>

#include <array>
#include <cstring>
#include <iostream>
#include <utility>

namespace lollypop {
namespace {

constexpr const char* kBusName = "org.kde.kdeconnect";
constexpr const char* kDaemonPath = "/modules/kdeconnect";
constexpr const char* kDaemonInterface = "org.kde.kdeconnect.daemon";
constexpr const char* kDeviceInterface = "org.kde.kdeconnect.device";
constexpr const char* kMprisControlPlugin = "kdeconnect_mpriscontrol";
constexpr const char* kMprisRemotePlugin = "kdeconnect_mprisremote";
constexpr int kCallTimeoutMs = 3000;

std::string device_object_path(const std::string& device_id) {
    return std::string("/modules/kdeconnect/devices/") + device_id;
}

// Synchronous proxy creation; caller owns (g_object_unref).
GDBusProxy* make_proxy(GDBusConnection* connection,
                       const std::string& object_path,
                       const char* interface_name) {
    GError* error = nullptr;
    GDBusProxy* proxy = g_dbus_proxy_new_sync(
        connection, G_DBUS_PROXY_FLAGS_NONE, nullptr, kBusName,
        object_path.c_str(), interface_name, nullptr, &error);
    if (error != nullptr) {
        std::cerr << "KdeConnectManager: proxy failed: " << error->message
                  << std::endl;
        g_error_free(error);
        return nullptr;
    }
    return proxy;
}

bool call_bool_method(GDBusConnection* connection,
                      const std::string& object_path,
                      const char* interface_name,
                      const char* method,
                      GVariant* parameters) {
    GDBusProxy* proxy = make_proxy(connection, object_path, interface_name);
    if (proxy == nullptr) return false;
    GError* error = nullptr;
    // g_dbus_proxy_call_sync takes ownership of `parameters`.
    GVariant* result = g_dbus_proxy_call_sync(
        proxy, method, parameters, G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs,
        nullptr, &error);
    g_object_unref(proxy);
    if (error != nullptr) {
        std::cerr << "KdeConnectManager: call " << method << " failed: "
                  << error->message << std::endl;
        g_error_free(error);
        return false;
    }
    if (result != nullptr) g_variant_unref(result);
    return true;
}

// Read a Device property; uses the cached value, falling back to Get.
bool device_property(GDBusProxy* proxy, const char* property,
                     std::string& text_value, bool& bool_value,
                     bool want_bool) {
    // get_cached_property returns transfer-none; the Get fallback below
    // produces a referenced inner value that we own.
    GVariant* cached =
        g_dbus_proxy_get_cached_property(proxy, property);
    bool owned = false;
    if (cached == nullptr) {
        GError* error = nullptr;
        GVariant* result = g_dbus_proxy_call_sync(
            proxy, "org.freedesktop.DBus.Properties.Get",
            g_variant_new("(ss)", kDeviceInterface, property),
            G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, &error);
        if (error != nullptr) {
            g_error_free(error);
            return false;
        }
        g_variant_get(result, "(v)", &cached);
        if (cached != nullptr) {
            cached = g_variant_ref(cached);
            owned = true;
        }
        g_variant_unref(result);
    }
    if (want_bool) {
        bool_value = g_variant_get_boolean(cached) != FALSE;
    } else {
        const char* text = g_variant_get_string(cached, nullptr);
        text_value = text != nullptr ? text : "";
    }
    if (owned && cached != nullptr) g_variant_unref(cached);
    return true;
}

bool device_has_plugin(GDBusProxy* proxy, const char* plugin) {
    GError* error = nullptr;
    GVariant* result = g_dbus_proxy_call_sync(
        proxy, "hasPlugin", g_variant_new("(s)", plugin),
        G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, &error);
    if (error != nullptr) {
        g_error_free(error);
        return false;
    }
    bool enabled = false;
    g_variant_get(result, "(b)", &enabled);
    g_variant_unref(result);
    return enabled;
}

}  // namespace

KdeConnectManager::KdeConnectManager() = default;

KdeConnectManager::~KdeConnectManager() { stop(); }

bool KdeConnectManager::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) return true;

    GError* error = nullptr;
    connection_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (connection_ == nullptr) {
        if (error != nullptr) {
            std::cerr << "KdeConnectManager: no session bus: "
                      << error->message << std::endl;
            g_error_free(error);
        }
        return false;
    }

    daemon_proxy_ = make_proxy(connection_, kDaemonPath, kDaemonInterface);
    if (daemon_proxy_ == nullptr ||
        g_dbus_proxy_get_name_owner(daemon_proxy_) == nullptr) {
        std::cerr << "KdeConnectManager: kdeconnectd not on session bus"
                  << std::endl;
        if (daemon_proxy_ != nullptr) {
            g_object_unref(daemon_proxy_);
            daemon_proxy_ = nullptr;
        }
        g_object_unref(connection_);
        connection_ = nullptr;
        return false;
    }

    const std::array<const char*, 4> signals = {
        "deviceListChanged", "deviceAdded", "deviceRemoved",
        "deviceVisibilityChanged"};
    for (size_t i = 0; i < signals.size(); ++i) {
        signal_ids_[i] = g_dbus_connection_signal_subscribe(
            connection_, kBusName, kDaemonInterface, signals[i],
            kDaemonPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            &KdeConnectManager::on_daemon_signal, this, nullptr);
    }
    started_ = true;
    return true;
}

void KdeConnectManager::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (connection_ != nullptr) {
        for (unsigned int id : signal_ids_) {
            if (id != 0) g_dbus_connection_signal_unsubscribe(connection_, id);
        }
    }
    for (unsigned int& id : signal_ids_) id = 0;
    if (daemon_proxy_ != nullptr) {
        g_object_unref(daemon_proxy_);
        daemon_proxy_ = nullptr;
    }
    if (connection_ != nullptr) {
        g_object_unref(connection_);
        connection_ = nullptr;
    }
    started_ = false;
}

bool KdeConnectManager::available() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return started_ && daemon_proxy_ != nullptr &&
           g_dbus_proxy_get_name_owner(daemon_proxy_) != nullptr;
}

void KdeConnectManager::set_devices_changed_callback(
    DevicesChangedCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    devices_changed_callback_ = std::move(cb);
}

std::vector<KdeDeviceInfo> KdeConnectManager::devices() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return devices_;
}

void KdeConnectManager::emit_devices_changed_locked(
    const std::vector<KdeDeviceInfo>& devices) const {
    DevicesChangedCallback cb = devices_changed_callback_;
    if (cb) cb(devices);
}

/*static*/ void KdeConnectManager::on_daemon_signal(
    GDBusConnection* /*connection*/, const char* /*sender_name*/,
    const char* /*object_path*/, const char* /*interface_name*/,
    const char* /*signal_name*/, GVariant* /*parameters*/,
    void* user_data) {
    auto* self = static_cast<KdeConnectManager*>(user_data);
    if (self != nullptr) self->refresh();
}

void KdeConnectManager::refresh() {
    std::vector<KdeDeviceInfo> found;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || daemon_proxy_ == nullptr) return;

        GError* error = nullptr;
        GVariant* result = g_dbus_proxy_call_sync(
            daemon_proxy_, "devices",
            g_variant_new("(bb)", FALSE, TRUE), G_DBUS_CALL_FLAGS_NONE,
            kCallTimeoutMs, nullptr, &error);
        if (error != nullptr) {
            std::cerr << "KdeConnectManager: devices() failed: "
                      << error->message << std::endl;
            g_error_free(error);
            return;
        }

        GVariantIter* iter = nullptr;
        g_variant_get(result, "(as)", &iter);
        const char* id_text = nullptr;
        std::vector<std::string> ids;
        while (g_variant_iter_next(iter, "&s", &id_text)) {
            ids.emplace_back(id_text != nullptr ? id_text : "");
        }
        g_variant_iter_free(iter);
        g_variant_unref(result);

        for (const std::string& id : ids) {
            if (id.empty()) continue;
            GDBusProxy* proxy = make_proxy(connection_,
                                           device_object_path(id),
                                           kDeviceInterface);
            if (proxy == nullptr) continue;

            KdeDeviceInfo info;
            info.id = id;
            std::string text;
            bool flag = false;
            if (device_property(proxy, "name", text, flag, false)) {
                info.name = text;
            }
            if (device_property(proxy, "type", text, flag, false)) {
                info.type = text;
            }
            if (device_property(proxy, "isPaired", text, flag, true)) {
                info.paired = flag;
            }
            if (device_property(proxy, "isReachable", text, flag, true)) {
                info.reachable = flag;
            }
            info.media_control =
                device_has_plugin(proxy, kMprisControlPlugin);
            info.media_remote =
                device_has_plugin(proxy, kMprisRemotePlugin);
            g_object_unref(proxy);
            found.push_back(std::move(info));
        }
        devices_ = found;
    }
    emit_devices_changed_locked(found);
}

bool KdeConnectManager::ping_device(const std::string& device_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || connection_ == nullptr || device_id.empty()) {
        return false;
    }
    return call_bool_method(connection_,
                            device_object_path(device_id) + "/ping",
                            "org.kde.kdeconnect.device.ping", "sendPing",
                            g_variant_new("()"));
}

bool KdeConnectManager::ring_device(const std::string& device_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || connection_ == nullptr || device_id.empty()) {
        return false;
    }
    return call_bool_method(connection_,
                            device_object_path(device_id) + "/findmyphone",
                            "org.kde.kdeconnect.device.findmyphone", "ring",
                            g_variant_new("()"));
}

}  // namespace lollypop
