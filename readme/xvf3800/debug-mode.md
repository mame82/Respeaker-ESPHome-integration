# Wake-word / audio debug mode (fork feature)

This branch adds an opt-in diagnostic mode for false wake-word triggers on the
reSpeaker XVF3800 satellite: `packages/xvf3800/debug.yaml` plus the `xvf_debug`
component and a vendored `micro_wake_word` override with a live probability
getter. It is based on upstream `2026.12.6` and is merged with upstream `main`
(stand 2026-12-30).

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
| `sensor.*_debug_wake_word_score` | sensor, 0..1 | Sliding-window mean probability of the active (enabled, non-internal) wake-word model. |
| `sensor.*_debug_wake_word_cutoff` | sensor, 0..1 | Live cutoff of that model; published when it changes. |
| `text_sensor.*_debug_wake_word_model` | text sensor | Friendly name of the scored model (e.g. `Kenobi`, `Hey Edith`, `None`). |

The sensor values are **not** written to Home Assistant while the debug switch
is off. The component also skips the audio math while it is off (it does not
inspect the PCM stream or send state updates). After switching off, the sensors
keep their last values until the next time the switch is turned on.

## Quick start

Add the debug package and point `external_components` at this fork. The
`external_components` list must include all five components used by the
device, and `micro_wake_word` must come from the fork because the debug mode
needs its two probability getters.

```yaml
substitutions:
  name: respeaker-xvf3800
  friendly_name: reSpeaker XVF3800
  respeaker_lite_ref: 2026.12.6
  debug_components_url: https://github.com/mame82/Respeaker-ESPHome-integration
  debug_components_ref: feature/xvf3800-debug-mode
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
      - respeaker_xvf3800
      - aic3104
      - decimator
      - micro_wake_word
      - xvf_debug
    refresh: 0s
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
compile of a local debug test configuration on ESPHome 2026.12.3 succeeded
(RAM 41.6 %, flash 81.0 %). The normal upstream configuration without the debug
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
  to 16-bit by the microphone source), smoothed with a one-pole
  filter (~60 ms time constant). The comms tap has noise suppression and
  adaptive AGC; the ASR tap has the fixed **ASR output gain** and no noise
  suppression. The two dBFS values are therefore not calibrated against each
  other and change when the route/gain settings change.
* The score is the highest sliding-window mean among enabled, non-internal
  wake-word models. With the normal single active wake-word selector this is
  the active model (`text_sensor` shows its friendly name). The cutoff sensor
  is the live quantized cutoff of that model. Values are published every
  `${debug_update_interval}` (default `100ms` = 10 Hz) while the debug switch is
  on; the cutoff/model text sensors only publish on changes.
* `esphome.wake_word_detected` (from `packages/core/voice-assistant.yaml`) is
  still fired at detection time; correlate that event timestamp with the HA
  sensor history to see the score and both channel levels around a false
  trigger. The debug mode does not suppress the pipeline or Sonos output; if no
  audible answer is wanted while debugging, disable/pause the satellite route
  or pipeline in Home Assistant.

## False-positive debugging workflow

1. Enable **Wake word debug** in HA; choose **Wake score**.
2. Watch the LED ring (or the three score/cutoff/model sensors) while normal
   room audio plays. A false trigger occurs when the white bar crosses the red
   cutoff LED. The trigger time is also visible as `esphome.wake_word_detected`
   and as a normal pipeline start.
3. Compare the live cutoff sensor with what you expect. Cutoffs live in
   `packages/core/voice-assistant.yaml` (`apply_wake_word_sensitivity`), with
   quantization `int(cutoff * 255)` in `micro_wake_word/__init__.py`:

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
   229 = 0.90**. The VAD model (`probability_cutoff: 0.05`) is disabled while HA
   verifies the wake word, so in normal mode a detection also needs the VAD to
   pass. If `kenobi` is the active model and its cutoff needs to follow the
   sensitivity selector, add an explicit
   `id(kenobi).set_probability_cutoff(...)` to the local `!extend` script (and
   re-flash); the debug cutoff sensor then shows the new value live.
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
  when upgrading ESPHome, or upstream the two getters to ESPHome and drop the
  override.
* The debug switch is `ALWAYS_OFF` on boot, so a reboot cannot leave the ring
  stuck in debug mode. `Debug LED mode` and `Debug level marker` restore their
  saved values; sensor entities keep their last values after switching off.
* The debug mode is diagnostic only, not a fix for false wake-word triggers.
  Use it to measure scores/levels and then change the relevant model cutoff,
  sensitivity, gain or acoustic setup deliberately.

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
* **Sensors stop updating but keep old values:** expected after switching the
  debug switch off; turn it on again.
* **Build fails with missing probability getters:** `micro_wake_word` is still
  being loaded from upstream instead of the fork; ensure the `external_components`
  block lists `micro_wake_word` with the fork URL/ref (or local `esphome/components`).

## Validation

* `esphome config` (ESPHome 2026.12.3): valid with the debug package and without
  it.
* Full `esphome compile` of a local debug test configuration: successful, RAM
  41.6 % (`142203/341760` B), flash 81.0 % (`3186275/3932160` B).
* No device was flashed from the development environment; verify LED/quiet
  window behaviour on hardware before longer use.
