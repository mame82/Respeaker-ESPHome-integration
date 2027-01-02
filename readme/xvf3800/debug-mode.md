# Wake-word / audio debug mode (fork feature)

This branch adds an opt-in diagnostic mode for false wake-word triggers on the
reSpeaker XVF3800 satellite: `packages/xvf3800/debug.yaml` plus the `xvf_debug`
component and a vendored `micro_wake_word` override with live probability
getters (last, sliding-window mean and maximum). It is based on upstream
`2026.12.6` and merged with upstream `main` (stand 2026-12-30).

Repository: <https://github.com/mame82/Respeaker-ESPHome-integration>
Branch: `feature/xvf3800-debug-mode`

The debug package is not included by the normal example configuration. A build
without `packages/xvf3800/debug.yaml` behaves exactly like upstream; the only
change in an existing package is a no-op overlay hook in
`packages/xvf3800/leds.yaml`.

## What it gives you in Home Assistant

All entities are created only when the debug package is included in the device
configuration. The entity IDs use the device's normal name prefix (for example
`respeaker_xvf3800_2fef68`), not the wildcard below.

| Entity | Type | Meaning |
| --- | --- | --- |
| `switch.*_wake_word_debug` | switch, diagnostic | Enables the audio tap, the sensor updates (default 10 Hz) and the LED overlay. `ALWAYS_OFF` at boot. |
| `select.*_debug_led_mode` | select, config | `Levels` (default) or `Wake score`. |
| `number.*_debug_level_marker` | number, config | Threshold marker in dBFS for `Levels`; default `-30`, range `-60..-6`, step 1. |
| `sensor.*_debug_stt_comms_level` | sensor, dBFS | Smoothed RMS of I2S channel 0 (left): DSP comms output, STT by default. |
| `sensor.*_debug_wake_word_asr_level` | sensor, dBFS | Smoothed RMS of I2S channel 1 (right): DSP ASR output, `micro_wake_word` by default. |
| `sensor.*_debug_wake_word_score` | sensor, 0..1 | Sliding-window mean probability of the scored (enabled, non-internal) wake-word model. |
| `sensor.*_debug_wake_word_last_score` | sensor, 0..1 | Last raw probability of that model. |
| `sensor.*_debug_wake_word_ratio` | sensor, ratio | Mean probability divided by the active cutoff (`1.0` = threshold, `0` when no model). |
| `sensor.*_debug_wake_word_peak_ratio` | sensor, ratio | Highest ratio seen since the debug switch was turned on (latched). |
| `sensor.*_debug_wake_word_cutoff` | sensor, 0..1 | Live cutoff of that model; published when it changes. |
| `text_sensor.*_debug_wake_word_model` | text sensor | Friendly name of the scored model (e.g. `Kenobi`, `Hey Edith`, `None`, `Off`). |
| `sensor.*_debug_wake_word_trigger_count` | sensor, count | Wake-word detections recorded while the debug switch was on (reset on enable). |
| `text_sensor.*_debug_wake_word_last_trigger` | text sensor | Snapshot of the last detection, e.g. `#1 Kenobi score=0.912 max=0.988 cutoff=0.969 ratio=0.94 comms=-41.2 asr=-45.0 t=1234s` (score/max/cutoff from the accepted `DetectionEvent`). |
| `switch.*_debug_record_wake_word` | switch, diagnostic | Additional debug option: records the last 3.2 s before every non-internal wake-word detection as a temporary WAV clip (16 kHz mono 16-bit microWakeWord input, PSRAM ring buffer). `ALWAYS_OFF` at boot; requires **Wake word debug** on. |
| `sensor.*_debug_wake_word_recording_count` | sensor, count | Number of currently stored clips (0..`recording_slots`, default 16). |
| `button.*_debug_clear_wake_word_recordings` | button, diagnostic | Clears stored clips on the device (sequence keeps counting). |

While the debug switch is off, the component skips the audio math and does not
send periodic updates. Turning the switch **off** publishes neutral values once
(levels `-120 dBFS`, scores/ratios/cutoff `0`, model `Off`); the last trigger
snapshot remains visible for review. Turning the switch **on** resets the
levels, scores, peak ratio, trigger count and trigger snapshot and publishes a
fresh baseline. Values that do not change are not re-published (levels use a
`0.05 dBFS`, scores a `0.001` publish threshold). If no audio chunk arrives for
250 ms (microphone stopped), the level sensors report `-120 dBFS` instead of
freezing the last value.

