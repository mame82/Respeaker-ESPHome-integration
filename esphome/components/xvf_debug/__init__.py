import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import micro_wake_word, microphone, sensor, text_sensor
from esphome.const import CONF_ID, CONF_MICROPHONE

CODEOWNERS = ["@formatBCE"]
DEPENDENCIES = ["microphone"]

CONF_MICRO_WAKE_WORD = "micro_wake_word"
CONF_COMMS_LEVEL = "comms_level"
CONF_ASR_LEVEL = "asr_level"
CONF_WAKE_SCORE = "wake_score"
CONF_WAKE_CUTOFF = "wake_cutoff"
CONF_WAKE_MODEL = "wake_model"

xvf_debug_ns = cg.esphome_ns.namespace("xvf_debug")
XvfDebug = xvf_debug_ns.class_("XvfDebug", cg.PollingComponent)
DebugSensor = xvf_debug_ns.class_("DebugSensor", sensor.Sensor)
DebugTextSensor = xvf_debug_ns.class_("DebugTextSensor", text_sensor.TextSensor)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(XvfDebug),
        cv.Required(CONF_MICROPHONE): cv.use_id(microphone.Microphone),
        cv.Required(CONF_MICRO_WAKE_WORD): cv.use_id(
            micro_wake_word.MicroWakeWord
        ),
        cv.Optional(CONF_COMMS_LEVEL): sensor.sensor_schema(
            DebugSensor,
            icon="mdi:microphone-message",
            accuracy_decimals=1,
            unit_of_measurement="dBFS",
            state_class="measurement",
            entity_category="diagnostic",
        ),
        cv.Optional(CONF_ASR_LEVEL): sensor.sensor_schema(
            DebugSensor,
            icon="mdi:account-voice",
            accuracy_decimals=1,
            unit_of_measurement="dBFS",
            state_class="measurement",
            entity_category="diagnostic",
        ),
        cv.Optional(CONF_WAKE_SCORE): sensor.sensor_schema(
            DebugSensor,
            icon="mdi:gauge",
            accuracy_decimals=3,
            state_class="measurement",
            entity_category="diagnostic",
        ),
        cv.Optional(CONF_WAKE_CUTOFF): sensor.sensor_schema(
            DebugSensor,
            icon="mdi:gauge-low",
            accuracy_decimals=3,
            entity_category="diagnostic",
        ),
        cv.Optional(CONF_WAKE_MODEL): text_sensor.text_sensor_schema(
            DebugTextSensor,
            icon="mdi:account-voice",
            entity_category="diagnostic",
        ),
    }
).extend(cv.polling_component_schema("100ms"))


async def _sensor_to_code(var, config, key, setter):
    if conf := config.get(key):
        sens = cg.new_Pvariable(conf[CONF_ID])
        await sensor.register_sensor(sens, conf)
        cg.add(getattr(var, setter)(sens))


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    mic = await cg.get_variable(config[CONF_MICROPHONE])
    cg.add(var.set_microphone(mic))
    mww = await cg.get_variable(config[CONF_MICRO_WAKE_WORD])
    cg.add(var.set_micro_wake_word(mww))

    await _sensor_to_code(
        var, config, CONF_COMMS_LEVEL, "set_comms_level_sensor"
    )
    await _sensor_to_code(var, config, CONF_ASR_LEVEL, "set_asr_level_sensor")
    await _sensor_to_code(var, config, CONF_WAKE_SCORE, "set_wake_score_sensor")
    await _sensor_to_code(var, config, CONF_WAKE_CUTOFF, "set_wake_cutoff_sensor")

    if conf := config.get(CONF_WAKE_MODEL):
        ts = cg.new_Pvariable(conf[CONF_ID])
        await text_sensor.register_text_sensor(ts, conf)
        cg.add(var.set_wake_model_sensor(ts))
