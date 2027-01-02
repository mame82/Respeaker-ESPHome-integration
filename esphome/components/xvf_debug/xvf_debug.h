#pragma once

#include "esphome/components/micro_wake_word/micro_wake_word.h"
#include "esphome/components/microphone/microphone.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/component.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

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

class XvfDebug;

/// Minimal HTTP endpoint for downloaded wake-word trigger recordings:
///   GET  /wakeword                     (JSON manifest)
///   GET  /wakeword/clip/<seq>.wav      (WAV, 16 kHz mono PCM)
///   POST /wakeword/clear               (drop stored clips, keep sequence)
class WakeWordRecordingWebHandler : public AsyncWebHandler {
 public:
  explicit WakeWordRecordingWebHandler(XvfDebug *owner) : owner_(owner) {}

  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;

 protected:
  XvfDebug *owner_;
};

/// Real-time diagnostic tap for the XVF3800 satellite.
///
/// It computes per-channel RMS levels (dBFS) from the stereo 16 kHz microphone
/// stream (channel 0 = comms/STT, channel 1 = ASR/wake word on the default DSP
/// route) on the microphone task and publishes them, together with the live
/// wake-word probability and cutoff of the active (enabled, non-internal)
/// model, at update_interval. Nothing is published while the debug switch is
/// off; switching it off resets the published values once.
///
/// Optional (debug switch + recording switch): a PSRAM ring buffer of the
/// processed microWakeWord input stream (16 kHz mono 16-bit, same gain factor)
/// stores the last `recording_duration` before every accepted non-internal
/// wake-word detection as a WAV clip in one of `recording_slots` PSRAM slots.
/// The clips are served over the local HTTP server for hard-negative mining.
class XvfDebug : public PollingComponent {
 public:
  static constexpr uint8_t MAX_RECORDING_SLOTS = 16;

  void setup() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override;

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
  void set_recording_count_sensor(sensor::Sensor *s) { this->recording_count_sensor_ = s; }
  void set_recording_slots(uint8_t slots) {
    this->recording_slots_ = slots < 1 ? 1 : (slots > MAX_RECORDING_SLOTS ? MAX_RECORDING_SLOTS : slots);
  }
  void set_recording_duration_ms(uint32_t duration_ms) { this->recording_duration_ms_ = duration_ms; }

  void set_enabled(bool enabled);
  bool is_enabled() const { return this->enabled_.load(std::memory_order_relaxed); }

  /// Enables/disables capturing new trigger clips (requires debug mode on).
  /// Stored clips stay available over HTTP even after disabling.
  void set_recording_enabled(bool enabled);
  bool is_recording_enabled() const { return this->recording_enabled_.load(std::memory_order_relaxed); }

  /// Drops all stored clips (monotonic sequence keeps counting).
  void clear_recordings();
  /// WAV size of one clip (0 until PSRAM buffers were allocated).
  size_t get_recording_wav_size() const { return this->recording_wav_size_; }
  /// Copies a byte range of a stored WAV clip into dst; returns false when
  /// seq is not stored or offset is out of range. Used for chunked HTTP GETs.
  bool copy_recording_wav_range(uint32_t seq, size_t offset, size_t len, uint8_t *dst, size_t dst_size,
                                size_t *out_len);
  /// JSON manifest of stored clips and current recording state.
  std::string build_recordings_json();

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
  struct RecordingMeta {
    bool valid{false};
    uint32_t seq{0};
    uint32_t timestamp{0};
    uint32_t uptime_s{0};
    char wake_word[48]{};
    float score{0.0f};
    float max_score{0.0f};
    float cutoff{0.0f};
    float ratio{0.0f};
    float comms_dbfs{-120.0f};
    float asr_dbfs{-120.0f};
  };

  /// Runs on the microphone task. Keep it allocation-free and short.
  void process_audio_(const microphone::AudioCapture &capture);
  /// Runs on the microphone task for the processed microWakeWord input
  /// (16 kHz mono 16-bit, gain_factor already applied). Ring buffer writer.
  void process_recording_audio_(const microphone::AudioCapture &capture);
  void publish_disabled_();

  bool ensure_recording_buffers_();
  void store_recording_(const std::string &wake_word, float score, float max_score, float cutoff, float ratio,
                        float comms_dbfs, float asr_dbfs);
  void publish_recording_count_();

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
  sensor::Sensor *recording_count_sensor_{nullptr};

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

  // Wake-word trigger recording (PSRAM, allocated lazily on first enable).
  uint32_t recording_duration_ms_{3200};
  uint8_t recording_slots_{MAX_RECORDING_SLOTS};
  size_t recording_pcm_bytes_{0};
  size_t recording_wav_size_{0};
  uint8_t *recording_block_{nullptr};
  uint8_t *ring_buffer_{nullptr};
  uint8_t *clip_buffers_{nullptr};
  SemaphoreHandle_t recording_mutex_{nullptr};
  std::atomic<bool> recording_enabled_{false};
  size_t ring_write_pos_{0};
  size_t ring_filled_{0};
  uint32_t next_recording_seq_{0};
  uint8_t stored_recordings_{0};
  RecordingMeta recording_meta_[MAX_RECORDING_SLOTS];
  WakeWordRecordingWebHandler web_handler_{this};
};

}  // namespace xvf_debug
}  // namespace esphome
