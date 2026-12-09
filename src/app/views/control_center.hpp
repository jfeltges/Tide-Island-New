#pragma once

#include "backend/sysinfo/sysinfo.hpp"
#include "scene/context.hpp"
#include "utils/struct.hpp"

// Expanded panel with Wi-Fi, Bluetooth and Night Light toggles and volume / brightness sliders.
// It reads SysInfo getters only; every change it asks for comes back through SysInfo updates.
namespace ControlCenterView {

/// @brief Font handles used by the control center.
struct Fonts {
	FontHandle title_{};
	FontHandle label_{};
	FontHandle small_{};
};

/// @brief Builds and shows the control center on the given background.
void start(Object::Context& ctx, Object::Handle bg, const Fonts& fonts);

/// @brief Destroys the control center's nodes.
void stop();

/// @brief Repaints the parts named in `u`; does nothing while stopped.
void on_sysinfo(SysInfo::Update u);

}
