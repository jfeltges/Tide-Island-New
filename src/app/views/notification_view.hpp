#pragma once

#include "backend/sysinfo/sysinfo.hpp"
#include "scene/context.hpp"
#include "utils/struct.hpp"

// Shows desktop notifications from SysInfo in the island, one at a time. Low urgency ones are skipped.
// It opens itself like the OSD, but never over an expanded view: items stay queued in SysInfo until
// the island is at rest again.
namespace NotificationView {

/// @brief Registers the context and the two state-switch callbacks, and loads the view's fonts.
/// `switch_state` opens the notification state; `leave` returns the island to its resting page.
void init(Object::Context& ctx, void (*switch_state)(StateType), void (*leave)());

/// @brief Shows the next queued notification if the island is at rest or showing an OSD.
void on_idle();

/// @brief Reacts to Update::Notification; does nothing for other updates.
void on_sysinfo(SysInfo::Update u);

/// @brief Builds the current notification on the given background.
void start(Object::Handle bg);

/// @brief Cancels the timer and destroys the nodes.
void stop();

/// @brief Moves on to the next queued notification, or leaves the state when none is left.
void dismiss();

}
