#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/json.h>
#include <sys/epoll.h>

#include "backend/sysinfo/source.hpp"
#include "backend/timer.hpp"
#include "utils/log.hpp"

using namespace std;

using namespace std::chrono_literals;

namespace {

constexpr float k_max_level{1.5f}; // 150%, the usual desktop ceiling

struct Sink {
	uint32_t id_{};
	string   name_{};
	uint32_t device_id_{SPA_ID_INVALID}; // the device whose Route owns this sink's volume and mute, if any
};

pw_loop*     loop{};
pw_context*  context{};
pw_core*     core{};
pw_registry* registry{};
pw_metadata* metadata{};
pw_node*     node{};
pw_device*   device{};

spa_hook core_hook{};
spa_hook registry_hook{};
spa_hook metadata_hook{};
spa_hook node_hook{};
spa_hook device_hook{};

uint32_t metadata_id{SPA_ID_INVALID};
uint32_t node_id{SPA_ID_INVALID};
uint32_t node_device_id{SPA_ID_INVALID};
int32_t  route_device{-1}; // card.profile.device of the bound node: which Route entry is its own
int32_t  route_index{-1}; // active output Route of the device, -1 until it is reported

uint32_t                  channel_count{}; // of the bound node, as last reported
vector<Sink>              sinks{};
string                    default_sink{};
optional<SysInfo::Volume> current{};
bool                      has_pending_change{};
bool                      is_lost{};

void set_volume(optional<SysInfo::Volume> v) {
	if(current == v)
		return;
	current            = v;
	has_pending_change = true;
}

void on_node_param(void*, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
	if(id != SPA_PARAM_Props || !param || !spa_pod_is_object_type(param, SPA_TYPE_OBJECT_Props))
		return;

	array<float, 64> vols{};
	uint32_t         n{};
	bool             is_muted{current && current->is_muted_};

	const auto*         obj{reinterpret_cast<const spa_pod_object*>(param)};
	const spa_pod_prop* prop{};
	SPA_POD_OBJECT_FOREACH(obj, prop) {
		if(prop->key == SPA_PROP_channelVolumes)
			n = spa_pod_copy_array(&prop->value, SPA_TYPE_Float, vols.data(), vols.size());
		else if(prop->key == SPA_PROP_mute)
			spa_pod_get_bool(&prop->value, &is_muted);
	}
	// Nodes may emit several Props objects; only the one carrying volumes matters.
	if(n == 0)
		return;
	channel_count = n;
	const float peak{*max_element(vols.begin(), vols.begin() + n)};
	set_volume(SysInfo::Volume{.level_ = cbrt(peak), .is_muted_ = is_muted});
}

void on_node_info(void*, const pw_node_info* info);

const pw_node_events k_node_events{[] {
	pw_node_events e{};
	e.version = PW_VERSION_NODE_EVENTS;
	e.info    = on_node_info;
	e.param   = on_node_param;
	return e;
}()};

// ALSA sinks keep their real volume and mute on the device Route, which is also what WirePlumber writes.
// The node's Props mirror it, and that mirror is what on_node_param reads back.
void on_device_param(void*, int, uint32_t id, uint32_t, uint32_t, const spa_pod* param) {
	if(id != SPA_PARAM_Route || !param || !spa_pod_is_object_type(param, SPA_TYPE_OBJECT_ParamRoute))
		return;
	int32_t  index{-1};
	int32_t  route_dev{-1};
	uint32_t direction{};
	if(spa_pod_parse_object(param,
		   SPA_TYPE_OBJECT_ParamRoute,
		   nullptr,
		   SPA_PARAM_ROUTE_index,
		   SPA_POD_Int(&index),
		   SPA_PARAM_ROUTE_direction,
		   SPA_POD_Id(&direction),
		   SPA_PARAM_ROUTE_device,
		   SPA_POD_Int(&route_dev)) >= 0 &&
		direction == SPA_DIRECTION_OUTPUT && route_dev == route_device)
		route_index = index;
}

const pw_device_events k_device_events{[] {
	pw_device_events e{};
	e.version = PW_VERSION_DEVICE_EVENTS;
	e.param   = on_device_param;
	return e;
}()};

void unbind_device() {
	if(!device)
		return;
	spa_hook_remove(&device_hook);
	pw_proxy_destroy(reinterpret_cast<pw_proxy*>(device));
	device      = nullptr;
	route_index = -1;
}

void bind_device() {
	if(node_device_id == SPA_ID_INVALID || route_device < 0)
		return;
	device = static_cast<pw_device*>(
		pw_registry_bind(registry, node_device_id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0));
	if(!device)
		return;
	pw_device_add_listener(device, &device_hook, &k_device_events, nullptr);
	array<uint32_t, 1> ids{SPA_PARAM_Route};
	pw_device_subscribe_params(device, ids.data(), ids.size());
}

// The registry only announces a few node properties; the Route entry number comes with the full set.
void on_node_info(void*, const pw_node_info* info) {
	if(!(info->change_mask & PW_NODE_CHANGE_MASK_PROPS) || !info->props)
		return;
	const char*   text{spa_dict_lookup(info->props, "card.profile.device")};
	const int32_t next{text ? static_cast<int32_t>(strtol(text, nullptr, 10)) : -1};
	if(next == route_device)
		return;
	unbind_device();
	route_device = next;
	bind_device();
}

void unbind_node() {
	unbind_device();
	route_device   = -1;
	node_device_id = SPA_ID_INVALID;
	if(!node)
		return;
	spa_hook_remove(&node_hook);
	pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node));
	node          = nullptr;
	node_id       = SPA_ID_INVALID;
	channel_count = 0;
}

