#pragma once

#include "backend/sysinfo/sysinfo.hpp"
#include "scene/context.hpp"
#include "utils/struct.hpp"

// Collapsed page with the configured readings: CPU, memory, battery and virtual desktop.
namespace CustomView {

/// @brief Island width in pixels while this page is shown: what the items need, at least 220.
/// Between stop and the next start it keeps the last measured value.
[[nodiscard]] float get_width();

/// @brief Builds the page inside `page`, a zero-width group whose x is the page center, and starts sampling.
/// `on_resize` runs when a later reading changes the width get_width() returns.
void start(Object::Context& ctx, Object::Handle page, FontHandle font, void (*on_resize)());

/// @brief Stops sampling and destroys the page's nodes.
void stop();

/// @brief Returns true between start and stop.
[[nodiscard]] bool is_alive();

/// @brief Refreshes the readings named in `u`; does nothing while stopped.
void on_sysinfo(SysInfo::Update u);

}
