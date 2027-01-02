# Vendored micro_wake_word override (prototype)

This directory is a copy of ESPHome **2026.12.3** `components/micro_wake_word`
(MIT/GPL per ESPHome) with one small diagnostic patch, so the XVF3800 debug
package can read live wake-word probabilities without changing the stock
component.

Changes relative to ESPHome 2026.12.3:

* `streaming_model.h`: adds `get_last_probability()`, `get_average_probability()`
  and `get_max_probability()` public getters and three `std::atomic<uint8_t>`
  members (`last_probability_`, `average_probability_`, `max_probability_`).
* `streaming_model.cpp`: updates those atomics when a new probability is
  written in `perform_streaming_inference()`, clears them when a model is
  disabled/unloaded or its probabilities are reset.
* `micro_wake_word.h`: adds `get_microphone_source()` so `xvf_debug` can hook
  the processed 16 kHz mono input stream (with `gain_factor` applied) for
  wake-word trigger recordings.

Everything else is unchanged. Re-copy this directory from the matching ESPHome
release when upgrading ESPHome, or upstream the getters to ESPHome and remove
the override. `xvf_debug` only uses the public getters; it has no other
dependency on the fork of this component.
