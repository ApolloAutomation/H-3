"""Automatic light sleep policy for battery-powered Apollo devices."""

import esphome.codegen as cg
from esphome.components import binary_sensor, ota
from esphome.components.esp32 import add_idf_sdkconfig_option
import esphome.config_validation as cv
from esphome.const import CONF_ID

DEPENDENCIES = [
    "esp32",
    "esp32_ble_server",
    "light",
    "ota",
    "power_management",
    "wifi",
]
AUTO_LOAD = ["binary_sensor"]

CONF_BUTTONS = "buttons"

apollo_light_sleep_ns = cg.esphome_ns.namespace("apollo_light_sleep")
ApolloLightSleep = apollo_light_sleep_ns.class_("ApolloLightSleep", cg.Component)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(ApolloLightSleep),
        cv.Optional(CONF_BUTTONS, default=[]): cv.ensure_list(
            cv.use_id(binary_sensor.BinarySensor)
        ),
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    # For measuring the time spent asleep
    add_idf_sdkconfig_option("CONFIG_PM_LIGHT_SLEEP_CALLBACKS", True)
    # The mDNS timer wakes the chip, every 100 ms by default. It sends answers
    # and announcements, which can now take up to a second.
    add_idf_sdkconfig_option("CONFIG_MDNS_TIMER_PERIOD_MS", 1000)
    ota.request_ota_state_listeners()
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    for button in config[CONF_BUTTONS]:
        cg.add(var.add_button(await cg.get_variable(button)))
