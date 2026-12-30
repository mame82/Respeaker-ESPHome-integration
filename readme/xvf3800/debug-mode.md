# Wake-word / audio debug mode (prototype)

This branch adds an opt-in diagnostic mode for false wake-word triggers on the
reSpeaker XVF3800 satellite (`packages/xvf3800/debug.yaml` + the `xvf_debug`
component + a vendored `micro_wake_word` override with a probability getter).

Work only in this fork; no secrets are needed in the repository.

## What it gives you in Home Assistant

All entities are created only when the debug package is included.

| Entity | Type | Meaning |
| --- | --- | --- |
| `switch.*_wake_word_debug` | switch (diagnostic) | Enables the tap, the 10 Hz sensor updates and the LED overlay. Restores off at boot (`ALWAYS_OFF`). |
| `select.*_debug_led_mode` | select (config) | `Levels` (default) or `Wake score`. |
| `number.*_debug_level_marker` | number (config) | Marker threshold in dBFS for `Levels`, default `-30`, range `-60..-6`. |
| `sensor.*_debug_stt_comms_level` | sensor, dBFS | Smoothed RMS of channel 0 (left) = DSP comms output, STT by default. |
| `sensor.*_debug_wake_word_asr_level` | sensor, dBFS | Smoothed RMS of channel 1 (right) = DSP ASR output, `micro_wake_word` by default. |
| `sensor.*_debug_wake_word_score` | sensor, 0..1 | Sliding-window mean probability of the enabled non-internal wake-word model. |
| `sensor.*_debug_wake_word_cutoff` | sensor, 0..1 | Live cutoff of that model (published when it changes). |
| `text_sensor.*_debug_wake_word_model` | text sensor | Friendly name of the model being scored (e.g. `Kenobi`, `Hey Edith`, `None`). |

Sensors are only published while the debug switch is on. While it is off the
component does no audio math and sends nothing to HA. The update interval is
`${debug_update_interval}` (default `100ms` = 10 Hz); override the substitution
to slow it down (for example `250ms` for 4 Hz) if the HA recorder is a concern.

### LED ring modes

The ring has **12** RGB LEDs (not 16), written as one array over I2C.

* **Levels** (default): two 6-LED halves. LEDs 0..5 (first half) show the
  wake-word/ASR level, LEDs 6..11 show the STT/comms level. White bar from
  `-60..0 dBFS`; the threshold marker LED is amber and turns red while the
  level is at or above the marker.
* **Wake score**: one 12-LED bar of the live sliding-window probability (white);
  the active cutoff is a red marker LED. The bar crossing the red marker is
  what triggers a detection.

The overlay owns the ring only while the debug switch is on. It yields to the
factory-reset warning (`factory_reset_phase != 0`). Turning the switch off
clears the overlay and forces `control_leds` to repaint the normal state.

## Build setup

The fork changes `packages/xvf3800/leds.yaml` (a no-op overlay hook) and adds
`packages/xvf3800/debug.yaml`, `esphome/components/xvf_debug/` and a local
override of ESPHome's `micro_wake_word` (pinned to ESPHome 2026.12.3, with the
two probability atomics/getters added in `streaming_model.h/.cpp`).

Point `external_components` at this fork (or a local checkout while testing)
and list all five components, then add `packages/xvf3800/debug.yaml` after the
base package in your device configuration:

```yaml
substitutions:
  name: respeaker-xvf3800
  friendly_name: reSpeaker XVF3800
  respeaker_lite_ref: 2026.12.6
  debug_components_url: https://github.com/<your-fork>/Respeaker-ESPHome-integration
  debug_components_ref: feature/xvf3800-debug-mode

packages:
  respeaker:
    url: https://github.com/<your-fork>/Respeaker-ESPHome-integration
    ref: ${debug_components_ref}
    refresh: 1d
    files:
      - config/common/respeaker-xvf-satellite-base.yaml
      - packages/xvf3800/debug.yaml

external_components:
  - source:
      type: git
      url: ${debug_components_url}
      ref: ${debug_components_ref}
    components:
      - respeaker_xvf3800
      - aic3104
      - decimator
      - micro_wake_word
      - xvf_debug
    refresh: 0s

# wifi/api/ota secrets as usual
```

For a purely local check, replace the git source with
`type: local, path: esphome/components` and include
`config/common/respeaker-xvf-satellite-base.yaml` and
`packages/xvf3800/debug.yaml` from a config file in this repository (the
temporary test configs used during development are not committed).

`esphome config` validates both the debug build and the normal build without
the debug package on ESPHome 2026.12.3.

## How false-positive debugging works

1. Turn on **Wake word debug** and choose **Wake score**. The white bar is the
   model's sliding-window mean probability; the red LED is the live cutoff.
