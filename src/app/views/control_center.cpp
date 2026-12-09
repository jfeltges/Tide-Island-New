#include "app/views/control_center.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <utility>

#include "app/island.hpp"
#include "app/views/widgets.hpp"
#include "scene/animation.hpp"
#include "utils/log.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr float k_width{420.f};
constexpr float k_height{352.f};
constexpr float k_pad{24.f};
constexpr float k_section_gap{22.f};
constexpr float k_tile_gap{12.f};
constexpr float k_tile_w{(k_width - 2 * k_pad - 2 * k_tile_gap) / 3.f};
constexpr float k_tile_h{104.f};
constexpr float k_tile_radius{22.f};
constexpr float k_tile_pad{14.f};
constexpr float k_slider_h{64.f};
constexpr float k_header_h{20.f};
constexpr float k_hit_h{28.f};
constexpr float k_track_h{10.f};

const Color k_tile_on{1.f, 1.f, 1.f, .94f};
const Color k_tile_off{1.f, 1.f, 1.f, .14f};
const Color k_tile_unavailable{1.f, 1.f, 1.f, .06f};
const Color k_ink_on{0.f, 0.f, 0.f, .88f};
const Color k_ink_on_dim{0.f, 0.f, 0.f, .56f};
const Color k_ink_off{1.f, 1.f, 1.f, 1.f};
const Color k_ink_off_dim{1.f, 1.f, 1.f, .6f};
const Color k_ink_unavailable{1.f, 1.f, 1.f, .3f};
const Color k_track{1.f, 1.f, 1.f, .16f};
const Color k_fill{1.f, 1.f, 1.f, .94f};
const Color k_fill_muted{1.f, 1.f, 1.f, .4f};

enum class Tile : uint8_t {
	Wifi,
	Bluetooth,
	NightLight,
};

enum class Slider : uint8_t {
	Volume,
	Brightness,
};

enum class Tone : uint8_t {
	Unavailable,
	Off,
	On,
};

constexpr size_t k_tile_count{3};
constexpr size_t k_slider_count{2};

struct TileNodes {
	Handle box_{}, title_{}, status_{};
	string shown_status_{};
	Tone   shown_tone_{};
	bool   is_painted_{};
};

struct SliderNodes {
	Handle block_{}, percent_{}, hit_{}, track_{}, fill_{};
	string shown_percent_{};
	int    last_sent_{-1};
};

struct Panel {
	Handle                          content_{};
	array<TileNodes, k_tile_count>  tiles_{};
	array<SliderNodes, k_slider_count> sliders_{};
};

Object::Context*          context{};
Handle                    bg{};
ControlCenterView::Fonts  fonts{};
Panel                     panel{};

struct Reading {
	Tone   tone_{};
	string status_{};
};

Reading wifi_reading() {
	const auto w{SysInfo::get_wifi()};
	if(!w)
		return {Tone::Unavailable, "Unavailable"};
	if(!w->is_enabled_)
		return {Tone::Off, "Off"};
	return {Tone::On, w->connection_.empty() ? "On" : w->connection_};
}

Reading bluetooth_reading() {
	const auto b{SysInfo::get_bluetooth()};
	if(!b)
		return {Tone::Unavailable, "Unavailable"};
	if(!b->is_powered_)
		return {Tone::Off, "Off"};
	if(b->connected_ == 0)
		return {Tone::On, "On"};
	return {Tone::On, b->connected_ == 1 ? b->first_device_ : format("{} +{}", b->first_device_, b->connected_ - 1)};
}

Reading night_light_reading() {
	const auto n{SysInfo::get_night_light()};
	if(!n)
		return {Tone::Unavailable, "Unavailable"};
	if(n->is_running_)
		return {Tone::On, "On"};
	return {n->is_suspended_ ? Tone::Off : Tone::Unavailable, "Off"};
}

Reading read_tile(Tile t) {
	switch(t) {
		case Tile::Wifi:
			return wifi_reading();
		case Tile::Bluetooth:
			return bluetooth_reading();
		case Tile::NightLight:
			return night_light_reading();
	}
	unreachable();
}

TileNodes& tile_nodes(Tile t) {
	return panel.tiles_[to_underlying(t)];
}

SliderNodes& slider_nodes(Slider s) {
	return panel.sliders_[to_underlying(s)];
}

Color box_color(Tone t) {
	switch(t) {
		case Tone::Unavailable:
			return k_tile_unavailable;
		case Tone::Off:
			return k_tile_off;
		case Tone::On:
			return k_tile_on;
	}
	unreachable();
}

Color title_color(Tone t) {
	switch(t) {
		case Tone::Unavailable:
			return k_ink_unavailable;
		case Tone::Off:
			return k_ink_off;
		case Tone::On:
			return k_ink_on;
	}
	unreachable();
}

Color status_color(Tone t) {
	switch(t) {
		case Tone::Unavailable:
			return k_ink_unavailable;
		case Tone::Off:
			return k_ink_off_dim;
		case Tone::On:
			return k_ink_on_dim;
	}
	unreachable();
}

