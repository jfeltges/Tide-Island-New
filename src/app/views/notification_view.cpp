#include "app/views/notification_view.hpp"

#include <chrono>
#include <optional>
#include <string>

#include "app/API.hpp"
#include "app/island.hpp"
#include "app/views/widgets.hpp"
#include "scene/animation.hpp"

using namespace std;
using namespace std::chrono_literals;

namespace {

constexpr float k_width{400.f};
constexpr float k_height{68.f};
constexpr float k_pad{38.f};
constexpr float k_line_gap{7.f};
constexpr unsigned k_app_size{11};
constexpr unsigned k_summary_size{14};
constexpr unsigned k_body_size{12};
constexpr auto  k_normal_time{5s};
constexpr auto  k_critical_time{10s};

constexpr uint8_t k_urgency_low{0};
constexpr uint8_t k_urgency_critical{2};

const Color k_app_color{1.f, 1.f, 1.f, .55f};
const Color k_body_color{1.f, 1.f, 1.f, .78f};

FontHandle              app_font{};
FontHandle              summary_font{};
FontHandle              body_font{};
Object::Context*        context{};
Object::Handle          content{};
Timer::EventHandle      hide_timer{};
SysInfo::Notification   current{};
bool                    is_released{}; // the card was dismissed or replaced, not taken over by another state

void (*switch_state)(StateType){};
void (*leave)(){};

bool is_open() {
	return static_cast<bool>(content);
}

// Pops queued notifications until one is worth showing.
optional<SysInfo::Notification> take_next() {
	while(auto n{SysInfo::take_notification()}) {
		if(n->urgency_ != k_urgency_low)
			return n;
	}
	return nullopt;
}

bool can_open() {
	// A swipe raises the priority while the pointer is down; on_swipe_page calls on_idle once it settles.
	if(Island::get_island().current_priority_ > Island::k_priority_sys_info)
		return false;
	switch(Island::get_state()) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
		case StateType::Osd:
			return true;
		case StateType::MusicPlayer:
		case StateType::ControlCenter:
		case StateType::Notification:
			return false;
	}
	return false;
}

void on_timeout() {
	hide_timer = {};
	if(is_open())
		NotificationView::dismiss();
}

void open_next() {
	const auto n{take_next()};
	if(!n)
		return;
	current = *n;
	switch_state(StateType::Notification);
}

// A notification that replaces the one on screen takes its place; the card is rebuilt and the timer restarts.
void replace_current() {
	const auto n{SysInfo::take_replacement(current.ticket_)};
	if(!n)
		return;
	if(n->urgency_ == k_urgency_low) {
		NotificationView::dismiss();
		return;
	}
	is_released = true;
	current     = *n;
	switch_state(StateType::Notification);
}

void add_line(const string& text, FontHandle font, const Color& color) {
	if(text.empty())
		return;
	const Object::Handle t{Widgets::make_text(*context, content, font, color)};
	context->text(t).set_text(Widgets::elide(text, font, k_width - 2 * k_pad));
}

}

namespace NotificationView {

void init(Object::Context& arg_ctx, void (*arg_switch_state)(StateType), void (*arg_leave)()) {
	context      = &arg_ctx;
	app_font     = Api::load_font("Sans Serif", k_app_size, Text::Weight::Medium);
	summary_font = Api::load_font("Sans Serif", k_summary_size, Text::Weight::Bold);
	body_font    = Api::load_font("Sans Serif", k_body_size, Text::Weight::Medium);
	switch_state = arg_switch_state;
	leave        = arg_leave;
}

void on_idle() {
	if(!is_open() && can_open())
		open_next();
}

void on_sysinfo(SysInfo::Update u) {
	if(!SysInfo::has_flag(u, SysInfo::Update::Notification))
		return;
	if(is_open())
		replace_current();
	else
		on_idle();
}

void start(Object::Handle bg) {
	stop();
	if(!bg)
		return;
	is_released = false;

	Object::LayoutData centered{};
	centered.dir_     = Object::Direction::Column;
	centered.align_   = Object::Alignment::Center;
	centered.justify_ = Object::Justify::Center;
	context->set_layout(bg, centered);
	context->set_clip(bg, true);

	content = context->create_group(bg, Frame{0.f, 0.f, k_width, k_height});
	Object::LayoutData column{};
	column.dir_     = Object::Direction::Column;
	column.padding_ = Object::Insets::xy(k_pad, 0.f);
	column.spacing_ = k_line_gap;
	column.justify_ = Object::Justify::Center;
	context->set_layout(content, column);

	add_line(current.app_, app_font, k_app_color);
	add_line(current.summary_.empty() ? current.body_ : current.summary_, summary_font, Color::k_white);
	if(!current.summary_.empty())
		add_line(current.body_, body_font, k_body_color);

	context->set_opacity(content, 0.f);
	context->animate(Object::TAnimDesc{.h_ = content, .to_ = 1.f, .t_ = Timings::k_smooth, .delay_ = 0.f, .p_ = Prop::Opacity});
	hide_timer = Api::push_event(current.urgency_ == k_urgency_critical ? k_critical_time : k_normal_time, on_timeout, 0.f);
}

void stop() {
	Api::cancel_event(hide_timer);
	hide_timer = {};
	if(!content)
		return;
	if(!is_released)
		SysInfo::requeue_notification(current);
	context->clear_layout(context->parent(content));
	context->set_clip(context->parent(content), false);
	context->destroy(content);
	content = {};
}

void dismiss() {
	if(Island::get_state() != StateType::Notification)
		return;
	is_released = true;
	if(const auto n{take_next()}) {
		current = *n;
		switch_state(StateType::Notification);
	} else {
		leave();
	}
}

}
