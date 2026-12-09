#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <sys/epoll.h>
#include <systemd/sd-bus.h>

#include "backend/sysinfo/dbus.hpp"
#include "backend/sysinfo/source.hpp"

using namespace std;

namespace {

constexpr const char* k_service{"org.kde.ScreenBrightness"};
constexpr const char* k_root_path{"/org/kde/ScreenBrightness"};
constexpr const char* k_root_iface{"org.kde.ScreenBrightness"};
constexpr const char* k_display_iface{"org.kde.ScreenBrightness.Display"};
constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};

sd_bus*      bus{};
sd_bus_slot* slot{};
int          watched_fd{-1};
string       display_path{};

int32_t value{};
int32_t max_value{};

int read_int(sd_bus_message* m, int32_t& out) {
	return sd_bus_message_read(m, "v", "i", &out);
}

int get_property(const string& path, const char* iface, const char* name, sd_bus_message** reply) {
	return sd_bus_call_method(bus, k_service, path.c_str(), k_props_iface, "Get", nullptr, reply, "ss", iface, name);
}

int read_display_names(vector<string>& names) {
	sd_bus_message* reply{};
	int             r{get_property(k_root_path, k_root_iface, "DisplaysDBusNames", &reply)};
	if(r >= 0)
		r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, "as");
	if(r >= 0)
		r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "s");
	const char* name{};
	while(r >= 0 && (r = sd_bus_message_read_basic(reply, SD_BUS_TYPE_STRING, &name)) > 0)
		names.emplace_back(name);
	sd_bus_message_unref(reply);
	return r;
}

// PowerDevil describes every output; the panel we show is the built-in one.
bool is_internal(const string& path) {
	sd_bus_message* reply{};
	bool            internal{};
	int             r{get_property(path, k_display_iface, "IsInternal", &reply)};
	if(r >= 0)
		r = SysInfo::Dbus::read_bool(reply, internal);
	sd_bus_message_unref(reply);
	return r >= 0 && internal;
}

int load_property(const char* name, int32_t& out) {
	sd_bus_message* reply{};
	int             r{get_property(display_path, k_display_iface, name, &reply)};
	if(r >= 0)
		r = read_int(reply, out);
	sd_bus_message_unref(reply);
	return r;
}

int on_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* iface{};
	if(sd_bus_message_read(m, "s", &iface) < 0 || string_view{iface} != k_display_iface ||
		sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0)
		return 0;
	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		if(sd_bus_message_read(m, "s", &key) < 0)
			return 0;
		if(string_view{key} == "Brightness")
			r = read_int(m, value);
		else if(string_view{key} == "MaxBrightness")
			r = read_int(m, max_value);
		else
			r = sd_bus_message_skip(m, "v");
		if(r < 0 || sd_bus_message_exit_container(m) < 0)
			return 0;
	}
	return 0;
}

}

namespace SysInfo::ScreenBrightness {

bool init() {
	if(sd_bus_open_user(&bus) < 0) {
		bus = nullptr;
		return false;
	}
	sd_bus_set_method_call_timeout(bus, Dbus::k_call_timeout_us);

	vector<string> names{};
	if(read_display_names(names) < 0) {
		shutdown();
		return false;
	}
	for(const string& name : names) {
		const string path{string{k_root_path} + "/" + name};
		if(is_internal(path)) {
			display_path = path;
			break;
		}
	}

	// Subscribe before the first read so no change slips in between.
	const int fd{sd_bus_get_fd(bus)};
	if(display_path.empty() ||
		sd_bus_match_signal(bus, &slot, k_service, display_path.c_str(), k_props_iface, "PropertiesChanged", on_changed, nullptr) < 0 ||
		load_property("Brightness", value) < 0 || load_property("MaxBrightness", max_value) < 0 || max_value <= 0 || fd < 0 ||
		!Detail::watch(fd, Detail::Tag::ScreenBrightness, EPOLLIN)) {
		shutdown();
		return false;
	}
	watched_fd = fd;
	return true;
}

void shutdown() {
	if(watched_fd != -1)
		Detail::unwatch(watched_fd);
	watched_fd = -1;
	slot       = sd_bus_slot_unref(slot);
	bus        = sd_bus_flush_close_unref(bus);
	display_path.clear();
	value     = 0;
	max_value = 0;
}

bool is_active() {
	return bus != nullptr;
}

bool dispatch() {
	if(!bus)
		return false;
	const auto before{get_brightness()};
	if(Dbus::drain(bus) < 0) {
		shutdown();
		return true;
	}
	return get_brightness() != before;
}

optional<float> get_brightness() {
	if(!bus || max_value <= 0)
		return nullopt;
	return static_cast<float>(value) / static_cast<float>(max_value);
}

void set_brightness(float level) {
	if(!bus || max_value <= 0)
		return;
	// Raw 0 turns some panels off, which a slider drag must not do.
	const auto raw{static_cast<int32_t>(clamp(lround(clamp(level, 0.f, 1.f) * static_cast<float>(max_value)), 1L, static_cast<long>(max_value)))};
	sd_bus_call_method_async(bus, nullptr, k_service, display_path.c_str(), k_display_iface, "SetBrightness", nullptr, nullptr, "iu", raw, 0u);
}

}