void paint_tile(Tile t) {
	TileNodes&    n{tile_nodes(t)};
	const Reading r{read_tile(t)};
	const string  status{Widgets::elide(r.status_, fonts.small_, k_tile_w - 2 * k_tile_pad)};
	if(n.is_painted_ && n.shown_tone_ == r.tone_ && n.shown_status_ == status)
		return;
	if(!n.is_painted_ || n.shown_tone_ != r.tone_) {
		context->rect(n.box_).set_color(box_color(r.tone_));
		context->text(n.title_).set_color(title_color(r.tone_));
		context->text(n.status_).set_color(status_color(r.tone_));
	}
	if(!n.is_painted_ || n.shown_status_ != status)
		context->text(n.status_).set_text(status);
	n.is_painted_  = true;
	n.shown_tone_  = r.tone_;
	n.shown_status_ = status;
}

// Volume may exceed 100%; the bar tops out at its right end while the text keeps counting.
optional<float> read_slider(Slider s) {
	if(s == Slider::Brightness)
		return SysInfo::get_brightness();
	const auto v{SysInfo::get_volume()};
	return v ? optional<float>{v->level_} : nullopt;
}

void paint_slider(Slider s) {
	SliderNodes&      n{slider_nodes(s)};
	const auto        v{read_slider(s)};
	const auto        volume{s == Slider::Volume ? SysInfo::get_volume() : nullopt};
	const bool        is_muted{volume && volume->is_muted_};
	context->set_visible(n.block_, v.has_value());
	if(!v)
		return;

	const string percent{is_muted ? "Muted" : format("{}%", static_cast<int>(lround(*v * 100.f)))};
	if(percent != n.shown_percent_) {
		context->text(n.percent_).set_text(percent);
		n.shown_percent_ = percent;
	}
	const float track_w{context->get_frame(n.track_).width_};
	context->set_size(n.fill_, clamp(*v, 0.f, 1.f) * track_w, k_track_h);
	context->rect(n.fill_).set_color(is_muted ? k_fill_muted : k_fill);
}

void paint_all() {
	for(const Tile t : {Tile::Wifi, Tile::Bluetooth, Tile::NightLight})
		paint_tile(t);
	for(const Slider s : {Slider::Volume, Slider::Brightness})
		paint_slider(s);
}

void toggle(Tile t) {
	switch(t) {
		case Tile::Wifi:
			if(const auto w{SysInfo::get_wifi()})
				SysInfo::set_wifi_enabled(!w->is_enabled_);
			break;
		case Tile::Bluetooth:
			if(const auto b{SysInfo::get_bluetooth()})
				SysInfo::set_bluetooth_powered(!b->is_powered_);
			break;
		case Tile::NightLight:
			if(const auto n{SysInfo::get_night_light()}; n && (n->is_running_ || n->is_suspended_))
				SysInfo::set_night_light(!n->is_running_);
			break;
	}
}

void on_tile(const Object::Event& e) {
	if(e.button_ == Object::Button::Left)
		toggle(static_cast<Tile>(e.tag_));
}

// Maps the pointer to 0..1 along the track, in 1% steps so a drag does not flood the bus.
void on_slider(const Object::Event& e) {
	if(e.button_ != Object::Button::Left)
		return;
	const auto   s{static_cast<Slider>(e.tag_)};
	SliderNodes& n{slider_nodes(s)};
	if(e.type_ == Object::EventType::Press)
		n.last_sent_ = -1;
	const Frame  track{context->get_absolute_frame(n.track_)};
	if(track.width_ <= 0.f)
		return;
	const float level{clamp((e.x_ - track.x_) / track.width_, 0.f, 1.f)};
	const int   percent{static_cast<int>(lround(level * 100.f))};
	if(percent == n.last_sent_)
		return;
	n.last_sent_ = percent;
	if(s == Slider::Volume) {
		// Dragging the volume while muted is a request to hear it.
		if(const auto v{SysInfo::get_volume()}; v && v->is_muted_)
			SysInfo::set_muted(false);
		SysInfo::set_volume(level);
	} else {
		SysInfo::set_brightness(level);
	}
}

Handle make_tile(Handle parent, Tile t, string_view title) {
	TileNodes& n{tile_nodes(t)};
	n.box_ = context->create_rect(parent,
		Object::RectDesc{.frame_ = {0.f, 0.f, k_tile_w, k_tile_h}, .color_ = k_tile_off, .radius_ = k_tile_radius});
	context->set_tag(n.box_, static_cast<uint32_t>(to_underlying(t)));

	Object::LayoutData column{};
	column.dir_     = Object::Direction::Column;
	column.padding_ = Object::Insets::all(k_tile_pad);
	column.spacing_ = 4.f;
	column.align_   = Object::Alignment::Start;
	column.justify_ = Object::Justify::End;
	context->set_layout(n.box_, column);

	n.title_  = Widgets::make_text(*context, n.box_, fonts.title_, k_ink_off);
	n.status_ = Widgets::make_text(*context, n.box_, fonts.small_, k_ink_off_dim);
	context->text(n.title_).set_text(title);
	context->on_click(n.box_, on_tile);
	return n.box_;
}

