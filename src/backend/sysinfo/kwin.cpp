#include <algorithm>
#include <cerrno>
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

constexpr const char* k_service{"org.kde.KWin"};
constexpr const char* k_desktops_path{"/VirtualDesktopManager"};
constexpr const char* k_desktops_iface{"org.kde.KWin.VirtualDesktopManager"};
constexpr const char* k_night_path{"/org/kde/KWin/NightLight"};
constexpr const char* k_night_iface{"org.kde.KWin.NightLight"};
constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};

// One row of the manager's `desktops` property, a(uss) on this KWin and a(iss) in its introspection.
struct Entry {
	uint32_t position_{};
	string   id_{};
	string   name_{};
};

sd_bus*      bus{};
sd_bus_slot* desktops_slot{};
sd_bus_slot* night_slot{};
int          watched_fd{-1};

vector<Entry>  desktops{};
string         current{};
optional<bool> is_running{};

// Night Light has no enable property KWin lets us write; Plasma's own applet suspends it with inhibit().
uint32_t cookie{};
bool     is_inhibit_pending{};
bool     is_uninhibit_pending{};
bool     is_suspend_wanted{};

int read_entry(sd_bus_message* m, Entry& e) {
	char        type{};
	const char* contents{};
	int         r{sd_bus_message_peek_type(m, &type, &contents)};
	if(r < 0)
		return r;
	if(r == 0 || type != SD_BUS_TYPE_STRUCT)
		return -EBADMSG;
	r = sd_bus_message_enter_container(m, SD_BUS_TYPE_STRUCT, contents);
	if(r < 0)
		return r;

	// The position is signed or unsigned depending on who describes it; both are four bytes.
	char position_type{};
	r = sd_bus_message_peek_type(m, &position_type, nullptr);
	if(r < 0)
		return r;
	if(position_type != SD_BUS_TYPE_INT32 && position_type != SD_BUS_TYPE_UINT32)
		return -EBADMSG;
	r = sd_bus_message_read_basic(m, position_type, &e.position_);
	if(r < 0)
		return r;

	const char* id{};
	const char* name{};
	r = sd_bus_message_read(m, "ss", &id, &name);
	if(r < 0)
		return r;
	e.id_   = id;
	e.name_ = name;
	return sd_bus_message_exit_container(m);
}

void sort_desktops() {
	ranges::stable_sort(desktops, {}, &Entry::position_);
}

void upsert(const Entry& e) {
	const auto it{ranges::find(desktops, e.id_, &Entry::id_)};
	if(it == desktops.end())
		desktops.push_back(e);
	else
		*it = e;
	sort_desktops();
}

int read_desktops(sd_bus_message* m) {
	char        type{};
	const char* contents{};
	int         r{sd_bus_message_peek_type(m, &type, &contents)};
	if(r < 0)
		return r;
	if(r == 0 || type != SD_BUS_TYPE_VARIANT)
		return -EBADMSG;
	r = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, contents);
	if(r < 0)
		return r;
	r = sd_bus_message_peek_type(m, &type, &contents);
	if(r < 0)
		return r;
	if(r == 0 || type != SD_BUS_TYPE_ARRAY)
		return -EBADMSG;
	r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, contents);
	if(r < 0)
		return r;

	vector<Entry> next{};
	Entry         e{};
	while((r = sd_bus_message_peek_type(m, nullptr, nullptr)) > 0) {
		r = read_entry(m, e);
		if(r < 0)
			return r;
		next.push_back(e);
	}
	if(r < 0)
		return r;
	desktops = std::move(next);
	sort_desktops();
	r = sd_bus_message_exit_container(m);
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

int get_property(const char* path, const char* iface, const char* name, sd_bus_message** reply) {
	return sd_bus_call_method(bus, k_service, path, k_props_iface, "Get", nullptr, reply, "ss", iface, name);
}

int load_desktops() {
	sd_bus_message* reply{};
	int             r{get_property(k_desktops_path, k_desktops_iface, "current", &reply)};
	if(r >= 0) {
		const char* id{};
		r = sd_bus_message_read(reply, "v", "s", &id);
		if(r >= 0)
			current = id;
	}
	sd_bus_message_unref(reply);
	if(r < 0)
		return r;

	reply = nullptr;
	r     = get_property(k_desktops_path, k_desktops_iface, "desktops", &reply);
	if(r >= 0)
		r = read_desktops(reply);
	sd_bus_message_unref(reply);
	return r;
}

int load_night() {
	sd_bus_message* reply{};
	bool            value{};
	int             r{get_property(k_night_path, k_night_iface, "running", &reply)};
	if(r >= 0)
		r = SysInfo::Dbus::read_bool(reply, value);
	sd_bus_message_unref(reply);
	if(r >= 0)
		is_running = value;
	return r;
}

int on_desktop_signal(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* id{};
	Entry       e{};
	if(sd_bus_message_is_signal(m, k_desktops_iface, "currentChanged")) {
		if(sd_bus_message_read(m, "s", &id) >= 0)
			current = id;
	} else if(sd_bus_message_is_signal(m, k_desktops_iface, "desktopCreated") ||
		sd_bus_message_is_signal(m, k_desktops_iface, "desktopDataChanged")) {
		if(sd_bus_message_read(m, "s", &id) >= 0 && read_entry(m, e) >= 0)
			upsert(e);
	} else if(sd_bus_message_is_signal(m, k_desktops_iface, "desktopRemoved")) {
		if(sd_bus_message_read(m, "s", &id) >= 0)
			erase_if(desktops, [id](const Entry& d) { return d.id_ == id; });
	}
	return 0;
}

