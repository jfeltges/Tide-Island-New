#include <cerrno>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <sys/epoll.h>
#include <systemd/sd-bus.h>

#include "backend/sysinfo/dbus.hpp"
#include "backend/sysinfo/source.hpp"

using namespace std;

namespace {

constexpr const char* k_service{"org.bluez"};
constexpr const char* k_adapter_iface{"org.bluez.Adapter1"};
constexpr const char* k_device_iface{"org.bluez.Device1"};
constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};
constexpr const char* k_objects_iface{"org.freedesktop.DBus.ObjectManager"};
constexpr const char* k_props_match{
	"type='signal',sender='org.bluez',path_namespace='/org/bluez',interface='org.freedesktop.DBus.Properties',"
	"member='PropertiesChanged'"};

struct Device {
	bool   is_connected_{};
	string alias_{};
};

sd_bus*      bus{};
sd_bus_slot* props_slot{};
sd_bus_slot* objects_slot{};
int          watched_fd{-1};

// Ordered by object path, so "first adapter" is hci0 and "first device" is stable.
map<string, bool>   adapters{}; // path -> Powered
map<string, Device> devices{};

// Applies an a{sv} of properties for `iface` on `path`; the array is already open.
int read_props(sd_bus_message* m, string_view iface, const string& path) {
	const bool is_adapter{iface == k_adapter_iface};
	const bool is_device{iface == k_device_iface};
	if(is_adapter)
		adapters.try_emplace(path, false);
	if(is_device)
		devices.try_emplace(path);

	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		r = sd_bus_message_read(m, "s", &key);
		if(r < 0)
			return r;

		const string_view k{key};
		if(is_adapter && k == "Powered") {
			r = SysInfo::Dbus::read_bool(m, adapters[path]);
		} else if(is_device && k == "Connected") {
			r = SysInfo::Dbus::read_bool(m, devices[path].is_connected_);
		} else if(is_device && k == "Alias") {
			const char* alias{};
			r = sd_bus_message_read(m, "v", "s", &alias);
			if(r >= 0)
				devices[path].alias_ = alias;
		} else {
			r = sd_bus_message_skip(m, "v");
		}
		if(r < 0)
			return r;

		r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	return r;
}

// Reads one {sa{sv}} entry list: interface name -> properties.
int read_interfaces(sd_bus_message* m, const string& path) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}")) > 0) {
		const char* iface{};
		r = sd_bus_message_read(m, "s", &iface);
		if(r >= 0)
			r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
		if(r >= 0)
			r = read_props(m, iface, path);
		if(r >= 0)
			r = sd_bus_message_exit_container(m);
		if(r >= 0)
			r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

int on_props_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{sd_bus_message_get_path(m)};
	const char* iface{};
	if(!path || sd_bus_message_read(m, "s", &iface) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0)
		return 0;
	// Other bluez interfaces (battery, media, ...) share the namespace; only Adapter1 and Device1 matter.
	static_cast<void>(read_props(m, iface, path));
	return 0;
}

int on_objects_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{};
	if(sd_bus_message_is_signal(m, k_objects_iface, "InterfacesAdded")) {
		if(sd_bus_message_read(m, "o", &path) >= 0)
			static_cast<void>(read_interfaces(m, path));
	} else if(sd_bus_message_is_signal(m, k_objects_iface, "InterfacesRemoved")) {
		if(sd_bus_message_read(m, "o", &path) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s") < 0)
			return 0;
		const char* iface{};
		while(sd_bus_message_read(m, "s", &iface) > 0) {
			if(string_view{iface} == k_adapter_iface)
				adapters.erase(path);
			else if(string_view{iface} == k_device_iface)
				devices.erase(path);
		}
	}
	return 0;
}

int load() {
	sd_bus_message* reply{};
	int             r{sd_bus_call_method(bus, k_service, "/", k_objects_iface, "GetManagedObjects", nullptr, &reply, nullptr)};
	if(r >= 0)
		r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "{oa{sa{sv}}}");
	while(r >= 0 && (r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_DICT_ENTRY, "oa{sa{sv}}")) > 0) {
		const char* path{};
		r = sd_bus_message_read(reply, "o", &path);
		if(r >= 0)
			r = read_interfaces(reply, path);
		if(r >= 0)
			r = sd_bus_message_exit_container(reply);
	}
	sd_bus_message_unref(reply);
	return r;
}

}

namespace SysInfo::Bluez {

bool init() {
	if(sd_bus_open_system(&bus) < 0) {
		bus = nullptr;
		return false;
	}
	sd_bus_set_method_call_timeout(bus, Dbus::k_call_timeout_us);

	// Subscribe before the first read so no change slips in between.
	const int fd{sd_bus_get_fd(bus)};
	if(sd_bus_add_match(bus, &props_slot, k_props_match, on_props_changed, nullptr) < 0 ||
		sd_bus_match_signal(bus, &objects_slot, k_service, "/", k_objects_iface, nullptr, on_objects_changed, nullptr) < 0 ||
		fd < 0 || load() < 0 || adapters.empty() || !Detail::watch(fd, Detail::Tag::Bluetooth, EPOLLIN)) {
		shutdown();
		return false;
	}
	watched_fd = fd;
	return true;
}

void shutdown() {
	if(watched_fd != -1)
		Detail::unwatch(watched_fd);
	watched_fd   = -1;
	props_slot   = sd_bus_slot_unref(props_slot);
	objects_slot = sd_bus_slot_unref(objects_slot);
	bus          = sd_bus_flush_close_unref(bus);
	adapters.clear();
	devices.clear();
}

bool dispatch() {
	if(!bus)
		return false;
	const auto before{get_bluetooth()};
	if(Dbus::drain(bus) < 0) {
		shutdown();
		return true;
	}
	return get_bluetooth() != before;
}

optional<SysInfo::Bluetooth> get_bluetooth() {
	if(!bus || adapters.empty())
		return nullopt;
	SysInfo::Bluetooth b{.is_powered_ = adapters.begin()->second};
	for(const auto& [path, d] : devices) {
		if(!d.is_connected_)
			continue;
		if(b.connected_++ == 0)
			b.first_device_ = d.alias_;
	}
	return b;
}

void set_bluetooth_powered(bool is_on) {
	if(!bus || adapters.empty())
		return;
	sd_bus_call_method_async(bus, nullptr, k_service, adapters.begin()->first.c_str(), k_props_iface, "Set", nullptr, nullptr, "ssv", k_adapter_iface, "Powered", "b", static_cast<int>(is_on));
}

}
