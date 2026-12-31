#include "xvf_debug.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace esphome {
namespace xvf_debug {

static const char *const TAG = "xvf_debug";

static constexpr float MIN_DBFS = -120.0f;
// One-pole smoothing with a fixed wall-clock time constant, so the smoothing
// does not depend on the I2S/decimator chunk size.
static constexpr float LEVEL_TIME_CONSTANT_S = 0.04f;
// No audio chunk for this long means the microphone is not running (or the
// stream stopped): report silence instead of freezing the last value.
static constexpr uint32_t AUDIO_TIMEOUT_MS = 250;
// Publish thresholds: avoid 10 Hz state spam for unchanged values.
static constexpr float LEVEL_PUBLISH_EPS = 0.05f;
static constexpr float SCORE_PUBLISH_EPS = 0.001f;

void XvfDebug::setup() {
  if (this->microphone_ == nullptr) {
    ESP_LOGE(TAG, "No microphone configured");
    this->mark_failed();
    return;
  }
  this->microphone_->add_data_callback([this](const microphone::AudioCapture &capture) {
    this->process_audio_(capture);
  });
}

void XvfDebug::dump_config() {
  ESP_LOGCONFIG(TAG, "XVF3800 debug tap:");
  ESP_LOGCONFIG(TAG, "  Update interval: %u ms", this->get_update_interval());
  ESP_LOGCONFIG(TAG, "  Microphone: %s", this->microphone_ != nullptr ? "set" : "missing");
  ESP_LOGCONFIG(TAG, "  microWakeWord: %s", this->mww_ != nullptr ? "set" : "missing");
}

static float mean_square_to_dbfs_(float mean_square) {
  if (mean_square <= 1e-12f) {
    return MIN_DBFS;
  }
  const float dbfs = 10.0f * log10f(mean_square);
  return dbfs < MIN_DBFS ? MIN_DBFS : dbfs;
}

static float smooth_dbfs_(std::atomic<float> &target, float dbfs, float alpha) {
  const float previous = target.load(std::memory_order_relaxed);
  const float smoothed = previous + alpha * (dbfs - previous);
  target.store(smoothed, std::memory_order_relaxed);
  return smoothed;
}

void XvfDebug::set_enabled(bool enabled) {
  const bool was_enabled = this->enabled_.exchange(enabled, std::memory_order_relaxed);
  if (was_enabled == enabled) {
    return;
  }

  // Clear the audio/score state so a new debug session starts from a known
  // baseline and does not publish stale values from the previous session.
  this->comms_dbfs_.store(MIN_DBFS, std::memory_order_relaxed);
  this->asr_dbfs_.store(MIN_DBFS, std::memory_order_relaxed);
  this->wake_score_.store(0.0f, std::memory_order_relaxed);
  this->wake_last_score_.store(0.0f, std::memory_order_relaxed);
  this->wake_ratio_.store(0.0f, std::memory_order_relaxed);
  this->wake_cutoff_.store(0.0f, std::memory_order_relaxed);
  this->last_audio_ms_.store(0, std::memory_order_relaxed);
  this->wake_peak_ratio_ = 0.0f;

  this->last_comms_published_ = NAN;
  this->last_asr_published_ = NAN;
  this->last_score_published_ = NAN;
  this->last_last_score_published_ = NAN;
  this->last_ratio_published_ = NAN;
  this->last_peak_published_ = NAN;
  this->last_cutoff_ = NAN;
  this->last_model_.clear();
  this->force_publish_ = true;

  if (enabled) {
    this->trigger_count_ = 0;
    this->last_trigger_ = "None";
    this->trigger_publish_pending_ = true;
    this->reset_pending_ = false;
  } else {
    // Publish neutral values once in the next update() call.
    this->reset_pending_ = true;
  }
}

void XvfDebug::process_audio_(const microphone::AudioCapture &capture) {
  if (!this->enabled_.load(std::memory_order_relaxed)) {
    return;
  }

  const audio::AudioStreamInfo &info = capture.stream_info;
  const uint8_t bits = info.get_bits_per_sample();
  if ((bits != 16 && bits != 32) || info.get_channels() < 2) {
    return;
  }

  const size_t frame_bytes = info.frames_to_bytes(1);
  const size_t frame_count = frame_bytes > 0 ? capture.data.size() / frame_bytes : 0;
  if (frame_count == 0) {
    return;
  }

  // Decimator output: 16-bit stereo 16 kHz (the MicrophoneSource converts the
  // 32-bit I2S source to 16-bit). Also accept 32-bit input. Channel 0 = left,
  // channel 1 = right (comms/STT and ASR/wake word on the default DSP route).
  const uint8_t *raw = capture.data.data();
  float sum_left = 0.0f;
  float sum_right = 0.0f;
  for (size_t i = 0; i < frame_count; ++i) {
    const uint8_t *frame = raw + i * frame_bytes;
    float left_f;
    float right_f;
    if (bits == 16) {
      int16_t left;
      int16_t right;
      std::memcpy(&left, frame, sizeof(left));
      std::memcpy(&right, frame + sizeof(left), sizeof(right));
      left_f = static_cast<float>(left) / 32768.0f;
      right_f = static_cast<float>(right) / 32768.0f;
    } else {
      int32_t left;
      int32_t right;
      std::memcpy(&left, frame, sizeof(left));
      std::memcpy(&right, frame + sizeof(left), sizeof(right));
      left_f = static_cast<float>(left) / 2147483648.0f;
      right_f = static_cast<float>(right) / 2147483648.0f;
    }
    sum_left += left_f * left_f;
    sum_right += right_f * right_f;
  }

  const float left_dbfs = mean_square_to_dbfs_(sum_left / static_cast<float>(frame_count));
  const float right_dbfs = mean_square_to_dbfs_(sum_right / static_cast<float>(frame_count));

  const uint32_t sample_rate = info.get_sample_rate();
  float alpha = 0.35f;
  if (sample_rate > 0) {
    const float chunk_s = static_cast<float>(frame_count) / static_cast<float>(sample_rate);
    alpha = 1.0f - expf(-chunk_s / LEVEL_TIME_CONSTANT_S);
    if (alpha < 0.05f) {
      alpha = 0.05f;
    } else if (alpha > 0.9f) {
      alpha = 0.9f;
    }
  }
  smooth_dbfs_(this->comms_dbfs_, left_dbfs, alpha);
  smooth_dbfs_(this->asr_dbfs_, right_dbfs, alpha);
  this->last_audio_ms_.store(millis(), std::memory_order_relaxed);
}

void XvfDebug::publish_disabled_() {
  if (this->comms_level_sensor_ != nullptr) {
    this->comms_level_sensor_->publish_state(MIN_DBFS);
  }
  if (this->asr_level_sensor_ != nullptr) {
    this->asr_level_sensor_->publish_state(MIN_DBFS);
  }
  if (this->wake_score_sensor_ != nullptr) {
    this->wake_score_sensor_->publish_state(0.0f);
  }
  if (this->wake_last_score_sensor_ != nullptr) {
    this->wake_last_score_sensor_->publish_state(0.0f);
  }
  if (this->wake_ratio_sensor_ != nullptr) {
    this->wake_ratio_sensor_->publish_state(0.0f);
  }
  if (this->wake_peak_sensor_ != nullptr) {
    this->wake_peak_sensor_->publish_state(0.0f);
  }
  if (this->wake_cutoff_sensor_ != nullptr) {
    this->wake_cutoff_sensor_->publish_state(0.0f);
  }
  if (this->wake_model_sensor_ != nullptr) {
    this->wake_model_sensor_->publish_state("Off");
  }
  this->last_cutoff_ = 0.0f;
  this->last_model_ = "Off";
  this->force_publish_ = false;
}

void XvfDebug::update() {
  if (!this->enabled_.load(std::memory_order_relaxed)) {
    if (this->reset_pending_) {
      this->reset_pending_ = false;
      this->publish_disabled_();
    }
    return;
  }

  const uint32_t now = millis();
  const uint32_t last_audio = this->last_audio_ms_.load(std::memory_order_relaxed);
  if (last_audio == 0 || (now - last_audio) > AUDIO_TIMEOUT_MS) {
    this->comms_dbfs_.store(MIN_DBFS, std::memory_order_relaxed);
    this->asr_dbfs_.store(MIN_DBFS, std::memory_order_relaxed);
  }

  const bool force = this->force_publish_;
  auto publish_float = [force](sensor::Sensor *sensor, float value, float &last, float eps) {
    if (sensor == nullptr) {
      return;
    }
    if (force || std::isnan(last) || std::fabs(value - last) >= eps) {
      sensor->publish_state(value);
      last = value;
    }
  };

  publish_float(this->comms_level_sensor_, this->get_comms_level_dbfs(), this->last_comms_published_,
                LEVEL_PUBLISH_EPS);
  publish_float(this->asr_level_sensor_, this->get_asr_level_dbfs(), this->last_asr_published_, LEVEL_PUBLISH_EPS);

  // Pick the enabled user-facing model closest to its cutoff (highest
  // score/cutoff ratio). Home Assistant enables only the active wake word(s);
  // internal models (stop, snooze) are skipped.
  float best_score = 0.0f;
  float best_last = 0.0f;
  float best_ratio = 0.0f;
  float best_cutoff = 0.0f;
  const std::string *best_model = nullptr;
  if (this->mww_ != nullptr) {
    for (auto *model : this->mww_->get_wake_words()) {
      if (model == nullptr || !model->is_enabled() || model->get_internal_only()) {
        continue;
      }
      const float score = model->get_average_probability() / 255.0f;
      const float cutoff = model->get_probability_cutoff() / 255.0f;
      const float ratio = cutoff > 0.0f ? score / cutoff : 0.0f;
      if (best_model == nullptr || ratio > best_ratio || (ratio == best_ratio && score > best_score)) {
        best_score = score;
        best_last = model->get_last_probability() / 255.0f;
        best_ratio = ratio;
        best_cutoff = cutoff;
        best_model = &model->get_wake_word();
      }
    }
  }

  this->wake_score_.store(best_score, std::memory_order_relaxed);
  this->wake_last_score_.store(best_last, std::memory_order_relaxed);
  this->wake_ratio_.store(best_ratio, std::memory_order_relaxed);
  this->wake_cutoff_.store(best_cutoff, std::memory_order_relaxed);
  if (best_ratio > this->wake_peak_ratio_) {
    this->wake_peak_ratio_ = best_ratio;
  }

  publish_float(this->wake_score_sensor_, best_score, this->last_score_published_, SCORE_PUBLISH_EPS);
  publish_float(this->wake_last_score_sensor_, best_last, this->last_last_score_published_, SCORE_PUBLISH_EPS);
  publish_float(this->wake_ratio_sensor_, best_ratio, this->last_ratio_published_, SCORE_PUBLISH_EPS);
  publish_float(this->wake_peak_sensor_, this->wake_peak_ratio_, this->last_peak_published_, SCORE_PUBLISH_EPS);

  if (this->wake_cutoff_sensor_ != nullptr &&
      (force || std::isnan(this->last_cutoff_) || std::fabs(best_cutoff - this->last_cutoff_) > 0.0005f)) {
    this->wake_cutoff_sensor_->publish_state(best_cutoff);
    this->last_cutoff_ = best_cutoff;
  }

  const std::string &model_name = best_model != nullptr ? *best_model : "None";
  if (this->wake_model_sensor_ != nullptr && (force || model_name != this->last_model_)) {
    this->wake_model_sensor_->publish_state(model_name);
    this->last_model_ = model_name;
  }

  if (this->trigger_publish_pending_) {
    if (this->trigger_count_sensor_ != nullptr) {
      this->trigger_count_sensor_->publish_state(static_cast<float>(this->trigger_count_));
    }
    if (this->last_trigger_sensor_ != nullptr) {
      this->last_trigger_sensor_->publish_state(this->last_trigger_);
    }
    this->trigger_publish_pending_ = false;
  }

  this->force_publish_ = false;
}

void XvfDebug::record_trigger(const std::string &wake_word) {
  if (!this->enabled_.load(std::memory_order_relaxed)) {
    return;
  }

  this->trigger_count_++;
  const std::string &name = wake_word.empty() ? this->last_model_ : wake_word;
  // Prefer the values from the accepted DetectionEvent: the live sliding
  // window has already advanced by the time the main-loop hook runs.
  float score = this->get_wake_score();
  float max_score = score;
  float cutoff = this->get_wake_cutoff();
  if (this->mww_ != nullptr) {
    const uint8_t detection_cutoff = this->mww_->get_last_detection_probability_cutoff();
    if (detection_cutoff > 0) {
      score = this->mww_->get_last_detection_average_probability() / 255.0f;
      max_score = this->mww_->get_last_detection_max_probability() / 255.0f;
      cutoff = detection_cutoff / 255.0f;
    }
  }
  const float ratio = cutoff > 0.0f ? score / cutoff : 0.0f;
  char buffer[224];
  std::snprintf(buffer, sizeof(buffer),
                "#%u %s score=%.3f max=%.3f cutoff=%.3f ratio=%.2f comms=%.1f asr=%.1f t=%us",
                static_cast<unsigned>(this->trigger_count_), name.c_str(), score, max_score, cutoff, ratio,
                this->get_comms_level_dbfs(), this->get_asr_level_dbfs(),
                static_cast<unsigned>(millis() / 1000));
  this->last_trigger_ = buffer;
  this->trigger_publish_pending_ = true;
}

}  // namespace xvf_debug
}  // namespace esphome