void rebind_node() {
	const auto it{ranges::find(sinks, default_sink, &Sink::name_)};
	const auto id{it == sinks.end() ? SPA_ID_INVALID : it->id_};
	if(id == node_id)
		return;
	unbind_node();
	if(id == SPA_ID_INVALID) {
		set_volume(nullopt);
		return;
	}
	node = static_cast<pw_node*>(pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
	if(!node)
		return;
	node_id        = id;
	node_device_id = it->device_id_;
	pw_node_add_listener(node, &node_hook, &k_node_events, nullptr);
	array<uint32_t, 1> ids{SPA_PARAM_Props};
	pw_node_subscribe_params(node, ids.data(), ids.size());
}

int on_metadata_property(void*, uint32_t subject, const char* key, const char*, const char* value) {
	if(subject != PW_ID_CORE || (key && strcmp(key, "default.audio.sink") != 0))
		return 0;
	// value is JSON: { "name": "alsa_output..." }
	array<char, 256> name{};
	if(!value || spa_json_str_object_find(value, strlen(value), "name", name.data(), name.size()) <= 0)
		name[0] = '\0';
	default_sink = name.data();
	rebind_node();
	return 0;
}

const pw_metadata_events k_metadata_events{
	.version  = PW_VERSION_METADATA_EVENTS,
	.property = on_metadata_property,
};

void on_global(void*, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
	if(!props)
		return;
	if(strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
		const char* cls{spa_dict_lookup(props, PW_KEY_MEDIA_CLASS)};
		const char* name{spa_dict_lookup(props, PW_KEY_NODE_NAME)};
		if(!cls || !name || strcmp(cls, "Audio/Sink") != 0)
			return;
		const char* device_id{spa_dict_lookup(props, PW_KEY_DEVICE_ID)};
		sinks.push_back({.id_ = id,
			.name_            = name,
			.device_id_       = device_id ? static_cast<uint32_t>(strtoul(device_id, nullptr, 10)) : SPA_ID_INVALID});
		if(default_sink == name)
			rebind_node();
	} else if(strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && !metadata) {
		const char* name{spa_dict_lookup(props, PW_KEY_METADATA_NAME)};
		if(!name || strcmp(name, "default") != 0)
			return;
		metadata = static_cast<pw_metadata*>(
			pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0));
		if(!metadata)
			return;
		metadata_id = id;
		pw_metadata_add_listener(metadata, &metadata_hook, &k_metadata_events, nullptr);
	}
}

void on_global_remove(void*, uint32_t id) {
	erase_if(sinks, [id](const Sink& s) { return s.id_ == id; });
	if(id == node_id)
		rebind_node();
	if(id == metadata_id) {
		spa_hook_remove(&metadata_hook);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
		metadata    = nullptr;
		metadata_id = SPA_ID_INVALID;
	}
}

const pw_registry_events k_registry_events{
	.version       = PW_VERSION_REGISTRY_EVENTS,
	.global        = on_global,
	.global_remove = on_global_remove,
};

void on_core_error(void*, uint32_t id, int, int res, const char* message) {
	Log::logger(Log::LogLevel::Warning, "SysInfo: PipeWire error id={} res={} message=\"{}\"", id, res, message);
	if(id == PW_ID_CORE && res == -EPIPE)
		is_lost = true;
}

const pw_core_events k_core_events{[] {
	pw_core_events e{};
	e.version = PW_VERSION_CORE_EVENTS;
	e.error   = on_core_error;
	return e;
}()};

void disconnect() {
	unbind_node();
	if(metadata) {
		spa_hook_remove(&metadata_hook);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
		metadata = nullptr;
	}
	if(registry) {
		spa_hook_remove(&registry_hook);
		pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
		registry = nullptr;
	}
	if(core) {
		spa_hook_remove(&core_hook);
		pw_core_disconnect(core);
		core = nullptr;
	}
	metadata_id = SPA_ID_INVALID;
	sinks.clear();
	default_sink.clear();
	set_volume(nullopt);
}

