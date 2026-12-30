#include "xvf_debug.h"

#include "esphome/core/log.h"

#include <cmath>
#include <cstring>

namespace esphome {
namespace xvf_debug {

static const char *const TAG = "xvf_debug";

static constexpr float MIN_DBFS = -120.0f;
// One-pole smoothing per ~16 ms chunk (the decimator emits 16 kHz, the I2S
// source reads 16 ms chunks). ~0.35 gives a ~60 ms time constant.
static constexpr float LEVEL_ALPHA = 0.35f;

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

static float smooth_dbfs_(std::atomic<float> &target, float dbfs) {
  const float previous = target.load(std::memory_order_relaxed);
  const float smoothed = previous + LEVEL_ALPHA * (dbfs - previous);
  target.store(smoothed, std::memory_order_relaxed);
  return smoothed;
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

  const size_t channels = info.get_channels();
  const size_t sample_bytes = bits / 8;
  const size_t frame_bytes = info.frames_to_bytes(1);
  const size_t frame_count = frame_bytes > 0 ? capture.data.size() / frame_bytes : 0;
  if (frame_count == 0) {
    return;
  }

  // Decimator output: 16-bit stereo 16 kHz (the MicrophoneSource converts the
  // 32-bit I2S source to 16-bit). Also accept 32-bit input. Channel 0 = left
  // (STT/comms by default), channel 1 = right (ASR/wake word by default).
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
  smooth_dbfs_(this->comms_dbfs_, left_dbfs);
  smooth_dbfs_(this->asr_dbfs_, right_dbfs);
}

void XvfDebug::update() {
  if (!this->enabled_.load(std::memory_order_relaxed)) {
    return;
  }

  if (this->comms_level_sensor_ != nullptr) {
    this->comms_level_sensor_->publish_state(this->get_comms_level_dbfs());
  }
  if (this->asr_level_sensor_ != nullptr) {
    this->asr_level_sensor_->publish_state(this->get_asr_level_dbfs());
  }

  // Pick the active user-facing wake-word model with the highest sliding
  // average. Home Assistant enables only the active wake word(s); internal
  // models (stop, snooze) are skipped.
  float best_score = 0.0f;
  float best_cutoff = 0.0f;
  std::string best_model;
  if (this->mww_ != nullptr) {
    for (auto *model : this->mww_->get_wake_words()) {
      if (model == nullptr || !model->is_enabled() || model->get_internal_only()) {
        continue;
      }
      const float score = model->get_average_probability() / 255.0f;
      if (best_model.empty() || score > best_score) {
        best_score = score;
        best_cutoff = model->get_probability_cutoff() / 255.0f;
        best_model = model->get_wake_word();
      }
    }
  }

  this->wake_score_.store(best_score, std::memory_order_relaxed);
  this->wake_cutoff_.store(best_cutoff, std::memory_order_relaxed);

  if (this->wake_score_sensor_ != nullptr) {
    this->wake_score_sensor_->publish_state(best_score);
  }
  if (this->wake_cutoff_sensor_ != nullptr &&
      (std::isnan(this->last_cutoff_) || std::fabs(best_cutoff - this->last_cutoff_) > 0.0005f)) {
    this->wake_cutoff_sensor_->publish_state(best_cutoff);
    this->last_cutoff_ = best_cutoff;
  }
  if (this->wake_model_sensor_ != nullptr && best_model != this->last_model_) {
    this->wake_model_sensor_->publish_state(best_model.empty() ? std::string("None") : best_model);
    this->last_model_ = best_model;
  }
}

}  // namespace xvf_debug
}  // namespace esphome
