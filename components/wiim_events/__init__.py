"""wiim_events: subscribe to a WiiM's UPnP RenderingControl events (volume, mute)."""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import automation
from esphome.const import CONF_ID, CONF_PORT, CONF_TRIGGER_ID

DEPENDENCIES = ["network"]

CONF_HOST = "host"
CONF_EVENT_PATH = "event_path"
CONF_CALLBACK_PORT = "callback_port"
CONF_SUBSCRIPTION_TIMEOUT = "subscription_timeout"
CONF_ON_VOLUME_CHANGE = "on_volume_change"
CONF_ON_MUTE_CHANGE = "on_mute_change"

# Tell ESPHome how many sockets this component needs, so it sizes the lwIP socket
# pool (CONFIG_LWIP_MAX_SOCKETS) to fit. Without this the pool can run out and the
# subscription silently fails.
_SOCKET_VALIDATORS = []
try:
    from esphome.components import socket as _socket

    if hasattr(_socket, "SocketType"):
        _SOCKET_VALIDATORS = [
            _socket.consume_sockets(3, "wiim_events"),  # SUBSCRIBE client, incoming NOTIFY, margin for http_request
            _socket.consume_sockets(1, "wiim_events", _socket.SocketType.TCP_LISTEN),
            _socket.consume_sockets(2, "wiim_events", _socket.SocketType.UDP),  # httpd control + IP probe
        ]
    elif hasattr(_socket, "consume_sockets"):
        _SOCKET_VALIDATORS = [_socket.consume_sockets(5, "wiim_events")]
except ImportError:
    pass

wiim_events_ns = cg.esphome_ns.namespace("wiim_events")
WiimEvents = wiim_events_ns.class_("WiimEvents", cg.Component)
VolumeTrigger = wiim_events_ns.class_("VolumeTrigger", automation.Trigger.template(cg.int_))
MuteTrigger = wiim_events_ns.class_("MuteTrigger", automation.Trigger.template(cg.bool_))

CONFIG_SCHEMA = cv.All(cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(WiimEvents),
        cv.Required(CONF_HOST): cv.string,
        cv.Optional(CONF_PORT, default=49152): cv.port,
        cv.Optional(CONF_EVENT_PATH, default="/upnp/event/rendercontrol1"): cv.string,
        cv.Optional(CONF_CALLBACK_PORT, default=8099): cv.port,
        cv.Optional(CONF_SUBSCRIPTION_TIMEOUT, default="300s"): cv.positive_time_period_seconds,
        cv.Optional(CONF_ON_VOLUME_CHANGE): automation.validate_automation(
            {cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(VolumeTrigger)}
        ),
        cv.Optional(CONF_ON_MUTE_CHANGE): automation.validate_automation(
            {cv.GenerateID(CONF_TRIGGER_ID): cv.declare_id(MuteTrigger)}
        ),
    }
).extend(cv.COMPONENT_SCHEMA), *_SOCKET_VALIDATORS)


async def to_code(config):
    # Newer ESPHome versions can leave unused ESP-IDF components out of the build
    try:
        from esphome.components.esp32 import include_builtin_idf_component

        include_builtin_idf_component("esp_http_server")
    except ImportError:
        pass

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_host(config[CONF_HOST]))
    cg.add(var.set_port(config[CONF_PORT]))
    cg.add(var.set_event_path(config[CONF_EVENT_PATH]))
    cg.add(var.set_callback_port(config[CONF_CALLBACK_PORT]))
    cg.add(var.set_timeout(config[CONF_SUBSCRIPTION_TIMEOUT].total_seconds))

    for conf in config.get(CONF_ON_VOLUME_CHANGE, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var)
        await automation.build_automation(trigger, [(cg.int_, "x")], conf)
    for conf in config.get(CONF_ON_MUTE_CHANGE, []):
        trigger = cg.new_Pvariable(conf[CONF_TRIGGER_ID], var)
        await automation.build_automation(trigger, [(cg.bool_, "x")], conf)