Handle make_slider(Handle parent, Slider s, string_view label) {
	SliderNodes& n{slider_nodes(s)};

	n.block_ = context->create_group(parent, Frame{0.f, 0.f, 0.f, k_slider_h});
	context->set_size_mode(n.block_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	Object::LayoutData column{};
	column.dir_     = Object::Direction::Column;
	column.spacing_ = 8.f;
	context->set_layout(n.block_, column);

	const Handle header{context->create_group(n.block_, Frame{0.f, 0.f, 0.f, k_header_h})};
	context->set_size_mode(header, Object::Axis::Horizontal, Object::SizeMode::Grow);
	Object::LayoutData bar{};
	bar.align_   = Object::Alignment::Center;
	bar.justify_ = Object::Justify::SpaceBetween;
	context->set_layout(header, bar);
	const Handle title{Widgets::make_text(*context, header, fonts.label_, Color::k_white)};
	context->text(title).set_text(label);
	n.percent_ = Widgets::make_text(*context, header, fonts.label_, k_ink_off_dim);

	// The hit area is taller than the track so the bar is easy to grab.
	n.hit_ = context->create_group(n.block_, Frame{0.f, 0.f, 0.f, k_hit_h});
	context->set_size_mode(n.hit_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->set_layout(n.hit_, Widgets::row(0.f));
	context->set_tag(n.hit_, static_cast<uint32_t>(to_underlying(s)));
	context->on(n.hit_, Object::EventType::Press | Object::EventType::DragStart | Object::EventType::Drag, on_slider);

	n.track_ = context->create_rect(n.hit_,
		Object::RectDesc{.frame_ = {0.f, 0.f, 0.f, k_track_h}, .color_ = k_track, .radius_ = k_track_h / 2.f});
	context->set_size_mode(n.track_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	n.fill_ = context->create_rect(n.track_,
		Object::RectDesc{.frame_ = {0.f, 0.f, 0.f, k_track_h}, .color_ = k_fill, .radius_ = k_track_h / 2.f});
	return n.block_;
}

void build() {
	Object::LayoutData centered{};
	centered.dir_   = Object::Direction::Column;
	centered.align_ = Object::Alignment::Center;
	context->set_layout(bg, centered);
	context->set_clip(bg, true);

	panel.content_ = context->create_group(bg, Frame{0.f, 0.f, k_width, k_height});
	Object::LayoutData column{};
	column.dir_     = Object::Direction::Column;
	column.padding_ = Object::Insets::all(k_pad);
	column.spacing_ = k_section_gap;
	context->set_layout(panel.content_, column);

	const Handle tiles{context->create_group(panel.content_, Frame{0.f, 0.f, 0.f, k_tile_h})};
	context->set_size_mode(tiles, Object::Axis::Horizontal, Object::SizeMode::Grow);
	Object::LayoutData row{};
	row.spacing_ = k_tile_gap;
	context->set_layout(tiles, row);
	make_tile(tiles, Tile::Wifi, "Wi-Fi");
	make_tile(tiles, Tile::Bluetooth, "Bluetooth");
	make_tile(tiles, Tile::NightLight, "Night Light");

	make_slider(panel.content_, Slider::Volume, "Volume");
	make_slider(panel.content_, Slider::Brightness, "Brightness");
}

}

namespace ControlCenterView {

void start(Object::Context& ctx, Handle arg_bg, const Fonts& arg_fonts) {
	if(!arg_bg) {
		Log::logger(Log::LogLevel::Error, "ControlCenterView: invalid background");
		return;
	}
	stop();
	context = &ctx;
	bg      = arg_bg;
	fonts   = arg_fonts;
	build();
	context->layout();
	paint_all();

	context->set_opacity(panel.content_, 0.f);
	context->animate(Object::TAnimDesc{.h_ = panel.content_, .to_ = 1.f, .t_ = Timings::k_smooth, .delay_ = 0.f, .p_ = Prop::Opacity});
}

void stop() {
	if(!panel.content_)
		return;
	context->clear_layout(bg);
	context->set_clip(bg, false);
	context->destroy(panel.content_);
	panel = {};
	bg    = {};
}

void on_sysinfo(SysInfo::Update u) {
	if(!panel.content_)
		return;
	using SysInfo::Update;
	if(SysInfo::has_flag(u, Update::Wifi))
		paint_tile(Tile::Wifi);
	if(SysInfo::has_flag(u, Update::Bluetooth))
		paint_tile(Tile::Bluetooth);
	if(SysInfo::has_flag(u, Update::NightLight))
		paint_tile(Tile::NightLight);
	if(SysInfo::has_flag(u, Update::Volume))
		paint_slider(Slider::Volume);
	if(SysInfo::has_flag(u, Update::Brightness))
		paint_slider(Slider::Brightness);
	Island::request_redraw(true);
}

}