2. Watch the ring without triggering Sonos yourself. When a false trigger
   occurs, the bar reaches/passes the red LED. The `esphome.wake_word_detected`
   event from `packages/core/voice-assistant.yaml` (`send_wake_word_event`) is
   fired at the same moment, and the numeric sensors show what the score,
   cutoff and both channel levels were around that time.
3. Switch to **Levels** to see whether the false trigger correlates with room
   noise on the ASR channel, a contrast between the ASR and comms paths, or a
   high ambient level (e.g. TV/music). The amber/red marker shows the level
   threshold you set with **Debug level marker**.
4. Compare the cutoff sensor with what you configured. Cutoffs live in
   `packages/core/voice-assistant.yaml` (`apply_wake_word_sensitivity`, lines
   366-397); quantization is `int(cutoff * 255)` in `micro_wake_word/__init__.py`:

   | Model | Slightly | Moderately | Very | Notes |
   | --- | --- | --- | --- | --- |
   | `okay_nabu` | 217 = 0.85 | 176 = 0.69 | 143 = 0.56 | Manifest default 0.85 |
   | `hey_jarvis` | 247 = 0.97 | 235 = 0.92 | 212 = 0.83 | Manifest default 0.97 |
   | `hey_mycroft` | 253 = 0.99 | 242 = 0.95 | 237 = 0.93 | Manifest default 0.99 |
   | `kenobi` | **229 = 0.90** | **229 = 0.90** | **229 = 0.90** | Not in the script; manifest default `probability_cutoff: 0.9` (`microwakeword/models/v2/kenobi.json`), sliding window 5, step 10. |
   | `hey_edith` (local `!extend`) | 156 = 0.61 | 128 = 0.50 | 102 = 0.40 | Local model default 0.61 (`int(0.61*255)=155`; script uses 156). |

   When Home Assistant verifies the wake word (`va.is_wake_word_audio_active()`),
   the core script lowers `okay_nabu`/`hey_jarvis`/`hey_mycroft` to 128 / 102 / 77
   (0.50 / 0.40 / 0.30) and `hey_edith` to 128 / 102 / 77; **`kenobi` stays at
   229 = 0.90**. The VAD model (`probability_cutoff: 0.05`, line 94) is also
   disabled while HA verifies the wake word, so in normal mode a detection also
   needs the VAD to pass. Add an explicit
   `id(kenobi).set_probability_cutoff(...)` to the local script if Kenobi is the
   active model and you want sensitivity to apply to it.
5. Record only while debugging. These sensors are diagnostic; exclude them from
   the HA recorder (or slow `${debug_update_interval}`) if you do not want the
   history database to grow at 10 Hz.

To avoid audible answers on Sonos while debugging, disable/pause the satellite
route or pipeline in Home Assistant, or temporarily set the Sonos route aside;
the firmware debug mode itself does not modify the voice pipeline. (A false
wake word still starts `voice_assistant` and reaches HA as usual, which is
what you want to measure.)

## Limits and risks

* The XVF3800 I2S firmware outputs **two** channels (L/R), not the four raw
  microphones. L is the comms/STT output and R is the ASR/wake-word output by
  default (`apply_audio_tuning_()` in `respeaker_xvf3800.cpp`). Showing all four
  raw microphones live would require changing the I2S mux (`AUDIO_MGR_OP_L/R`
  to raw categories) and would break wake word/STT; this prototype does not do
  that. DSP-side `AEC_SPENERGY_VALUES` / `AEC_AZIMUTH_VALUES` over I2C would be
  the way to add beam energy later, observing the LED quiet window (`led_quiet_remaining_ms()`).
* dBFS is relative to 32-bit full scale of the decimator (`i2s_mics`, 16 kHz
  stereo, 32-bit samples); the ASR path has `ASR output gain` applied, so the
  two channels are not directly calibrated against each other.
* The LED overlay writes frames at up to the 50 ms animation tick; unchanged
  frames are dropped by `set_led_ring()`. It does not add I2C polls, so it does
  not add new issue-#115 LED/read collisions. Existing pollers still wait their
  quiet window.
* CPU/RAM: per-chunk float RMS on the microphone task (two channels, ~62
  chunks/s) and 5 small atomics; the largest extra cost is the vendored
  `micro_wake_word` component (same code as ESPHome 2026.12.3 plus the getters).
* The vendored `micro_wake_word` is pinned to ESPHome 2026.12.3. Re-copy it
  when upgrading ESPHome, or upstream the two getters to ESPHome and drop the
  override.
* The debug switch is `ALWAYS_OFF` on boot, so a reboot cannot leave the ring
  stuck in debug mode. Sensor entities keep their last value after switching
  off.
