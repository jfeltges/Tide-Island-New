#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <memory>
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

constexpr const char* k_service{"org.freedesktop.NetworkManager"};
constexpr const char* k_root_path{"/org/freedesktop/NetworkManager"};
constexpr const char* k_root_iface{"org.freedesktop.NetworkManager"};
constexpr const char* k_active_namespace{"/org/freedesktop/NetworkManager/ActiveConnection"};
constexpr const char* k_active_iface{"org.freedesktop.NetworkManager.Connection.Active"};
constexpr const char* k_device_iface{"org.freedesktop.NetworkManager.Device"};
constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};

constexpr string_view k_wifi_type{"802-11-wireless"};
constexpr uint32_t    k_device_type_wifi{2};
constexpr uint32_t    k_state_activated{2};

// One entry of NM's ActiveConnections. A Conn is created when its path first appears and filled
// by an async GetAll, so its fields stay empty until the reply lands.
struct Conn {
	string       path_{};
	string       id_{};
	string       type_{};
	uint32_t     state_{};
	sd_bus_slot* pending_{};
};

sd_bus*      bus{};
sd_bus_slot* root_slot{};
sd_bus_slot* active_slot{};
int          watched_fd{-1};

bool                    is_wifi_present{};
bool                    is_enabled{};
vector<unique_ptr<Conn>> conns{};

void drop(Conn& c) {
	c.pending_ = sd_bus_slot_unref(c.pending_);
}

// Reads the Id, Type and State of a Connection.Active from an a{sv}; the array is already open.
int read_conn_props(sd_bus_message* m, Conn& c) {
	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		r = sd_bus_message_read(m, "s", &key);
		if(r < 0)
			return r;

		const string_view k{key};
		const char*       text{};
		if(k == "Id") {
			r = sd_bus_message_read(m, "v", "s", &text);
			if(r >= 0)
				c.id_ = text;
		} else if(k == "Type") {
			r = sd_bus_message_read(m, "v", "s", &text);
			if(r >= 0)
				c.type_ = text;
		} else if(k == "State") {
			r = sd_bus_message_read(m, "v", "u", &c.state_);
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

Conn* find(string_view path) {
	const auto it{ranges::find_if(conns, [path](const unique_ptr<Conn>& c) { return c->path_ == path; })};
	return it == conns.end() ? nullptr : it->get();
}

int on_conn_loaded(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	auto* c{static_cast<Conn*>(userdata)};
	c->pending_ = sd_bus_slot_unref(c->pending_);
	if(sd_bus_message_is_method_error(m, nullptr) || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0)
		return 0;
	static_cast<void>(read_conn_props(m, *c));
	return 0;
}

void load_async(Conn& c) {
	sd_bus_call_method_async(bus, &c.pending_, k_service, c.path_.c_str(), k_props_iface, "GetAll", on_conn_loaded, &c, "s", k_active_iface);
}

// Reads the `ao` of ActiveConnections from the open variant's content: keeps known entries, starts loading new ones.
int apply_active_list(sd_bus_message* m) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "o")};
	if(r < 0)
		return r;
	vector<string> paths{};
	const char*    path{};
	while((r = sd_bus_message_read(m, "o", &path)) > 0)
		paths.emplace_back(path);
	if(r < 0)
		return r;
	r = sd_bus_message_exit_container(m);
	if(r < 0)
		return r;

	for(auto& c : conns)
		if(ranges::find(paths, c->path_) == paths.end())
			drop(*c);
	erase_if(conns, [&paths](const unique_ptr<Conn>& c) { return ranges::find(paths, c->path_) == paths.end(); });
	for(const string& p : paths) {
		if(find(p))
			continue;
		conns.push_back(make_unique<Conn>(Conn{.path_ = p}));
		load_async(*conns.back());
	}
	return 0;
}

int on_root_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* iface{};
	if(sd_bus_message_read(m, "s", &iface) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0 ||
		string_view{iface} != k_root_iface)
		return 0;
	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		if(sd_bus_message_read(m, "s", &key) < 0)
			return 0;
		const string_view k{key};
		if(k == "WirelessEnabled") {
			if(SysInfo::Dbus::read_bool(m, is_enabled) < 0)
				return 0;
		} else if(k == "ActiveConnections") {
			if(sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, "ao") < 0 || apply_active_list(m) < 0 ||
				sd_bus_message_exit_container(m) < 0)
				return 0;
		} else if(sd_bus_message_skip(m, "v") < 0) {
			return 0;
		}
		if(sd_bus_message_exit_container(m) < 0)
			return 0;
	}
	return 0;
}