bool connect() {
	core = pw_context_connect(context, nullptr, 0);
	if(!core)
		return false;
	pw_core_add_listener(core, &core_hook, &k_core_events, nullptr);
	registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(registry, &registry_hook, &k_registry_events, nullptr);
	return true;
}

void schedule_reconnect();

void try_reconnect() {
	if(!context || core)
		return;
	if(connect())
		Log::logger(Log::LogLevel::Debug, "SysInfo: PipeWire reconnected");
	else
		schedule_reconnect();
}

void schedule_reconnect() {
	Timer::push(2s, try_reconnect, 0.f);
}

}

namespace SysInfo::Pipewire {

void init() {
	pw_init(nullptr, nullptr);
	loop = pw_loop_new(nullptr);
	if(!loop)
		return;
	// Only the protocol and metadata marshalling are needed; the rest of client.conf
	// (rt, client-node, adapter, ...) would just cost memory.
	context = pw_context_new(loop,
		pw_properties_new("module.rt",
			"false",
			"module.client-node",
			"false",
			"module.client-device",
			"false",
			"module.adapter",
			"false",
			"module.session-manager",
			"false",
			nullptr),
		0);
	if(!context) {
		shutdown();
		return;
	}
	pw_loop_enter(loop);
	if(!Detail::watch(pw_loop_get_fd(loop), Detail::Tag::Pipewire, EPOLLIN)) {
		shutdown();
		return;
	}
	if(!connect()) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: PipeWire unavailable, retrying");
		schedule_reconnect();
	}
}

void shutdown() {
	disconnect();
	if(context)
		pw_context_destroy(context);
	if(loop) {
		Detail::unwatch(pw_loop_get_fd(loop));
		pw_loop_leave(loop);
		pw_loop_destroy(loop);
	}
	context = nullptr;
	loop    = nullptr;
	current.reset();
	pw_deinit();
}

bool dispatch() {
	if(!loop)
		return false;
	has_pending_change = false;
	pw_loop_iterate(loop, 0);
	// Proxies cannot be torn down from inside their own callbacks.
	if(is_lost) {
		is_lost = false;
		disconnect();
		schedule_reconnect();
	}
	return has_pending_change;
}

pw_loop* get_loop() {
	return loop;
}

optional<Volume> get_volume() {
	return current;
}

// Sends Props to the device Route when the sink has one. Otherwise they go to the node, where they set the
// soft volume of its audioconvert stage: audible, but stacked on top of the hardware volume and invisible to it.
void write_props(const spa_pod* props) {
	if(device && route_index >= 0) {
		array<uint8_t, 768> buffer{};
		spa_pod_builder     builder{};
		spa_pod_builder_init(&builder, buffer.data(), buffer.size());
		const auto* route{static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder,
			SPA_TYPE_OBJECT_ParamRoute,
			SPA_PARAM_Route,
			SPA_PARAM_ROUTE_index,
			SPA_POD_Int(route_index),
			SPA_PARAM_ROUTE_device,
			SPA_POD_Int(route_device),
			SPA_PARAM_ROUTE_props,
			SPA_POD_Pod(props),
			SPA_PARAM_ROUTE_save,
			SPA_POD_Bool(true)))};
		pw_device_set_param(device, SPA_PARAM_Route, 0, route);
	} else if(node) {
		pw_node_set_param(node, SPA_PARAM_Props, 0, props);
	}
}

void set_volume(float level) {
	if(channel_count == 0)
		return;
	// The reader takes the cube root of the loudest channel, so every channel gets level^3 back.
	const float         linear{pow(clamp(level, 0.f, k_max_level), 3.f)};
	array<float, 64>    vols{};
	array<uint8_t, 512> buffer{};
	spa_pod_builder     builder{};
	spa_pod_builder_init(&builder, buffer.data(), buffer.size());
	fill_n(vols.begin(), channel_count, linear);
	const auto* props{static_cast<const spa_pod*>(spa_pod_builder_add_object(&builder,
		SPA_TYPE_OBJECT_Props,
		SPA_PARAM_Props,
		SPA_PROP_channelVolumes,
		SPA_POD_Array(sizeof(float), SPA_TYPE_Float, channel_count, vols.data())))};
	write_props(props);
}

void set_muted(bool is_muted) {
	array<uint8_t, 64> buffer{};
	spa_pod_builder    builder{};
	spa_pod_builder_init(&builder, buffer.data(), buffer.size());
	const auto* props{static_cast<const spa_pod*>(
		spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_mute, SPA_POD_Bool(is_muted)))};
	write_props(props);
}

}
