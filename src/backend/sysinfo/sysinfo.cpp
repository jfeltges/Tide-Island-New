#include "backend/sysinfo/sysinfo.hpp"

#include <array>
#include <cerrno>
#include <cstring>

#include <sys/epoll.h>
#include <unistd.h>

#include "backend/sysinfo/source.hpp"
#include "backend/sysinfo/usage.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

int epoll_fd{-1};

void (*listener)(SysInfo::Update){};

uint64_t pack(int fd, SysInfo::Detail::Tag tag) {
	return static_cast<uint64_t>(to_underlying(tag)) << 32 | static_cast<uint32_t>(fd);
}

}

namespace SysInfo {

namespace Detail {

bool watch(int fd, Tag tag, uint32_t events) {
	epoll_event ev{.events = events, .data = {.u64 = pack(fd, tag)}};
	if(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) == 0)
		return true;
	Log::logger(Log::LogLevel::Warning, "SysInfo: epoll_ctl add failed: {}", strerror(errno));
	return false;
}

void unwatch(int fd) {
	if(epoll_fd != -1)
		epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
}

}

void init() {
	if(epoll_fd != -1)
		return;
	epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if(epoll_fd == -1) {
		Log::logger(Log::LogLevel::Error, "SysInfo: epoll_create1 failed: {}", strerror(errno));
		return;
	}
	Pipewire::init();
	Backlight::init();
	Supply::init();
	Kwin::init();
	Network::init();
	Bluez::init();
	Notifications::init();
}

void shutdown() {
	Usage::stop();
	Notifications::shutdown();
	Bluez::shutdown();
	Network::shutdown();
	Kwin::shutdown();
	Supply::shutdown();
	Backlight::shutdown();
	Pipewire::shutdown();
	if(epoll_fd != -1)
		close(epoll_fd);
	epoll_fd = -1;
}

int get_fd() {
	return epoll_fd;
}

void process() {
	if(epoll_fd == -1)
		return;
	array<epoll_event, 16> evs{};
	const int              n{epoll_wait(epoll_fd, evs.data(), evs.size(), 0)};
	Update                 changed{};
	for(int i{0}; i < n; ++i) {
		switch(static_cast<Detail::Tag>(evs[i].data.u64 >> 32)) {
			case Detail::Tag::Pipewire:
				if(Pipewire::dispatch())
					changed = changed | Update::Volume;
				break;
			case Detail::Tag::Backlight:
				if(Backlight::dispatch())
					changed = changed | Update::Brightness;
				break;
			case Detail::Tag::Power:
				if(Supply::dispatch())
					changed = changed | Update::Power;
				break;
			case Detail::Tag::PowerPoll:
				if(Supply::poll())
					changed = changed | Update::Power;
				break;
			case Detail::Tag::Usage:
				if(Usage::dispatch())
					changed = changed | Update::Usage;
				break;
			case Detail::Tag::Kwin:
				changed = changed | Kwin::dispatch();
				break;
			case Detail::Tag::Network:
				if(Network::dispatch())
					changed = changed | Update::Wifi;
				break;
			case Detail::Tag::Bluetooth:
				if(Bluez::dispatch())
					changed = changed | Update::Bluetooth;
				break;
			case Detail::Tag::Notify:
				if(Notifications::dispatch())
					changed = changed | Update::Notification;
				break;
			case Detail::Tag::ScreenBrightness:
				if(ScreenBrightness::dispatch())
					changed = changed | Update::Brightness;
				break;
			case Detail::Tag::Logind:
				if(Backlight::dispatch_bus())
					changed = changed | Update::Brightness;
				break;
		}
	}
	if(changed != Update::None && listener)
		listener(changed);
}

void set_listener(void (*l)(Update)) {
	listener = l;
}

optional<Volume> get_volume() {
	return Pipewire::get_volume();
}

optional<float> get_brightness() {
	return Backlight::get_brightness();
}

optional<Power> get_power() {
	return Supply::get_power();
}

optional<NightLight> get_night_light() {
	return Kwin::get_night_light();
}

optional<Desktop> get_desktop() {
	return Kwin::get_desktop();
}

void set_night_light(bool is_on) {
	Kwin::set_night_light(is_on);
}

optional<Wifi> get_wifi() {
	return Network::get_wifi();
}

optional<Bluetooth> get_bluetooth() {
	return Bluez::get_bluetooth();
}

void set_volume(float level) {
	Pipewire::set_volume(level);
}

void set_muted(bool is_muted) {
	Pipewire::set_muted(is_muted);
}

void set_brightness(float level) {
	Backlight::set_brightness(level);
}

void set_wifi_enabled(bool is_enabled) {
	Network::set_wifi_enabled(is_enabled);
}

void set_bluetooth_powered(bool is_powered) {
	Bluez::set_bluetooth_powered(is_powered);
}

optional<Notification> take_notification() {
	return Notifications::take();
}

void requeue_notification(const Notification& n) {
	Notifications::requeue(n);
}

optional<Notification> take_replacement(uint64_t ticket) {
	return Notifications::take_replacement(ticket);
}

}
