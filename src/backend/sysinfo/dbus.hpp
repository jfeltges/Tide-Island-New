#pragma once

#include <cstdint>

#include <systemd/sd-bus.h>

// Helpers shared by the sd-bus sources. Each source still owns its own connection.
namespace SysInfo::Dbus {

/// @brief Longest an init-time blocking call may take.
inline constexpr uint64_t k_call_timeout_us{2'000'000};

/// @brief Runs sd_bus_process until the queue is empty; returns a negative errno if the connection broke.
inline int drain(sd_bus* bus) {
	int r{};
	while((r = sd_bus_process(bus, nullptr)) > 0) {
	}
	return r;
}

/// @brief Reads a variant holding a bool.
inline int read_bool(sd_bus_message* m, bool& out) {
	int       value{};
	const int r{sd_bus_message_read(m, "v", "b", &value)};
	if(r >= 0)
		out = value != 0;
	return r;
}

}