## Quick start

Add the debug package and point `external_components` at this fork. The base
packages (`respeaker_xvf3800`, `aic3104`, `decimator`) can come from the pinned
upstream commit via `packages/xvf3800/base.yaml`; only `micro_wake_word` and
`xvf_debug` need the fork. `micro_wake_word` must come from the fork because the
debug mode needs its probability getters. Pin `debug_components_ref` to a commit
SHA for reproducible builds.

```yaml
substitutions:
  name: respeaker-xvf3800
  friendly_name: reSpeaker XVF3800
  # Upstream base (models, sounds, XMOS firmware, base components), pinned commit.
  respeaker_lite_ref: 19cc13cafa016df2672b00f80e3f2f6953aca90e
  debug_components_url: https://github.com/mame82/Respeaker-ESPHome-integration
  # Pin to the commit SHA you built/deployed.
  debug_components_ref: <fork-commit-sha>
  # Optional: slow down HA sensor updates (default 100ms = 10 Hz).
  # debug_update_interval: 250ms

packages:
  respeaker:
    url: https://github.com/mame82/Respeaker-ESPHome-integration
    ref: ${debug_components_ref}
    refresh: 1d
    files:
      - config/common/respeaker-xvf-satellite-base.yaml
      - packages/xvf3800/debug.yaml

wifi:
  ssid: !secret wifi_ssid
  password: !secret wifi_password

api:
  encryption:
    key: !secret api_key

ota:
  - platform: esphome
    id: ota_esphome
    password: !secret ota_password

external_components:
  - source:
      type: git
      url: ${debug_components_url}
      ref: ${debug_components_ref}
    components:
      - micro_wake_word
      - xvf_debug
    refresh: 1d
```

For a purely local check, replace the git source with
`type: local, path: esphome/components` and include
`config/common/respeaker-xvf-satellite-base.yaml` and
`packages/xvf3800/debug.yaml` from a config file in this repository.

Validate, build and flash with the ESPHome version matching the upstream
branch (`2026.12.3` at the time of writing):

```bash
esphome config  config/respeaker-xvf-satellite-debug.yaml
esphome compile config/respeaker-xvf-satellite-debug.yaml
esphome upload  config/respeaker-xvf-satellite-debug.yaml --device <host>
```

`esphome config` is valid both with and without the debug package. A full
compile of the device debug configuration on ESPHome 2026.12.3 succeeded
(RAM 42.0 %, flash 82.6 %). The normal upstream configuration without the debug
package is unchanged by this feature.

## LED ring modes and display behaviour

The ring has **12** RGB LEDs (not 16), written as one array over I2C. While
the debug switch is on, the debug overlay owns the ring:

* **Levels** (default): two 6-LED halves. LEDs 0..5 show the wake-word/ASR
  level (the half nearest the physical orientation of the first LED) and LEDs
  6..11 show the STT/comms level. Each half is a white bar from `-60..0 dBFS`;
  the marker LED is amber below the threshold and red at or above it. The
  marker position comes from **Debug level marker**.
* **Wake score**: one 12-LED white bar of the live sliding-window probability
  (`0..1`), with a red LED at the active cutoff (`floor(cutoff * 12)`). When the
  white bar reaches the red marker, the model's score is at or above its
  cutoff; the `sensor.*_debug_wake_word_cutoff` sensor shows the exact value.

The overlay uses at least 50 % ring brightness while active. It suppresses the
normal idle, listening, thinking, replying and error animations, the volume
display and the mute display. The factory-reset warning still has priority; the
overlay yields while `factory_reset_phase != 0`. While the debug switch is on,
the voice assistant pipeline itself is **not** changed: wake word, LED state
internals, timers and the normal pipeline continue to work; only the ring
picture is replaced. Turning the debug switch off clears the overlay, sets the
`LED force update` flag and runs `control_leds`, so the normal LED state is
restored immediately.

## Sensor and score behaviour

* The audio tap hooks the `i2s_mics` microphone stream in the microphone task.
  The 16 kHz stereo stream has two DSP outputs: channel 0 = comms (STT by
  default), channel 1 = ASR (wake word by default). With the DSP route **ASR to
  STT and wake word**, both channels carry the ASR output (see
  `packages/xvf3800/hardware.yaml`).
