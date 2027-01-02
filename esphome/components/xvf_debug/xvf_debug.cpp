#include "xvf_debug.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <esp_heap_caps.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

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
static constexpr uint32_t RECORDING_SAMPLE_RATE = 16000;
static constexpr size_t RECORDING_BYTES_PER_MS = RECORDING_SAMPLE_RATE * 2 / 1000;  // 32 bytes/ms
static constexpr size_t WAV_HEADER_BYTES = 44;

static void write_le16_(uint8_t *dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFF);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
}

static void write_le32_(uint8_t *dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFF);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  dst[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
  dst[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

static void write_wav_header_(uint8_t *dst, uint32_t pcm_bytes, uint32_t sample_rate) {
  std::memcpy(dst, "RIFF", 4);
  write_le32_(dst + 4, pcm_bytes + 36);
  std::memcpy(dst + 8, "WAVEfmt ", 8);
  write_le32_(dst + 16, 16);             // PCM fmt chunk size
  write_le16_(dst + 20, 1);              // PCM
  write_le16_(dst + 22, 1);              // mono
  write_le32_(dst + 24, sample_rate);
  write_le32_(dst + 28, sample_rate * 2);  // byte rate
  write_le16_(dst + 32, 2);              // block align
  write_le16_(dst + 34, 16);             // bits per sample
  std::memcpy(dst + 36, "data", 4);
  write_le32_(dst + 40, pcm_bytes);
}

float XvfDebug::get_setup_priority() const { return setup_priority::WIFI - 1.0f; }

void XvfDebug::setup() {
  if (this->microphone_ == nullptr) {
    ESP_LOGE(TAG, "No microphone configured");
    this->mark_failed();
    return;
  }
  this->microphone_->add_data_callback([this](const microphone::AudioCapture &capture) {
    this->process_audio_(capture);
  });

  // Hook the processed microWakeWord input stream (16 kHz mono, gain_factor
  // already applied) so stored hard-negative clips match what the model saw.
  if (this->mww_ != nullptr) {
    if (auto *source = this->mww_->get_microphone_source(); source != nullptr) {
      source->add_data_callback([this](const microphone::AudioCapture &capture) {
        this->process_recording_audio_(capture);
      });
    } else {
      this->recording_enabled_.store(false, std::memory_order_relaxed);
      ESP_LOGW(TAG, "microWakeWord microphone source missing; wake-word recording disabled");
    }
  } else {
    this->recording_enabled_.store(false, std::memory_order_relaxed);
    ESP_LOGW(TAG, "microWakeWord missing; wake-word recording disabled");
  }

  this->recording_mutex_ = xSemaphoreCreateMutex();
  if (this->recording_mutex_ == nullptr) {
    ESP_LOGE(TAG, "Failed to create wake-word recording mutex");
    this->recording_enabled_.store(false, std::memory_order_relaxed);
  }
  if (this->recording_count_sensor_ != nullptr) {
    this->recording_count_sensor_->publish_state(0.0f);
  }

  // Expose the stored clips on the shared local HTTP server (port 80).
  if (web_server_base::global_web_server_base != nullptr) {
    web_server_base::global_web_server_base->init();
    web_server_base::global_web_server_base->add_handler(&this->web_handler_);
  } else {
    ESP_LOGW(TAG, "web_server_base unavailable; /wakeword HTTP endpoint disabled");
  }
}

void XvfDebug::dump_config() {
  ESP_LOGCONFIG(TAG, "XVF3800 debug tap:");
  ESP_LOGCONFIG(TAG, "  Update interval: %u ms", this->get_update_interval());
  ESP_LOGCONFIG(TAG, "  Microphone: %s", this->microphone_ != nullptr ? "set" : "missing");
  ESP_LOGCONFIG(TAG, "  microWakeWord: %s", this->mww_ != nullptr ? "set" : "missing");
  ESP_LOGCONFIG(TAG, "  Wake-word recording: %u ms pre-roll, %u slots, %u bytes/slot",
                static_cast<unsigned>(this->recording_duration_ms_),
                static_cast<unsigned>(this->recording_slots_),
                static_cast<unsigned>(WAV_HEADER_BYTES +
                    static_cast<size_t>(this->recording_duration_ms_) * RECORDING_BYTES_PER_MS));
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
    // Disabling the debug switch also stops capturing new clips; already
    // stored clips stay available over HTTP.
    this->recording_enabled_.store(false, std::memory_order_relaxed);
    // Publish neutral values once in the next update() call.
    this->reset_pending_ = true;
  }
}

void XvfDebug::process_recording_audio_(const microphone::AudioCapture &capture) {
  if (!this->recording_enabled_.load(std::memory_order_relaxed)) {
    return;
  }
  if (this->recording_block_ == nullptr || this->recording_mutex_ == nullptr ||
      this->recording_pcm_bytes_ == 0) {
    return;
  }
  const audio::AudioStreamInfo &info = capture.stream_info;
  if (info.get_bits_per_sample() != 16 || info.get_channels() != 1 ||
      info.get_sample_rate() != RECORDING_SAMPLE_RATE) {
    return;
  }
  const size_t len = capture.data.size();
  if (len == 0) {
    return;
  }
  const uint8_t *data = capture.data.data();
  if (xSemaphoreTake(this->recording_mutex_, pdMS_TO_TICKS(20)) != pdTRUE) {
    return;
  }
  const size_t cap = this->recording_pcm_bytes_;
  if (len >= cap) {
    std::memcpy(this->ring_buffer_, data + len - cap, cap);
    this->ring_write_pos_ = 0;
    this->ring_filled_ = cap;
  } else {
    const size_t first = std::min(len, cap - this->ring_write_pos_);
    std::memcpy(this->ring_buffer_ + this->ring_write_pos_, data, first);
    if (len > first) {
      std::memcpy(this->ring_buffer_, data + first, len - first);
    }
    this->ring_write_pos_ = (this->ring_write_pos_ + len) % cap;
    this->ring_filled_ = std::min(cap, this->ring_filled_ + len);
  }
  xSemaphoreGive(this->recording_mutex_);
}

bool XvfDebug::ensure_recording_buffers_() {
  if (this->recording_block_ != nullptr) {
    return true;
  }
  if (this->recording_mutex_ == nullptr) {
    this->recording_mutex_ = xSemaphoreCreateMutex();
  }
  if (this->recording_mutex_ == nullptr) {
    ESP_LOGE(TAG, "Failed to create wake-word recording mutex");
    return false;
  }
  if (this->recording_slots_ < 1 || this->recording_slots_ > MAX_RECORDING_SLOTS) {
    this->recording_slots_ = MAX_RECORDING_SLOTS;
  }
  if (this->recording_duration_ms_ < 1000) {
    this->recording_duration_ms_ = 1000;
  } else if (this->recording_duration_ms_ > 10000) {
    this->recording_duration_ms_ = 10000;
  }
  size_t pcm_bytes = static_cast<size_t>(this->recording_duration_ms_) * RECORDING_BYTES_PER_MS;
  pcm_bytes -= pcm_bytes % 2;
  if (pcm_bytes < 320) {
    ESP_LOGE(TAG, "Invalid wake-word recording duration");
    return false;
  }
  const size_t wav_size = WAV_HEADER_BYTES + pcm_bytes;
  const size_t total = pcm_bytes + static_cast<size_t>(this->recording_slots_) * wav_size;
  auto *block = static_cast<uint8_t *>(heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (block == nullptr) {
    ESP_LOGE(TAG,
             "Could not allocate %u bytes PSRAM for wake-word recordings (free PSRAM: %u); "
             "recording disabled",
             static_cast<unsigned>(total), static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return false;
  }
  this->recording_pcm_bytes_ = pcm_bytes;
  this->recording_wav_size_ = wav_size;
  this->recording_block_ = block;
  this->ring_buffer_ = block;
  this->clip_buffers_ = block + pcm_bytes;
  this->ring_write_pos_ = 0;
  this->ring_filled_ = 0;
  for (auto &meta : this->recording_meta_) {
    meta = RecordingMeta{};
  }
  this->stored_recordings_ = 0;
  ESP_LOGI(TAG,
           "Wake-word recording buffers allocated: %u slots x %u ms (WAV %u B) = %u B PSRAM, free PSRAM %u B",
           static_cast<unsigned>(this->recording_slots_), static_cast<unsigned>(this->recording_duration_ms_),
           static_cast<unsigned>(wav_size), static_cast<unsigned>(total),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
  return true;
}

void XvfDebug::set_recording_enabled(bool enabled) {
  if (!enabled) {
    this->recording_enabled_.store(false, std::memory_order_relaxed);
    return;
  }
  if (!this->enabled_.load(std::memory_order_relaxed)) {
    ESP_LOGW(TAG, "Wake-word recording requires the debug switch; not enabled");
    this->recording_enabled_.store(false, std::memory_order_relaxed);
    return;
  }
  if (this->mww_ == nullptr || this->mww_->get_microphone_source() == nullptr) {
    ESP_LOGW(TAG, "microWakeWord microphone source unavailable; not enabling recording");
    this->recording_enabled_.store(false, std::memory_order_relaxed);
    return;
  }
  if (!this->ensure_recording_buffers_()) {
    this->recording_enabled_.store(false, std::memory_order_relaxed);
    return;
  }
  if (xSemaphoreTake(this->recording_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
    // Start with a fresh pre-roll window; stored clips and sequence stay.
    this->ring_write_pos_ = 0;
    this->ring_filled_ = 0;
    xSemaphoreGive(this->recording_mutex_);
  }
  this->recording_enabled_.store(true, std::memory_order_relaxed);
  ESP_LOGI(TAG, "Wake-word recording enabled (%u ms pre-roll, %u slots)",
           static_cast<unsigned>(this->recording_duration_ms_), static_cast<unsigned>(this->recording_slots_));
}

void XvfDebug::publish_recording_count_() {
  if (this->recording_count_sensor_ != nullptr) {
    this->recording_count_sensor_->publish_state(static_cast<float>(this->stored_recordings_));
  }
}

void XvfDebug::clear_recordings() {
  if (this->recording_mutex_ != nullptr &&
      xSemaphoreTake(this->recording_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
    for (auto &meta : this->recording_meta_) {
      meta = RecordingMeta{};
    }
    this->stored_recordings_ = 0;
    xSemaphoreGive(this->recording_mutex_);
  } else {
    for (auto &meta : this->recording_meta_) {
      meta = RecordingMeta{};
    }
    this->stored_recordings_ = 0;
  }
  ESP_LOGI(TAG, "Cleared stored wake-word recordings");
  this->publish_recording_count_();
}

void XvfDebug::store_recording_(const std::string &wake_word, float score, float max_score, float cutoff,
                                float ratio, float comms_dbfs, float asr_dbfs) {
  if (!this->recording_enabled_.load(std::memory_order_relaxed) || this->recording_block_ == nullptr ||
      this->recording_mutex_ == nullptr || this->recording_pcm_bytes_ == 0) {
    return;
  }
  if (xSemaphoreTake(this->recording_mutex_, pdMS_TO_TICKS(100)) != pdTRUE) {
    ESP_LOGW(TAG, "Wake-word recording skipped: ring buffer busy");
    return;
  }
  const uint32_t seq = ++this->next_recording_seq_;
  const size_t slot = (seq - 1) % this->recording_slots_;
  uint8_t *wav = this->clip_buffers_ + slot * this->recording_wav_size_;
  const size_t cap = this->recording_pcm_bytes_;
  const size_t filled = this->ring_filled_ > cap ? cap : this->ring_filled_;
  const size_t missing = cap - filled;
  if (missing > 0) {
    std::memset(wav + WAV_HEADER_BYTES, 0, missing);
  }
  const size_t start = (this->ring_write_pos_ + cap - filled) % cap;
  const size_t first = std::min(filled, cap - start);
  if (first > 0) {
    std::memcpy(wav + WAV_HEADER_BYTES + missing, this->ring_buffer_ + start, first);
  }
  if (filled > first) {
    std::memcpy(wav + WAV_HEADER_BYTES + missing + first, this->ring_buffer_, filled - first);
  }
  write_wav_header_(wav, static_cast<uint32_t>(cap), RECORDING_SAMPLE_RATE);

  RecordingMeta &meta = this->recording_meta_[slot];
  meta = RecordingMeta{};
  meta.valid = true;
  meta.seq = seq;
  const time_t now = ::time(nullptr);
  meta.timestamp = now > 1700000000 ? static_cast<uint32_t>(now) : 0;
  meta.uptime_s = millis() / 1000;
  std::strncpy(meta.wake_word, wake_word.c_str(), sizeof(meta.wake_word) - 1);
  meta.wake_word[sizeof(meta.wake_word) - 1] = '\0';
  meta.score = score;
  meta.max_score = max_score;
  meta.cutoff = cutoff;
  meta.ratio = ratio;
  meta.comms_dbfs = comms_dbfs;
  meta.asr_dbfs = asr_dbfs;
  if (this->stored_recordings_ < this->recording_slots_) {
    this->stored_recordings_++;
  }
  xSemaphoreGive(this->recording_mutex_);
  ESP_LOGI(TAG, "Stored wake-word clip #%u (%s, score %.3f/%.3f, %u B) in slot %u",
           static_cast<unsigned>(seq), meta.wake_word, score, cutoff,
           static_cast<unsigned>(this->recording_wav_size_), static_cast<unsigned>(slot));
  this->publish_recording_count_();
}

bool XvfDebug::copy_recording_wav_range(uint32_t seq, size_t offset, size_t len, uint8_t *dst,
                                         size_t dst_size, size_t *out_len) {
  if (this->recording_block_ == nullptr || this->recording_mutex_ == nullptr ||
      this->recording_wav_size_ == 0 || dst == nullptr || dst_size == 0) {
    return false;
  }
  if (xSemaphoreTake(this->recording_mutex_, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  bool found = false;
  for (uint8_t i = 0; i < this->recording_slots_; ++i) {
    const RecordingMeta &meta = this->recording_meta_[i];
    if (meta.valid && meta.seq == seq) {
      if (offset < this->recording_wav_size_) {
        size_t count = std::min(len, this->recording_wav_size_ - offset);
        count = std::min(count, dst_size);
        if (count > 0) {
          std::memcpy(dst, this->clip_buffers_ + static_cast<size_t>(i) * this->recording_wav_size_ + offset,
                      count);
          if (out_len != nullptr) {
            *out_len = count;
          }
          found = true;
        }
      }
      break;
    }
  }
  xSemaphoreGive(this->recording_mutex_);
  return found;
}

std::string XvfDebug::build_recordings_json() {
  std::string out;
  out.reserve(512);
  char buf[320];
  const uint32_t next_seq = this->next_recording_seq_;
  std::snprintf(buf, sizeof(buf),
                "{\"enabled\":%s,\"recording_enabled\":%s,"
                "\"stream\":\"micro_wake_word_input\",\"sample_rate\":%u,\"bits_per_sample\":16,"
                "\"channels\":1,\"duration_ms\":%u,\"slots\":%u,\"stored\":%u,\"next_seq\":%u,\"clips\":[",
                this->is_enabled() ? "true" : "false", this->is_recording_enabled() ? "true" : "false",
                static_cast<unsigned>(RECORDING_SAMPLE_RATE), static_cast<unsigned>(this->recording_duration_ms_),
                static_cast<unsigned>(this->recording_slots_), static_cast<unsigned>(this->stored_recordings_),
                static_cast<unsigned>(next_seq));
  out += buf;

  bool lock_held = false;
  if (this->recording_mutex_ != nullptr &&
      xSemaphoreTake(this->recording_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
    lock_held = true;
  }
  const uint8_t stored = this->stored_recordings_;
  const uint32_t first_seq = stored > 0 ? next_seq - stored + 1 : next_seq + 1;
  bool first_clip = true;
  for (uint32_t seq = first_seq; seq != 0 && seq <= next_seq; ++seq) {
    const size_t slot = (seq - 1) % this->recording_slots_;
    const RecordingMeta &m = this->recording_meta_[slot];
    if (!m.valid || m.seq != seq) {
      continue;
    }
    if (!first_clip) {
      out += ",";
    }
    first_clip = false;
    std::snprintf(buf, sizeof(buf), "{\"seq\":%u,\"wake_word\":\"", static_cast<unsigned>(m.seq));
    out += buf;
    for (const char *p = m.wake_word; *p != '\0'; ++p) {
      const unsigned char c = static_cast<unsigned char>(*p);
      if (c == '"' || c == '\\') {
        out += '\\';
        out += static_cast<char>(c);
      } else if (c < 0x20) {
        out += ' ';
      } else {
        out += static_cast<char>(c);
      }
    }
    std::snprintf(buf, sizeof(buf),
                  "\",\"timestamp\":%u,\"uptime_s\":%u,\"score\":%.3f,\"max\":%.3f,\"cutoff\":%.3f,"
                  "\"ratio\":%.2f,\"comms_dbfs\":%.1f,\"asr_dbfs\":%.1f,\"bytes\":%u,"
                  "\"url\":\"/wakeword/clip/%u.wav\"}",
                  static_cast<unsigned>(m.timestamp), static_cast<unsigned>(m.uptime_s), m.score, m.max_score,
                  m.cutoff, m.ratio, m.comms_dbfs, m.asr_dbfs,
                  static_cast<unsigned>(this->recording_wav_size_), static_cast<unsigned>(m.seq));
    out += buf;
  }
  if (lock_held) {
    xSemaphoreGive(this->recording_mutex_);
  }
  out += "]}";
  return out;
}

bool WakeWordRecordingWebHandler::canHandle(AsyncWebServerRequest *request) const {
  char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
  const std::string path = request->url_to(url_buf).str();
  const auto method = request->method();
  if (method == HTTP_GET) {
    if (path == "/wakeword" || path == "/wakeword/" || path == "/wakeword/recordings.json") {
      return true;
    }
    return path.rfind("/wakeword/clip/", 0) == 0;
  }
  if (method == HTTP_POST) {
    return path == "/wakeword/clear";
  }
  return false;
}

void WakeWordRecordingWebHandler::handleRequest(AsyncWebServerRequest *request) {
  char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
  const std::string path = request->url_to(url_buf).str();
  if (path == "/wakeword" || path == "/wakeword/" || path == "/wakeword/recordings.json") {
    const std::string json = this->owner_->build_recordings_json();
    request->send(200, "application/json", json.c_str());
    return;
  }
  if (path == "/wakeword/clear") {
    this->owner_->clear_recordings();
    request->send(200, "application/json", "{\"ok\":true}");
    return;
  }
  static constexpr const char *CLIP_PREFIX = "/wakeword/clip/";
  if (path.rfind(CLIP_PREFIX, 0) == 0) {
    std::string name = path.substr(std::strlen(CLIP_PREFIX));
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".wav") == 0) {
      name.resize(name.size() - 4);
    }
    char *end = nullptr;
    const unsigned long seq = std::strtoul(name.c_str(), &end, 10);
    if (name.empty() || end == name.c_str() || (end != nullptr && *end != '\0') || seq == 0 ||
        seq > 0xFFFFFFFFUL) {
      request->send(404, "text/plain", "recording not found");
      return;
    }
    const size_t wav_size = this->owner_->get_recording_wav_size();
    if (wav_size == 0) {
      request->send(404, "text/plain", "no recordings");
      return;
    }
    // Responses are sent in small chunks (default 8 KiB, max 16 KiB). A single
    // ~100 KiB response exceeds the ESP-IDF httpd non-blocking send buffer and
    // stalls/resets the session on this device; the fetch script concatenates
    // the ranges into the WAV file.
    size_t offset = 0;
    if (request->hasArg("offset")) {
      const std::string raw = request->arg("offset");
      char *end = nullptr;
      const unsigned long value = std::strtoul(raw.c_str(), &end, 10);
      if (raw.empty() || end == raw.c_str() || (end != nullptr && *end != '\0')) {
        request->send(400, "text/plain", "invalid offset");
        return;
      }
      offset = static_cast<size_t>(value);
    }
    size_t chunk_len = 8192;
    if (request->hasArg("len")) {
      const std::string raw = request->arg("len");
      char *end = nullptr;
      const unsigned long value = std::strtoul(raw.c_str(), &end, 10);
      if (raw.empty() || end == raw.c_str() || (end != nullptr && *end != '\0') || value == 0) {
        request->send(400, "text/plain", "invalid len");
        return;
      }
      chunk_len = static_cast<size_t>(value);
    }
    if (chunk_len > 16384) {
      chunk_len = 16384;
    }
    if (offset >= wav_size) {
      request->send(400, "text/plain", "offset out of range");
      return;
    }
    if (chunk_len > wav_size - offset) {
      chunk_len = wav_size - offset;
    }
    auto *copy = static_cast<uint8_t *>(heap_caps_malloc(chunk_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (copy == nullptr) {
      request->send(503, "text/plain", "out of memory");
      return;
    }
    size_t out_size = 0;
    if (!this->owner_->copy_recording_wav_range(static_cast<uint32_t>(seq), offset, chunk_len, copy, chunk_len,
                                                &out_size) ||
        out_size == 0) {
      heap_caps_free(copy);
      request->send(404, "text/plain", "recording not found");
      return;
    }
    AsyncWebServerResponse *response = request->beginResponse(200, "audio/wav", copy, out_size);
    if (response == nullptr) {
      heap_caps_free(copy);
      request->send(500, "text/plain", "response allocation failed");
      return;
    }
    char range_buf[64];
    std::snprintf(range_buf, sizeof(range_buf), "bytes %u-%u/%u", static_cast<unsigned>(offset),
                  static_cast<unsigned>(offset + out_size - 1), static_cast<unsigned>(wav_size));
    response->addHeader("Content-Range", range_buf);
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
    delete response;
    heap_caps_free(copy);
    return;
  }
  request->send(404, "text/plain", "not found");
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

  // Capture the triggering pre-roll audio as a 16 kHz mono WAV for hard
  // negative mining. Internal Stop/Snooze models are not wake-word triggers.
  if (name != "Stop" && name != "Snooze") {
    this->store_recording_(name, score, max_score, cutoff, ratio, this->get_comms_level_dbfs(),
                           this->get_asr_level_dbfs());
  }
}

}  // namespace xvf_debug
}  // namespace esphome
