#pragma once

#include "esphome/components/micro_wake_word/micro_wake_word.h"
#include "esphome/components/microphone/microphone.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/component.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>

namespace esphome {
namespace xvf_debug {

/// Plain sensor entity owned by XvfDebug. The parent pushes the state.
class DebugSensor : public sensor::Sensor {};

/// Plain text sensor entity owned by XvfDebug. The parent pushes the state.
class DebugTextSensor : public text_sensor::TextSensor {};

/// Real-time diagnostic tap for the XVF3800 satellite.
///
/// It computes per-channel RMS levels (dBFS) from the stereo 16 kHz microphone
/// stream (channel 0 = comms/STT, channel 1 = ASR/wake word on the default DSP
/// route) on the microphone task and publishes them, together with the live
/// wake-word probability and cutoff of the active (enabled, non-internal)
/// model, at update_interval. Nothing is published while the debug switch is
/// off; switching it off resets the published values once.
class XvfDebug : public PollingComponent {
 public:
  void setup() override;
  void update() override;
  void dump_config() override;

  void set_microphone(microphone::Microphone *microphone) { this->microphone_ = microphone; }
  void set_micro_wake_word(micro_wake_word::MicroWakeWord *mww) { this->mww_ = mww; }
  void set_comms_level_sensor(sensor::Sensor *s) { this->comms_level_sensor_ = s; }
  void set_asr_level_sensor(sensor::Sensor *s) { this->asr_level_sensor_ = s; }
  void set_wake_score_sensor(sensor::Sensor *s) { this->wake_score_sensor_ = s; }
  void set_wake_last_score_sensor(sensor::Sensor *s) { this->wake_last_score_sensor_ = s; }
  void set_wake_ratio_sensor(sensor::Sensor *s) { this->wake_ratio_sensor_ = s; }
  void set_wake_peak_sensor(sensor::Sensor *s) { this->wake_peak_sensor_ = s; }
  void set_wake_cutoff_sensor(sensor::Sensor *s) { this->wake_cutoff_sensor_ = s; }
  void set_wake_model_sensor(text_sensor::TextSensor *s) { this->wake_model_sensor_ = s; }
  void set_trigger_count_sensor(sensor::Sensor *s) { this->trigger_count_sensor_ = s; }
  void set_last_trigger_sensor(text_sensor::TextSensor *s) { this->last_trigger_sensor_ = s; }

  void set_enabled(bool enabled);
  bool is_enabled() const { return this->enabled_.load(std::memory_order_relaxed); }

  /// Latest smoothed levels in dBFS (relative to 16-bit full scale). Read by the
  /// LED debug effect; safe to call from the main loop.
  float get_comms_level_dbfs() const { return this->comms_dbfs_.load(std::memory_order_relaxed); }
  float get_asr_level_dbfs() const { return this->asr_dbfs_.load(std::memory_order_relaxed); }
  /// Sliding-window mean probability of the scored wake-word model (0.0..1.0).
  float get_wake_score() const { return this->wake_score_.load(std::memory_order_relaxed); }
  /// Last raw probability of the scored model (0.0..1.0).
  float get_wake_last_score() const { return this->wake_last_score_.load(std::memory_order_relaxed); }
  /// Mean probability divided by the cutoff (1.0 = threshold; 0 when no model).
  float get_wake_ratio() const { return this->wake_ratio_.load(std::memory_order_relaxed); }
  /// Highest ratio seen since the debug switch was turned on.
  float get_wake_peak_ratio() const { return this->wake_peak_ratio_; }
  /// Active cutoff of the scored model (0.0..1.0), 0.0 when no model is active.
  float get_wake_cutoff() const { return this->wake_cutoff_.load(std::memory_order_relaxed); }

  /// Records a detected wake word using the current level/score snapshot.
  /// Called from the wake-word hook on the main loop.
  void record_trigger(const std::string &wake_word);

 protected:
  /// Runs on the microphone task. Keep it allocation-free and short.
  void process_audio_(const microphone::AudioCapture &capture);
  void publish_disabled_();

  microphone::Microphone *microphone_{nullptr};
  micro_wake_word::MicroWakeWord *mww_{nullptr};

  sensor::Sensor *comms_level_sensor_{nullptr};
  sensor::Sensor *asr_level_sensor_{nullptr};
  sensor::Sensor *wake_score_sensor_{nullptr};
  sensor::Sensor *wake_last_score_sensor_{nullptr};
  sensor::Sensor *wake_ratio_sensor_{nullptr};
  sensor::Sensor *wake_peak_sensor_{nullptr};
  sensor::Sensor *wake_cutoff_sensor_{nullptr};
  text_sensor::TextSensor *wake_model_sensor_{nullptr};
  sensor::Sensor *trigger_count_sensor_{nullptr};
  text_sensor::TextSensor *last_trigger_sensor_{nullptr};

  std::atomic<bool> enabled_{false};
  std::atomic<float> comms_dbfs_{-120.0f};
  std::atomic<float> asr_dbfs_{-120.0f};
  std::atomic<float> wake_score_{0.0f};
  std::atomic<float> wake_last_score_{0.0f};
  std::atomic<float> wake_ratio_{0.0f};
  std::atomic<float> wake_cutoff_{0.0f};
  std::atomic<uint32_t> last_audio_ms_{0};

  // Main-loop only, to avoid re-publishing unchanged values.
  float wake_peak_ratio_{0.0f};
  uint32_t trigger_count_{0};
  std::string last_trigger_{"None"};
  bool trigger_publish_pending_{true};
  bool reset_pending_{false};
  bool force_publish_{true};

  float last_comms_published_{NAN};
  float last_asr_published_{NAN};
  float last_score_published_{NAN};
  float last_last_score_published_{NAN};
  float last_ratio_published_{NAN};
  float last_peak_published_{NAN};
  float last_cutoff_{NAN};
  std::string last_model_;
};

}  // namespace xvf_debug
}  // namespace esphome