* Levels are RMS dBFS relative to the 16-bit full scale of the decimator
  output (`i2s_mics`: 16-bit stereo 16 kHz; the 32-bit I2S source is converted
  to 16-bit by the microphone source), smoothed with a one-pole filter with a
  fixed ~40 ms time constant (alpha derived from the actual chunk duration, so
  varying I2S chunk sizes do not change the smoothing). The comms tap has noise
  suppression and adaptive AGC; the ASR tap has the fixed **ASR output gain**
  and no noise suppression. The two dBFS values are therefore not calibrated
  against each other and change when the route/gain settings change.
* The scored model is the enabled, non-internal wake-word model with the
  highest **score/cutoff ratio** (closest to its trigger threshold), not simply
  the highest raw score. The cutoff sensor shows its live quantized cutoff;
  the ratio sensor is `mean / cutoff` (`1.0` = threshold); the peak ratio is
  latched from debug enable until the next enable. With the normal single
  active wake-word selector this is the active model (`text_sensor` shows its
  friendly name).
* Every wake-word detection while the debug switch is on runs through the
  `wake_word_detected_hook` in `packages/core/voice-assistant.yaml` (called
  before mute/timer handling) and stores a trigger snapshot in
  `sensor.*_debug_wake_word_trigger_count` / `text_sensor.*_debug_wake_word_last_trigger`:
  count, model, mean score, window max (`max=`), cutoff, ratio, both channel
  levels and uptime seconds at the detection instant (score/max/cutoff from
  the accepted DetectionEvent, not the delayed live window). That captures
  muted/ignored/internal detections too, which the 10 Hz live sensors can
  miss between samples.
* `esphome.wake_word_detected` is still fired at detection time; correlate that
  event timestamp with the HA sensor history and the trigger snapshot. The
  debug mode does not suppress the pipeline or Sonos output; if no audible
  answer is wanted while debugging, disable/pause the satellite route or
  pipeline in Home Assistant.

## Wake-word trigger recordings (hard-negative mining)

The debug package can additionally store the audio that caused a wake-word
detection, so false triggers can be used as real hard negatives for retraining
the custom wake-word models:

* `xvf_debug` hooks the processed `micro_wake_word` microphone source (not the
  raw stereo mic): the recorded stream is exactly the model input — **16 kHz
  mono, 16-bit PCM, `gain_factor` already applied** (4x in the stock config).
* A **PSRAM ring buffer** continuously keeps the last `recording_duration`
  (default `3200ms` = 3.2 s, aligned with the training augmentation window)
  while recording is enabled. On each accepted wake-word detection (except the
  internal `Stop`/`Snooze` models) the pre-roll is copied into the next WAV slot
  with a small metadata record (wake word, sequence, timestamp/uptime, score,
  max, cutoff, ratio, comms/ASR dBFS).
* Up to `recording_slots` clips (default 16, max 16) are kept in a circular
  buffer; the oldest clip is overwritten. Memory is allocated lazily in PSRAM
  on the first enable: `slots * (44 + duration_ms * 32)` bytes (~1.64 MiB for
  16 x 3200 ms). Allocation failure is logged and recording stays off.
* The option is a **second switch** in the debug UI:
  `Debug record wake word audio` (`ALWAYS_OFF` at boot). It only turns on while
  `Wake word debug` is on; turning debug off stops recording as well. Turning
  recording off stops capturing but keeps already stored clips available.
* Clips are served by the shared ESPHome HTTP server on **port 80** (local LAN
  only, no authentication):
  * `GET /wakeword` (or `/wakeword/recordings.json`) — JSON manifest with
    configuration, `next_seq`, stored clips, metadata and URLs.
  * `GET /wakeword/clip/<seq>.wav?offset=<n>&len=<bytes>` — byte range of one
    stored WAV clip (default 8 KiB, max 16 KiB per response, with
    `Content-Range`). The response is intentionally chunked because a single
    ~100 KiB response exceeds the ESP-IDF httpd non-blocking send buffer on
    this device and resets the session; the fetch helper concatenates the
    chunks into the WAV file locally.
  * `POST /wakeword/clear` — drop stored clips (sequence keeps counting).
  * The manifest is also visible via the `Debug wake word recording count`
    sensor in Home Assistant; the clear button calls the same clear path.