int on_active_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{sd_bus_message_get_path(m)};
	Conn*       c{path ? find(path) : nullptr};
	if(!c)
		return 0;
	const char* iface{};
	if(sd_bus_message_read(m, "s", &iface) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0)
		return 0;
	static_cast<void>(read_conn_props(m, *c));
	return 0;
}

// Blocking; init only.
int load_root() {
	sd_bus_message* reply{};
	int r{sd_bus_call_method(bus, k_service, k_root_path, k_props_iface, "Get", nullptr, &reply, "ss", k_root_iface, "WirelessEnabled")};
	if(r >= 0)
		r = SysInfo::Dbus::read_bool(reply, is_enabled);
	sd_bus_message_unref(reply);
	if(r < 0)
		return r;

	reply = nullptr;
	r     = sd_bus_call_method(bus, k_service, k_root_path, k_props_iface, "Get", nullptr, &reply, "ss", k_root_iface, "ActiveConnections");
	if(r >= 0)
		r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, "ao");
	if(r >= 0)
		r = apply_active_list(reply);
	sd_bus_message_unref(reply);
	return r;
}

// Blocking; init only. Whether the machine has any wireless device at all.
int load_wifi_present() {
	sd_bus_message* reply{};
	int r{sd_bus_call_method(bus, k_service, k_root_path, k_props_iface, "Get", nullptr, &reply, "ss", k_root_iface, "Devices")};
	vector<string> devices{};
	if(r >= 0)
		r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, "ao");
	if(r >= 0)
		r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "o");
	const char* path{};
	while(r >= 0 && (r = sd_bus_message_read(reply, "o", &path)) > 0)
		devices.emplace_back(path);
	sd_bus_message_unref(reply);
	if(r < 0)
		return r;

	for(const string& d : devices) {
		reply = nullptr;
		uint32_t type{};
		r = sd_bus_call_method(bus, k_service, d.c_str(), k_props_iface, "Get", nullptr, &reply, "ss", k_device_iface, "DeviceType");
		if(r >= 0)
			r = sd_bus_message_read(reply, "v", "u", &type);
		sd_bus_message_unref(reply);
		if(r >= 0 && type == k_device_type_wifi)
			is_wifi_present = true;
	}
	return 0;
}

}

namespace SysInfo::Network {

bool init() {
	if(sd_bus_open_system(&bus) < 0) {
		bus = nullptr;
		return false;
	}
	sd_bus_set_method_call_timeout(bus, Dbus::k_call_timeout_us);

	// Subscribe before the first read so no change slips in between.
	const int fd{sd_bus_get_fd(bus)};
	string    active_match{"type='signal',sender='"};
	active_match += k_service;
	active_match += "',path_namespace='";
	active_match += k_active_namespace;
	active_match += "',interface='";
	active_match += k_props_iface;
	active_match += "',member='PropertiesChanged'";
	if(sd_bus_match_signal(bus, &root_slot, k_service, k_root_path, k_props_iface, "PropertiesChanged", on_root_changed, nullptr) < 0 ||
		sd_bus_add_match(bus, &active_slot, active_match.c_str(), on_active_changed, nullptr) < 0 || fd < 0 ||
		load_root() < 0 || load_wifi_present() < 0 || !is_wifi_present || !Detail::watch(fd, Detail::Tag::Network, EPOLLIN)) {
		shutdown();
		return false;
	}
	watched_fd = fd;
	// Replies to the loads above may already be queued, which the fd no longer signals.
	Dbus::drain(bus);
	return true;
}

void shutdown() {
	if(watched_fd != -1)
		Detail::unwatch(watched_fd);
	watched_fd = -1;
	for(auto& c : conns)
		drop(*c);
	conns.clear();
	root_slot       = sd_bus_slot_unref(root_slot);
	active_slot     = sd_bus_slot_unref(active_slot);
	bus             = sd_bus_flush_close_unref(bus);
	is_wifi_present = false;
	is_enabled      = false;
}

bool dispatch() {
	if(!bus)
		return false;
	const auto before{get_wifi()};
	if(Dbus::drain(bus) < 0) {
		shutdown();
		return true;
	}
	return get_wifi() != before;
}

optional<Wifi> get_wifi() {
	if(!bus)
		return nullopt;
	Wifi w{.is_enabled_ = is_enabled};
	for(const auto& c : conns)
		if(c->type_ == k_wifi_type && c->state_ == k_state_activated) {
			w.connection_ = c->id_;
			break;
		}
	return w;
}

void set_wifi_enabled(bool is_on) {
	if(!bus)
		return;
	sd_bus_call_method_async(bus, nullptr, k_service, k_root_path, k_props_iface, "Set", nullptr, nullptr, "ssv", k_root_iface, "WirelessEnabled", "b", static_cast<int>(is_on));
}

}
