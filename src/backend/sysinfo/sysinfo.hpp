#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace SysInfo {

/// @brief Bitmask of sources that changed in a single update.
enum class Update : uint16_t {
	None         = 0,
	Volume       = 1,
	Brightness   = 2,
	Power        = 4,
	Usage        = 8,
	Wifi         = 16,
	Bluetooth    = 32,
	NightLight   = 64,
	Desktop      = 128,
	Notification = 256,
};

/// @brief Combines update flags.
[[nodiscard]] constexpr Update operator|(Update a, Update b) {
	return static_cast<Update>(std::to_underlying(a) | std::to_underlying(b));
}

/// @brief Returns true if flag u is set in set.
[[nodiscard]] constexpr bool has_flag(Update set, Update u) {
	return (std::to_underlying(set) & std::to_underlying(u)) != 0;
}

/// @brief Current audio output volume.
struct Volume {
	float level_{}; // perceptual (cubic, like wpctl/pavucontrol), 1.0 = 100%, may exceed 1
	bool  is_muted_{};
	/// @brief Compares level and mute state.
	bool operator==(const Volume&) const = default;
};

/// @brief Battery charge state.
enum class Charge : uint8_t {
	Unknown,
	Charging,
	Discharging,
	NotCharging, // plugged but held (charge limit / thresholds)
	Full,
};

/// @brief Current power supply state.
struct Power {
	bool               is_plugged_{};
	std::optional<int> battery_{}; // percent, nullopt on machines without one
	Charge             status_{};
	/// @brief Compares all fields.
	bool operator==(const Power&) const = default;
};

/// @brief Wi-Fi radio and active connection, from NetworkManager.
struct Wifi {
	bool        is_enabled_{};
	std::string connection_{}; // Id of the active 802-11-wireless connection, empty when none
	/// @brief Compares all fields.
	bool operator==(const Wifi&) const = default;
};

/// @brief First Bluetooth adapter and its connected devices, from BlueZ.
struct Bluetooth {
	bool        is_powered_{};
	uint32_t    connected_{};    // devices with Connected=true
	std::string first_device_{}; // Alias of one connected device, empty when none
	/// @brief Compares all fields.
	bool operator==(const Bluetooth&) const = default;
};

/// @brief KWin Night Light state.
struct NightLight {
	bool is_running_{};
	bool is_suspended_{}; // we hold the inhibit that stopped it, so we can resume it; KWin has no other way to turn it on
	/// @brief Compares all fields.
	bool operator==(const NightLight&) const = default;
};

/// @brief Current KWin virtual desktop.
struct Desktop {
	std::string id_{}; // KWin's stable id; the index shifts when a desktop is added or removed before this one
	uint32_t    index_{}; // 1-based position of the current desktop
	uint32_t    count_{};
	std::string name_{};
	/// @brief Compares all fields.
	bool operator==(const Desktop&) const = default;
};

/// @brief A desktop notification observed on the session bus.
struct Notification {
	std::string app_{}, summary_{}, body_{};
	uint8_t     urgency_{1}; // 0 low, 1 normal, 2 critical
	uint64_t    ticket_{};   // names this notification to take_replacement()
};

/// @brief Initializes all sources and the epoll fd.
void init();

/// @brief Shuts down all sources and closes the epoll fd.
void shutdown();

// Single epoll fd covering every source; add it to the main poll with POLLIN.
/// @brief Returns the epoll fd to poll for readiness.
[[nodiscard]] int get_fd();

/// @brief Processes ready sources and notifies the listener of changes.
void process();

/// @brief Registers the listener invoked with changed sources after process().
void set_listener(void (*listener)(Update));

// nullopt = source unavailable (no PipeWire / no backlight / no power_supply).
/// @brief Returns current audio volume, or nullopt if unavailable.
[[nodiscard]] std::optional<Volume> get_volume();

/// @brief Returns current backlight brightness 0..1, or nullopt if unavailable.
[[nodiscard]] std::optional<float> get_brightness();

// Plug/unplug and status changes are pushed by the kernel; the percentage only refreshes
// when the firmware reports it (most laptops do every few %).
/// @brief Returns current power state, or nullopt if unavailable.
[[nodiscard]] std::optional<Power> get_power();

/// @brief Returns Wi-Fi state, or nullopt if NetworkManager or a wireless device is unavailable.
[[nodiscard]] std::optional<Wifi> get_wifi();

/// @brief Returns Bluetooth state, or nullopt if BlueZ or an adapter is unavailable.
[[nodiscard]] std::optional<Bluetooth> get_bluetooth();

/// @brief Returns Night Light state, or nullopt if KWin is unavailable.
[[nodiscard]] std::optional<NightLight> get_night_light();

/// @brief Returns the current virtual desktop, or nullopt if KWin is unavailable.
[[nodiscard]] std::optional<Desktop> get_desktop();

/// @brief Pops the oldest queued notification (queue cap 8, drops the oldest when full).
/// A notification that replaces a queued one takes its place in the queue.
[[nodiscard]] std::optional<Notification> take_notification();

/// @brief Puts a taken notification back at the front of the queue, e.g. when it was cut short.
void requeue_notification(const Notification& n);

/// @brief Pops the queued notification that replaces the taken one with this ticket.
/// Works when the server's reply was seen, which is almost always before the notification is taken.
[[nodiscard]] std::optional<Notification> take_replacement(uint64_t ticket);

// Writes are fire-and-forget. State comes back through the normal change signals, so the UI never
// shows a value it did not read.

/// @brief Sets the output volume, perceptual 0..1 (cubic, like the reader).
void set_volume(float level);

/// @brief Mutes or unmutes the output.
void set_muted(bool is_muted);

/// @brief Sets the backlight brightness, 0..1.
void set_brightness(float level);

/// @brief Turns the Wi-Fi radio on or off.
void set_wifi_enabled(bool is_enabled);

/// @brief Powers the first Bluetooth adapter on or off.
void set_bluetooth_powered(bool is_powered);

/// @brief Turns Night Light on, or suspends it until turned on again.
void set_night_light(bool is_on);

}