* The `home_lan` project fetches the clips with
  `python scripts/ai/fetch_wakeword_recordings.py` (including `--watch`) into
  the git-ignored folder `archive/wakeword_triggers/` (WAV + `.json` sidecar
  metadata); it requests the chunked clip ranges and assembles the WAV. The
  audio is private room audio; clear the device and delete local files when no
  longer needed.

Example manifest clip entry:

```json
{
  "seq": 3,
  "wake_word": "hey Kopernikus",
  "timestamp": 1798861234,
  "uptime_s": 4321,
  "score": 0.931,
  "max": 0.987,
  "cutoff": 0.925,
  "ratio": 1.01,
  "comms_dbfs": -27.4,
  "asr_dbfs": -25.8,
  "bytes": 102444,
  "url": "/wakeword/clip/3.wav"
}
```

The 3.2 s window ends at the detection instant; post-trigger audio (greeting,
pipeline pause) is intentionally not part of the clip. The clip is raw PCM
inside a standard RIFF/WAVE header and can be used directly as a 16 kHz mono
hard negative clip.

## False-positive debugging workflow

1. Enable **Wake word debug** in HA; choose **Wake score**.
2. Watch the LED ring (or the score/cutoff/ratio/model sensors) while normal
   room audio plays. A false trigger occurs when the white bar reaches/crosses
   the red cutoff LED (ratio ≥ 1.0); the peak ratio sensor keeps the closest
   value since enable. The trigger count and `Debug wake word last trigger` text
   sensor show every detection snapshot (including muted/ignored ones); the
   same time is also visible as `esphome.wake_word_detected` and as a normal
   pipeline start.
3. Compare the live cutoff sensor with what you expect. Cutoffs live in
   `packages/core/voice-assistant.yaml` (`apply_wake_word_sensitivity`) and the
   project-specific `!extend` (e.g. `respeaker-xvf3800-custom.yaml` in the
   device repo, which sets `hey_edith` and `kenobi`), with quantization
   `int(cutoff * 255)` in `micro_wake_word/__init__.py`:

   | Model | Slightly | Moderately | Very | Notes |
   | --- | --- | --- | --- | --- |
   | `okay_nabu` | 217 = 0.85 | 176 = 0.69 | 143 = 0.56 | Manifest default 0.85 |
   | `hey_jarvis` | 247 = 0.97 | 235 = 0.92 | 212 = 0.83 | Manifest default 0.97 |
   | `hey_mycroft` | 253 = 0.99 | 242 = 0.95 | 237 = 0.93 | Manifest default 0.99 |
   | `kenobi` | 247 = 0.97 | 229 = 0.90 | 204 = 0.80 | Manifest default 0.90; local `!extend` in the device config now sets this cutoff (`microwakeword/models/v2/kenobi.json`, sliding window 5, step 10). |
   | `hey_edith` (local `!extend`) | 156 = 0.61 | 128 = 0.50 | 102 = 0.40 | Local model default 0.61 (`int(0.61*255)=155`; script uses 156). |

   When Home Assistant verifies the wake word (`va.is_wake_word_audio_active()`),
   the core script lowers `okay_nabu`/`hey_jarvis`/`hey_mycroft` to 128 / 102 / 77
   (0.50 / 0.40 / 0.30); the local `!extend` lowers `hey_edith` to 128 / 102 / 77
   and `kenobi` to 230 / 204 / 179 (0.90 / 0.80 / 0.70). The VAD model
   (`probability_cutoff: 0.05`) is disabled while HA verifies the wake word, so
   in normal mode a detection also needs the VAD to pass. The Kenobi values are
   starting points for calibration with the debug cutoff/ratio/trigger snapshot
   sensors (especially `Slightly sensitive`, which is stricter than before at
   0.97).
4. Switch to **Levels**. The two halves show whether the false trigger
   correlates with a high ASR/wake-word level, a high STT/comms level, or a
   difference between the two taps. Adjust **Debug level marker** to find the
   room noise floor versus speech peak (default -30 dBFS; range -60..-6). The
   marker turns amber below and red at/above the threshold.
5. Record only while debugging. The diagnostic sensors are normal HA sensors;
   exclude them from the recorder or raise `${debug_update_interval}` to avoid
   growing the history database at 10 Hz.
6. Turn **Wake word debug** off when finished. The tap stops, sensor updates
   stop, and the normal LED behaviour returns.

