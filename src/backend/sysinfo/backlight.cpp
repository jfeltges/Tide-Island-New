#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/epoll.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include "backend/sysinfo/dbus.hpp"
#include "backend/sysinfo/source.hpp"
#include "utils/log.hpp"

using namespace std;

namespace Fs = filesystem;

namespace {

int             value_fd{-1};
int             fallback_fd{-1};
long            max_value{};
string          device_name{};
optional<float> current{};

// The kernel only lets root write sysfs; logind does it on behalf of the active session.
sd_bus* bus{};
int     bus_fd{-1};

long read_long(int fd) {
	array<char, 32> buf{};
	const ssize_t   n{pread(fd, buf.data(), buf.size(), 0)};
	long            v{-1};
	if(n > 0)
		from_chars(buf.data(), buf.data() + n, v);
	return v;
}

long read_long(const Fs::path& path) {
	const int fd{open(path.c_str(), O_RDONLY | O_CLOEXEC)};
	if(fd == -1)
		return -1;
	const long v{read_long(fd)};
	close(fd);
	return v;
}

int type_rank(const Fs::path& dir) {
	array<char, 16> buf{};
	const int       fd{open((dir / "type").c_str(), O_RDONLY | O_CLOEXEC)};
	if(fd == -1)
		return 3;
	const ssize_t n{read(fd, buf.data(), buf.size())};
	close(fd);
	const string_view t{buf.data(), n > 0 ? static_cast<size_t>(n) : 0};
	if(t.starts_with("firmware"))
		return 0;
	if(t.starts_with("platform"))
		return 1;
	return 2;
}

bool refresh() {
	long v{read_long(value_fd)};
	// amdgpu reports actual_brightness on a scale of its own (up to twice max_brightness here); the requested
	// value is in max_brightness units, and logind has written it by the time the reply for a write arrives.
	if(v > max_value && fallback_fd != -1)
		v = read_long(fallback_fd);
	if(v < 0)
		return false;
	const float next{static_cast<float>(v) / static_cast<float>(max_value)};
	if(current == next)
		return false;
	current = next;
	return true;
}

void close_bus() {
	if(bus_fd != -1)
		SysInfo::Detail::unwatch(bus_fd);
	bus_fd = -1;
	bus    = sd_bus_flush_close_unref(bus);
}

// Without logind the brightness is still shown, just not writable.
void open_bus() {
	const char* unique_name{};
	if(sd_bus_open_system(&bus) < 0) {
		bus = nullptr;
		return;
	}
	sd_bus_set_method_call_timeout(bus, SysInfo::Dbus::k_call_timeout_us);
	// Blocks until the connection is up, so later async calls are written at once.
	const int fd{sd_bus_get_fd(bus)};
	if(sd_bus_get_unique_name(bus, &unique_name) < 0 || fd < 0 || !SysInfo::Detail::watch(fd, SysInfo::Detail::Tag::Logind, EPOLLIN)) {
		close_bus();
		return;
	}
	bus_fd = fd;
}

}

namespace SysInfo::Backlight {

void init() {
	if(ScreenBrightness::init())
		return;
	error_code ec{};
	Fs::path   best{};
	int        best_rank{4};
	for(const auto& e : Fs::directory_iterator("/sys/class/backlight", ec)) {
		if(const int r{type_rank(e.path())}; r < best_rank) {
			best_rank = r;
			best      = e.path();
		}
	}
	if(best.empty())
		return;

	device_name = best.filename().string();
	max_value   = read_long(best / "max_brightness");
	value_fd    = open((best / "actual_brightness").c_str(), O_RDONLY | O_CLOEXEC);
	fallback_fd = open((best / "brightness").c_str(), O_RDONLY | O_CLOEXEC);
	if(max_value <= 0 || value_fd == -1) {
		shutdown();
		return;
	}
	// The kernel sysfs_notify()s actual_brightness on every change; it shows up as EPOLLPRI.
	refresh();
	if(!Detail::watch(value_fd, Detail::Tag::Backlight, EPOLLPRI)) {
		shutdown();
		return;
	}
	Log::logger(Log::LogLevel::Debug, R"_(SysInfo: backlight path="{}")_", best.string());
	open_bus();
}

void shutdown() {
	ScreenBrightness::shutdown();
	close_bus();
	if(value_fd != -1) {
		Detail::unwatch(value_fd);
		close(value_fd);
	}
	value_fd = -1;
	if(fallback_fd != -1)
		close(fallback_fd);
	fallback_fd = -1;
	current.reset();
}

bool dispatch() {
	return value_fd != -1 && refresh();
}

optional<float> get_brightness() {
	if(ScreenBrightness::is_active())
		return ScreenBrightness::get_brightness();
	return current;
}

bool dispatch_bus() {
	if(!bus)
		return false;
	if(Dbus::drain(bus) < 0)
		close_bus();
	return value_fd != -1 && refresh();
}

void set_brightness(float level) {
	if(ScreenBrightness::is_active()) {
		ScreenBrightness::set_brightness(level);
		return;
	}
	if(!bus || max_value <= 0)
		return;
	// Raw 0 turns some panels off, which a slider drag must not do.
	const auto raw{static_cast<uint32_t>(clamp(lround(clamp(level, 0.f, 1.f) * static_cast<float>(max_value)), 1L, max_value))};
	sd_bus_call_method_async(bus,
		nullptr,
		"org.freedesktop.login1",
		"/org/freedesktop/login1/session/auto",
		"org.freedesktop.login1.Session",
		"SetBrightness",
		nullptr,
		nullptr,
		"ssu",
		"backlight",
		device_name.c_str(),
		raw);
}

}
