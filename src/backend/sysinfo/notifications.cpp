#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

#include <sys/epoll.h>
#include <systemd/sd-bus.h>

#include "backend/sysinfo/dbus.hpp"
#include "backend/sysinfo/source.hpp"

using namespace std;

namespace {

constexpr const char* k_iface{"org.freedesktop.Notifications"};
constexpr const char* k_rule{"type='method_call',interface='org.freedesktop.Notifications',member='Notify'"};
constexpr size_t      k_queue_cap{8};

// This connection only listens: after BecomeMonitor the daemon rejects anything it sends.
sd_bus*                          bus{};
int                              watched_fd{-1};
bool                             has_new{};
deque<SysInfo::Notification>     queue{};

// Notification text is a small HTML subset; the island shows it as plain text on one line.
string plain(string_view text) {
	string out{};
	out.reserve(text.size());
	bool is_in_tag{};
	for(size_t i{}; i < text.size(); ++i) {
		const char c{text[i]};
		if(is_in_tag) {
			is_in_tag = c != '>';
		} else if(c == '<') {
			is_in_tag = true;
		} else if(c == '&') {
			constexpr string_view k_entities[][2]{{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&#39;", "'"}};
			const auto            it{ranges::find_if(k_entities, [&](const auto& e) { return text.substr(i).starts_with(e[0]); })};
			if(it == end(k_entities)) {
				out += c;
			} else {
				out += (*it)[1];
				i += (*it)[0].size() - 1;
			}
		} else if(c == '\n' || c == '\r' || c == '\t') {
			out += ' ';
		} else {
			out += c;
		}
	}
	return out;
}

// Reads the "urgency" hint out of an a{sv}; the array is already open.
int read_urgency(sd_bus_message* m, uint8_t& urgency) {
	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		r = sd_bus_message_read(m, "s", &key);
		if(r < 0)
			return r;
		if(string_view{key} == "urgency")
			r = sd_bus_message_read(m, "v", "y", &urgency);
		else
			r = sd_bus_message_skip(m, "v");
		if(r < 0)
			return r;
		r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	return r;
}

// Notify(susssasa{sv}i)
void on_message(sd_bus_message* m) {
	if(!sd_bus_message_is_method_call(m, k_iface, "Notify"))
		return;
	const char*          app{};
	const char*          icon{};
	const char*          summary{};
	const char*          body{};
	uint32_t             replaces{};
	SysInfo::Notification n{};
	if(sd_bus_message_read(m, "susss", &app, &replaces, &icon, &summary, &body) < 0 ||
		sd_bus_message_skip(m, "as") < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}") < 0 ||
		read_urgency(m, n.urgency_) < 0)
		return;
	n.app_     = plain(app);
	n.summary_ = plain(summary);
	n.body_    = plain(body);
	if(n.summary_.empty() && n.body_.empty())
		return;
	if(queue.size() == k_queue_cap)
		queue.pop_front();
	queue.push_back(std::move(n));
	has_new = true;
}

// Takes each message out of sd-bus instead of dispatching it: dispatching a method call that is not ours
// would answer it with an error, and the daemon drops a monitor that sends anything.
int drain_messages() {
	int r{};
	while(true) {
		sd_bus_message* m{};
		r = sd_bus_process(bus, &m);
		if(m) {
			on_message(m);
			sd_bus_message_unref(m);
		}
		if(r <= 0)
			return r;
	}
}

}

namespace SysInfo::Notifications {

bool init() {
	// busctl's recipe: a bus client that is flagged as monitor before it starts, so sd-bus never answers calls it observes.
	const char* address{getenv("DBUS_SESSION_BUS_ADDRESS")};
	string      fallback{};
	if(!address) {
		const char* runtime{getenv("XDG_RUNTIME_DIR")};
		if(!runtime)
			return false;
		fallback = string{"unix:path="} + runtime + "/bus";
		address  = fallback.c_str();
	}
	if(sd_bus_new(&bus) < 0) {
		bus = nullptr;
		return false;
	}
	sd_bus_set_description(bus, "tide-island-notifications");
	if(sd_bus_set_address(bus, address) < 0 || sd_bus_set_bus_client(bus, 1) < 0 || sd_bus_set_monitor(bus, 1) < 0 ||
		sd_bus_start(bus) < 0) {
		bus = sd_bus_flush_close_unref(bus);
		return false;
	}
	sd_bus_set_method_call_timeout(bus, Dbus::k_call_timeout_us);

	const int fd{sd_bus_get_fd(bus)};
	if(sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus.Monitoring", "BecomeMonitor", nullptr, nullptr, "asu", 1, k_rule, 0u) < 0 ||
		fd < 0 || !Detail::watch(fd, Detail::Tag::Notify, EPOLLIN)) {
		shutdown();
		return false;
	}
	watched_fd = fd;
	drain_messages();
	return true;
}

void shutdown() {
	if(watched_fd != -1)
		Detail::unwatch(watched_fd);
	watched_fd = -1;
	bus        = sd_bus_flush_close_unref(bus);
	queue.clear();
	has_new = false;
}

bool dispatch() {
	if(!bus)
		return false;
	has_new = false;
	if(drain_messages() < 0) {
		shutdown();
		return false;
	}
	return has_new;
}

optional<Notification> take() {
	if(queue.empty())
		return nullopt;
	Notification n{std::move(queue.front())};
	queue.pop_front();
	return n;
}

}