## Limits and risks

* The XVF3800 I2S firmware outputs **two** channels (L/R), not the four raw
  microphones. L is the comms/STT output and R is the ASR/wake-word output by
  default (`apply_audio_tuning_()` in `respeaker_xvf3800.cpp`). Showing all four
  raw microphones live would require changing the I2S mux (`AUDIO_MGR_OP_L/R`
  to raw categories) and would break wake word/STT; this prototype does not do
  that. DSP-side `AEC_SPENERGY_VALUES` / `AEC_AZIMUTH_VALUES` over I2C would be
  the way to add beam energy later, observing the LED quiet window
  (`led_quiet_remaining_ms()`).
* dBFS is relative to 16-bit full scale of the decimator output (`i2s_mics`,
  16 kHz stereo, 16-bit samples; the 32-bit I2S source is converted to 16-bit
  by the microphone source); the ASR path has `ASR output gain` applied, so the
  two channels are not directly calibrated against each other.
* The LED overlay writes frames at up to the 50 ms animation tick; unchanged
  frames are dropped by `set_led_ring()`. It does not add I2C polls, so it does
  not add new issue-#115 LED/read collisions. Existing pollers still wait their
  quiet window.
* CPU/RAM: per-chunk float RMS on the microphone task (two channels, ~62
  chunks/s) and a few small atomics; the largest extra cost is the vendored
  `micro_wake_word` component (same code as ESPHome 2026.12.3 plus the getters).
* The vendored `micro_wake_word` is pinned to ESPHome 2026.12.3. Re-copy it
  when upgrading ESPHome, or upstream the getters to ESPHome and drop the
  override.
* The debug switch is `ALWAYS_OFF` on boot, so a reboot cannot leave the ring
  stuck in debug mode. `Debug LED mode` and `Debug level marker` restore their
  saved values; after switching off the live sensors publish neutral values
  once and the last trigger snapshot stays visible.
* The debug mode is diagnostic only, not a fix for false wake-word triggers.
  Use it to measure scores/levels and then change the relevant model cutoff,
  sensitivity, gain or acoustic setup deliberately.
* Recording buffers live in PSRAM (~1.64 MiB with the defaults) and are
  allocated on first enable; the stored clips are lost on reboot. The HTTP
  endpoint has no authentication and is reachable on the local network while
  Wi-Fi/API is up; do not expose port 80 to untrusted networks. `recording_slots`
  (1..16) and `recording_duration` (1..10 s) can be overridden in the
  `xvf_debug` config; the recorded stream is the model input after
  `micro_wake_word` `gain_factor`, so changing that gain changes the clip level
  accordingly.

## Troubleshooting

* **No debug entities in Home Assistant:** check that
  `packages/xvf3800/debug.yaml` is in the device configuration and that
  `xvf_debug` plus the vendored `micro_wake_word` are in `external_components`;
  rebuild/upload and reload the ESPHome integration.
* **Debug switch missing or resets off after reboot:** expected; the switch is
  `ALWAYS_OFF` by design.
* **LED ring does not change:** check that `Wake word debug` is on and the
  device has API/Wi-Fi connection; the factory-reset hold overrides the overlay;
  the ring brightness is at least 50 % while the overlay is active.
* **Score stays at 0 / model shows `None`:** no non-internal wake-word model is
  enabled on the device, or Home Assistant has not applied the active wake-word
  selection yet (reload/check the wake-word select entities).
* **Sensors update slowly or stay at 0:** if the debug switch was turned off
  they publish neutral values once (`-120 dBFS`, `0`, model `Off`). While on,
  unchanged values are not re-published, so history stays flat during silence;
  the last trigger snapshot remains from the last detection.
* **Build fails with missing probability getters:** `micro_wake_word` is still
  being loaded from upstream instead of the fork; ensure the `external_components`
  block lists `micro_wake_word` with the fork URL/ref (or local `esphome/components`).

## Validation

* `esphome config` (ESPHome 2026.12.3): valid with the debug package and without
  it.
* Full `esphome compile` of the home_lan device debug configuration: successful,
  RAM 42.0 % (`143435/341760` B), flash 82.6 % (`3249679/3932160` B).
* Hardware verification is done via Home Assistant after OTA; verify LED/quiet
  window behaviour on the device before longer use.
