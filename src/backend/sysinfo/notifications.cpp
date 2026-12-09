#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <sys/epoll.h>
#include <systemd/sd-bus.h>

#include "backend/sysinfo/dbus.hpp"
#include "backend/sysinfo/source.hpp"

using namespace std;

namespace {

constexpr const char* k_iface{"org.freedesktop.Notifications"};
constexpr const char* k_call_rule{"type='method_call',interface='org.freedesktop.Notifications',member='Notify'"};
// The server's reply carries the id the notification got, which a later replaces_id refers to.
constexpr const char* k_return_rule{"type='method_return',sender='org.freedesktop.Notifications'"};
constexpr size_t      k_queue_cap{8};
constexpr size_t      k_pending_cap{16};
constexpr size_t      k_known_cap{32};

// The server-side id is what a replaces_id names, but it is only known once the server has replied.
struct Queued {
	SysInfo::Notification notification_{}; // its ticket_ is set when it is handed out
	uint64_t              ticket_{};
	uint32_t              id_{};
	uint32_t              replaces_{};
};

struct Known {
	uint64_t ticket_{};
	uint32_t id_{};
};

// A Notify call whose reply has not been seen yet; replies are matched on caller and serial.
struct Pending {
	string   caller_{};
	uint64_t serial_{};
	uint64_t ticket_{};
};

// This connection only listens: after BecomeMonitor the daemon rejects anything it sends.
sd_bus*                          bus{};
int                              watched_fd{-1};
bool                             has_new{};
deque<Queued>                    queue{};
deque<Pending>                   pending{};
deque<Known>                     known{}; // ids of notifications that may be on screen
uint64_t                         last_ticket{};

// Appends the UTF-8 encoding of a code point.
void append_utf8(string& out, uint32_t cp) {
	if(cp < 0x80) {
		out += static_cast<char>(cp);
	} else if(cp < 0x800) {
		out += static_cast<char>(0xC0 | cp >> 6);
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else if(cp < 0x10000) {
		out += static_cast<char>(0xE0 | cp >> 12);
		out += static_cast<char>(0x80 | (cp >> 6 & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	} else if(cp <= 0x10FFFF) {
		out += static_cast<char>(0xF0 | cp >> 18);
		out += static_cast<char>(0x80 | (cp >> 12 & 0x3F));
		out += static_cast<char>(0x80 | (cp >> 6 & 0x3F));
		out += static_cast<char>(0x80 | (cp & 0x3F));
	}
}

// Length of the markup tag at the start of `text` (b, i, u, a, img, br, with closers), or 0 when it is just a "<".
size_t tag_length(string_view text) {
	constexpr array<string_view, 6> k_tags{"b", "i", "u", "a", "img", "br"};
	size_t                          i{1};
	if(i < text.size() && text[i] == '/')
		++i;
	const size_t name_start{i};
	while(i < text.size() && isalpha(static_cast<unsigned char>(text[i])))
		++i;
	string name{text.substr(name_start, i - name_start)};
	ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
	if(ranges::find(k_tags, name) == k_tags.end() || i >= text.size() || (text[i] != '>' && text[i] != '/' && !isspace(static_cast<unsigned char>(text[i]))))
		return 0;
	const size_t close{text.find('>', i)};
	return close == string_view::npos ? 0 : close + 1;
}

// Length of the entity at the start of `text` and its decoded form, or 0 when it is just a "&".
size_t decode_entity(string_view text, string& out) {
	constexpr array<pair<string_view, string_view>, 6> k_named{{
		{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&nbsp;", " "}}};
	for(const auto& [entity, plain] : k_named) {
		if(text.starts_with(entity)) {
			out += plain;
			return entity.size();
		}
	}
	if(text.size() < 4 || text[1] != '#')
		return 0;
	const bool   is_hex{text[2] == 'x' || text[2] == 'X'};
	const size_t end{text.find(';')};
	if(end == string_view::npos || end - (is_hex ? 3 : 2) == 0 || end > 10)
		return 0;
	uint32_t cp{};
	const auto [ptr, ec]{from_chars(text.data() + (is_hex ? 3 : 2), text.data() + end, cp, is_hex ? 16 : 10)};
	if(ec != errc{} || ptr != text.data() + end)
		return 0;
	append_utf8(out, cp);
	return end + 1;
}

// Notification text is a small HTML subset; the island shows it as plain text on one line.
// Only the tags the spec lists are dropped, so "I <3 this" keeps its "<".
string plain(string_view text) {
	string out{};
	out.reserve(text.size());
	for(size_t i{}; i < text.size();) {
		const char c{text[i]};
		size_t     used{};
		if(c == '<')
			used = tag_length(text.substr(i));
		else if(c == '&')
			used = decode_entity(text.substr(i), out);
		if(used != 0) {
			i += used;
			continue;
		}
		out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
		++i;
	}
	return out;
}

// Reads the "urgency" hint out of an a{sv}; the array is already open. Clients send it as y, u or i.
int read_urgency(sd_bus_message* m, uint8_t& urgency) {
	int r{};
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		r = sd_bus_message_read(m, "s", &key);
		if(r < 0)
			return r;
		const char* type{};
		r = sd_bus_message_peek_type(m, nullptr, &type);
		if(r < 0)
			return r;
		const string_view kind{type};
		if(string_view{key} != "urgency" || (kind != "y" && kind != "u" && kind != "i")) {
			r = sd_bus_message_skip(m, "v");
		} else if(kind == "y") {
			r = sd_bus_message_read(m, "v", "y", &urgency);
		} else {
			uint32_t value{};
			r = sd_bus_message_read(m, "v", kind == "u" ? "u" : "i", &value);
			urgency = static_cast<uint8_t>(kind == "u" ? min<uint32_t>(value, 2) : clamp<int32_t>(static_cast<int32_t>(value), 0, 2));
		}
		if(r < 0)
			return r;
		r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	return r;
}

// Adds a notification, or replaces the queued one it replaces. Returns true if it is new to the queue.
bool enqueue(Queued&& q) {
	if(q.replaces_ != 0) {
		const auto it{ranges::find(queue, q.replaces_, &Queued::id_)};
		if(it != queue.end()) {
			*it = std::move(q);
			return false;
		}
	}
	if(queue.size() == k_queue_cap)
		queue.pop_front();
	queue.push_back(std::move(q));
	return true;
}

void remember(uint64_t ticket, uint32_t id) {
	if(known.size() == k_known_cap)
		known.pop_front();
	known.push_back(Known{ticket, id});
}

// Notify(susssasa{sv}i)
void on_call(sd_bus_message* m) {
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

	uint64_t serial{};
	const char* caller{sd_bus_message_get_sender(m)};
	const uint64_t ticket{++last_ticket};
	if(caller && sd_bus_message_get_cookie(m, &serial) >= 0) {
		if(pending.size() == k_pending_cap)
			pending.pop_front();
		pending.push_back(Pending{caller, serial, ticket});
	}
	// A replacing call is answered with the id it replaces.
	if(replaces != 0)
		remember(ticket, replaces);
	if(enqueue(Queued{std::move(n), ticket, replaces, replaces}))
		has_new = true;
}

// The reply to a Notify call is the notification's id.
void on_return(sd_bus_message* m) {
	const char* destination{sd_bus_message_get_destination(m)};
	uint64_t    serial{};
	uint32_t    id{};
	if(!destination || !sd_bus_message_has_signature(m, "u") || sd_bus_message_get_reply_cookie(m, &serial) < 0)
		return;
	const auto it{ranges::find_if(pending, [&](const Pending& p) { return p.serial_ == serial && p.caller_ == destination; })};
	if(it == pending.end() || sd_bus_message_read(m, "u", &id) < 0)
		return;
	if(const auto q{ranges::find(queue, it->ticket_, &Queued::ticket_)}; q != queue.end())
		q->id_ = id;
	remember(it->ticket_, id);
	pending.erase(it);
}

void on_message(sd_bus_message* m) {
	uint8_t type{};
	if(sd_bus_message_is_method_call(m, k_iface, "Notify"))
		on_call(m);
	else if(sd_bus_message_get_type(m, &type) >= 0 && type == SD_BUS_MESSAGE_METHOD_RETURN)
		on_return(m);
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
	if(sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus.Monitoring", "BecomeMonitor", nullptr, nullptr, "asu", 2, k_call_rule, k_return_rule, 0u) < 0 ||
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
	pending.clear();
	known.clear();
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
	Notification n{std::move(queue.front().notification_)};
	n.ticket_ = queue.front().ticket_;
	queue.pop_front();
	return n;
}

void requeue(const Notification& n) {
	if(!bus)
		return;
	const auto id{ranges::find(known, n.ticket_, &Known::ticket_)};
	if(queue.size() == k_queue_cap)
		queue.pop_back();
	queue.push_front(Queued{n, n.ticket_, id == known.end() ? 0u : id->id_, 0});
}

optional<Notification> take_replacement(uint64_t ticket) {
	const auto id{ranges::find(known, ticket, &Known::ticket_)};
	if(id == known.end())
		return nullopt;
	const auto it{ranges::find(queue, id->id_, &Queued::replaces_)};
	if(it == queue.end())
		return nullopt;
	Notification n{std::move(it->notification_)};
	n.ticket_ = it->ticket_;
	queue.erase(it);
	return n;
}

}