int on_night_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* iface{};
	if(sd_bus_message_read(m, "s", &iface) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0)
		return 0;
	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		if(sd_bus_message_read(m, "s", &key) < 0)
			return 0;
		if(string_view{key} == "running") {
			bool value{};
			if(SysInfo::Dbus::read_bool(m, value) < 0)
				return 0;
			is_running = value;
		} else if(sd_bus_message_skip(m, "v") < 0) {
			return 0;
		}
		if(sd_bus_message_exit_container(m) < 0)
			return 0;
	}
	return 0;
}

int on_inhibited(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	is_inhibit_pending = false;
	if(sd_bus_message_is_method_error(m, nullptr) || sd_bus_message_read(m, "u", &cookie) < 0) {
		cookie = 0;
		return 0;
	}
	// Turned back on while the call was in flight.
	if(!is_suspend_wanted)
		SysInfo::Kwin::set_night_light(true);
	return 0;
}

// The cookie is only dropped once KWin has answered, so the change reaches dispatch() like any other.
int on_uninhibited(sd_bus_message* /*m*/, void* /*userdata*/, sd_bus_error* /*error*/) {
	is_uninhibit_pending = false;
	cookie               = 0;
	// Turned off again while the call was in flight.
	if(is_suspend_wanted)
		SysInfo::Kwin::set_night_light(false);
	return 0;
}

}

namespace SysInfo::Kwin {

bool init() {
	if(sd_bus_open_user(&bus) < 0) {
		bus = nullptr;
		return false;
	}
	sd_bus_set_method_call_timeout(bus, Dbus::k_call_timeout_us);

	// Subscribe before the first read so no change slips in between.
	const int fd{sd_bus_get_fd(bus)};
	if(sd_bus_match_signal(bus, &desktops_slot, k_service, k_desktops_path, k_desktops_iface, nullptr, on_desktop_signal, nullptr) <
			0 ||
		sd_bus_match_signal(bus, &night_slot, k_service, k_night_path, k_props_iface, "PropertiesChanged", on_night_changed, nullptr) <
			0 ||
		fd < 0) {
		shutdown();
		return false;
	}
	// Either half may be missing (no Night Light on this KWin); the getters report each separately.
	if(load_desktops() < 0) {
		desktops.clear();
		current.clear();
	}
	if(load_night() < 0)
		is_running.reset();
	if((desktops.empty() && !is_running) || !Detail::watch(fd, Detail::Tag::Kwin, EPOLLIN)) {
		shutdown();
		return false;
	}
	watched_fd = fd;
	return true;
}

void shutdown() {
	if(watched_fd != -1)
		Detail::unwatch(watched_fd);
	watched_fd           = -1;
	desktops_slot        = sd_bus_slot_unref(desktops_slot);
	night_slot           = sd_bus_slot_unref(night_slot);
	bus                  = sd_bus_flush_close_unref(bus);
	desktops.clear();
	current.clear();
	is_running.reset();
	cookie               = 0;
	is_inhibit_pending   = false;
	is_uninhibit_pending = false;
	is_suspend_wanted    = false;
}

Update dispatch() {
	if(!bus)
		return Update::None;
	const auto before_desktop{get_desktop()};
	const auto before_night{get_night_light()};
	if(Dbus::drain(bus) < 0) {
		shutdown();
		return Update::Desktop | Update::NightLight;
	}
	Update changed{};
	if(get_desktop() != before_desktop)
		changed = changed | Update::Desktop;
	if(get_night_light() != before_night)
		changed = changed | Update::NightLight;
	return changed;
}

optional<Desktop> get_desktop() {
	if(!bus)
		return nullopt;
	const auto it{ranges::find(desktops, current, &Entry::id_)};
	if(it == desktops.end())
		return nullopt;
	return Desktop{
		.id_    = it->id_,
		.index_ = static_cast<uint32_t>(it - desktops.begin()) + 1,
		.count_ = static_cast<uint32_t>(desktops.size()),
		.name_  = it->name_,
	};
}

optional<NightLight> get_night_light() {
	if(!bus || !is_running)
		return nullopt;
	return NightLight{.is_running_ = *is_running, .is_suspended_ = cookie != 0};
}

void set_night_light(bool is_on) {
	if(!bus)
		return;
	is_suspend_wanted = !is_on;
	if(is_on && cookie != 0 && !is_uninhibit_pending) {
		is_uninhibit_pending = sd_bus_call_method_async(bus, nullptr, k_service, k_night_path, k_night_iface, "uninhibit", on_uninhibited, nullptr, "u", cookie) >= 0;
	} else if(!is_on && cookie == 0 && !is_inhibit_pending && !is_uninhibit_pending) {
		is_inhibit_pending = sd_bus_call_method_async(bus, nullptr, k_service, k_night_path, k_night_iface, "inhibit", on_inhibited, nullptr, nullptr) >= 0;
	}
}

}
