#pragma once

#include <cstdint>
#include <optional>

#include <pipewire/pipewire.h>

#include "backend/sysinfo/sysinfo.hpp"

namespace SysInfo::Detail {

/// @brief Source kind packed into epoll event data.
enum class Tag : uint8_t {
	Pipewire,
	Backlight,
	Power,
	PowerPoll,
	Usage,
	Kwin,
	Network,
	Bluetooth,
	Logind,
	ScreenBrightness,
	Notify,
};

/// @brief Registers fd with the epoll instance for events; returns true on success.
bool watch(int fd, Tag tag, uint32_t events);

/// @brief Removes fd from the epoll instance.
void unwatch(int fd);

}

namespace SysInfo::Pipewire {

/// @brief Initializes PipeWire and schedules reconnects.
void init();

/// @brief Tears down PipeWire.
void shutdown();

/// @brief Processes pending PipeWire events; returns true if volume changed.
bool dispatch();

/// @brief Returns the loop that PipeWire objects must live on, or nullptr if unavailable.
pw_loop* get_loop();

/// @brief Returns current volume, or nullopt if unavailable.
std::optional<Volume> get_volume();

/// @brief Writes the perceptual level to every channel of the default sink; the new value arrives through dispatch().
void set_volume(float level);

/// @brief Mutes or unmutes the default sink; the new value arrives through dispatch().
void set_muted(bool is_muted);

}

namespace SysInfo::Backlight {

/// @brief Uses PowerDevil when it runs, otherwise finds a sysfs backlight device and watches its brightness.
void init();

/// @brief Processes logind replies on the write connection, then re-reads brightness; returns true if it changed.
bool dispatch_bus();

/// @brief Asks logind to set the backlight to level 0..1; the new value arrives through dispatch().
void set_brightness(float level);

/// @brief Stops watching the backlight device.
void shutdown();

/// @brief Re-reads brightness after a notification; returns true if it changed.
bool dispatch();

/// @brief Returns current brightness 0..1, or nullopt if unavailable.
std::optional<float> get_brightness();

}

namespace SysInfo::ScreenBrightness {

/// @brief Connects to PowerDevil on the session bus and picks the built-in display; returns false if it is unavailable.
bool init();

/// @brief Drops the PowerDevil connection.
void shutdown();

/// @brief Returns true while connected to PowerDevil.
bool is_active();

/// @brief Processes pending PowerDevil signals; returns true if brightness changed or the connection was lost.
bool dispatch();

/// @brief Returns current brightness 0..1, or nullopt if not connected.
std::optional<float> get_brightness();

/// @brief Asks PowerDevil to set the built-in display to level 0..1 without waiting for the result.
void set_brightness(float level);

}

namespace SysInfo::Usage {

/// @brief Drains the sampling timer and re-reads usage; returns true if it changed.
bool dispatch();

}

namespace SysInfo::Supply {

/// @brief Starts watching power state: UPower if available, otherwise sysfs uevents plus a poll timer.
void init();

/// @brief Stops watching power state.
void shutdown();

/// @brief Drains pending power events; returns true if power state changed.
bool dispatch();

/// @brief Re-reads sysfs on the fallback poll timer; returns true if power state changed.
bool poll();

/// @brief Returns current power state, or nullopt if unavailable.
std::optional<Power> get_power();

}

#ifdef TIDE_HAS_UPOWER
namespace SysInfo::Upower {

/// @brief Connects to UPower on the system bus; returns false if it is unavailable.
bool init();

/// @brief Drops the UPower connection.
void shutdown();

/// @brief Returns true while connected to UPower.
bool is_active();

/// @brief Processes pending UPower signals; returns true if power state changed or the connection was lost.
bool dispatch();

/// @brief Returns current power state, or nullopt if not connected.
std::optional<Power> get_power();

}
#endif

namespace SysInfo::Kwin {

/// @brief Connects to KWin on the session bus; returns false if it is unavailable.
bool init();

/// @brief Drops the KWin connection.
void shutdown();

/// @brief Processes pending KWin signals; returns the sources that changed, or both if the connection was lost.
Update dispatch();

/// @brief Returns the current virtual desktop, or nullopt if not connected.
std::optional<Desktop> get_desktop();

/// @brief Returns Night Light state, or nullopt if not connected.
std::optional<NightLight> get_night_light();

/// @brief Suspends Night Light (inhibit, cookie kept) or resumes it (uninhibit that cookie).
void set_night_light(bool is_on);

}

namespace SysInfo::Network {

/// @brief Connects to NetworkManager on the system bus; returns false if it or a wireless device is missing.
bool init();

/// @brief Drops the NetworkManager connection.
void shutdown();

/// @brief Processes pending NetworkManager signals; returns true if Wi-Fi state changed or the connection was lost.
bool dispatch();

/// @brief Returns Wi-Fi state, or nullopt if not connected.
std::optional<Wifi> get_wifi();

/// @brief Sets WirelessEnabled without waiting for the result.
void set_wifi_enabled(bool is_enabled);

}

namespace SysInfo::Bluez {

/// @brief Connects to BlueZ on the system bus; returns false if it or an adapter is missing.
bool init();

/// @brief Drops the BlueZ connection.
void shutdown();

/// @brief Processes pending BlueZ signals; returns true if Bluetooth state changed or the connection was lost.
bool dispatch();

/// @brief Returns Bluetooth state, or nullopt if not connected.
std::optional<Bluetooth> get_bluetooth();

/// @brief Sets Powered on the first adapter without waiting for the result.
void set_bluetooth_powered(bool is_powered);

}

namespace SysInfo::Notifications {

/// @brief Starts monitoring Notify calls on the session bus; returns false if the bus refuses.
bool init();

/// @brief Drops the monitor connection and the queue.
void shutdown();

/// @brief Processes pending bus messages; returns true if a notification was queued.
bool dispatch();

/// @brief Pops the oldest queued notification.
std::optional<Notification> take();

/// @brief Puts a taken notification back at the front of the queue.
void requeue(const Notification& n);

/// @brief Pops the queued notification that replaces the taken one with this ticket.
std::optional<Notification> take_replacement(uint64_t ticket);

}
