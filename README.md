# pi-pico-piano

Casio Casiotone MT-68 keybed retrofit: a dual-core RP2040 (YD-RP2040, 16 MB)
build that scans a 49-key matrix, speaks USB-MIDI, synthesises audio over I2S
to a MAX98357A, and uses a VL53L0X time-of-flight sensor as a theremin-style
pitch/mod controller (and, in Piano mode, fake velocity + sustain pedal).
Formerly `piano_working_002`.

> This README was corrected against the actual sketch. Where it disagrees with
> an earlier external board/setup report, the code in this repo wins — see
> [Corrections to the external report](#corrections-to-the-external-report).

## Files

| File | Purpose |
|---|---|
| `pi-pico-piano.ino` | Main sketch. Core 0 (`setup`/`loop`): USB-MIDI, keybed scan, ToF polling, mode button. Core 1 (`setup1`/`loop1`): 8-voice synth, output over I2S. |
| `meowaltvoice.h` | `MeowAltVoice`: sample-playback voice with ping-pong sustain loop + crossfade/anti-click fades (used by `MODE_MEOW`). |
| `meow_alt_sample.h` | Meow sample data: 20,366 samples, loop 12,865–16,428, root D#5+1 cent (MIDI 75.01). Stored in SRAM (~40 KB; see note in that file) to avoid XIP flash-cache thrashing. |
| `PianoVoice.h` | `PianoVoice` + `PianoRoom`: modal/additive upright/CP piano voice (inharmonic partials, detuned unisons, hammer noise, damper) with a mono Freeverb-style room (used by `MODE_PIANO`). |
| `PIANO-INTEGRATION.md` | Integration notes for adding `MODE_PIANO` to the sketch (already applied; kept for tuning knobs/CPU notes). |
| `PrisonerVoice.h` | `PrisonerVoice`: hybrid-polyphonic bowed lead (newest key glides as lead, earlier held keys are harmony; sine + register-dependent octave layer, vibrato/drift, sequenced guitar-loop bed, free-theremin mode, top-key D6 remap) through `PianoRoom` at a wetter setting (used by `MODE_PRISONER`). |
| `PRISONER-INTEGRATION.md` | Integration notes for adding `MODE_PRISONER` to the sketch (already applied; kept for tuning knobs). |
| `PRISONER-V26-INTEGRATION.md` | Notes for the v2.6 update (already applied: physical key forwarding, loop modes, mode-exit ownership). |
| `board_details.md` | Board reference document, included as-is (not reviewed as part of this README). |

## Build settings (Arduino IDE 2.x, Earle Philhower `arduino-pico` core)

From the sketch header (lines 1–7) — keep these exact:

- **Board:** Waveshare RP2040-Plus (16MB) — *not* Generic RP2040
- **USB Stack:** Adafruit TinyUSB (enforced: the sketch `#error`s out if `USE_TINYUSB` is undefined)
- **Upload Method:** Default (picotool)

### Libraries

- `Adafruit_VL53L0X` (declared in the sketch header)
- Everything else is core-provided: `Wire`, `I2S`, `Adafruit_TinyUSB` / `Adafruit_USBD_MIDI`, `math.h`

No other libraries are needed. In particular, **Adafruit NeoPixel and
LittleFS are not used by this sketch** (see corrections below).

## Pin map (as written in the sketch)

| Function | Pins |
|---|---|
| Mode button (external, to GND, `INPUT_PULLUP`) | GP13 |
| VL53L0X ToF (`Wire1`, 100 kHz, addr `0x29`) | GP18 SDA, GP19 SCL |
| I2S audio to MAX98357A (44.1 kHz, 16-bit) | GP26 BCLK, GP27 LRC (auto), GP28 DIN |
| Keybed matrix (49 keys, active-low, 1 kHz scan, 8 ms debounce) | Rows driven: GP21, 20, 1, 2, 0, 4, 3, 5, 6 · Columns read: GP22, 16, 17, 15, 14, 12 and GP7, 8, 9, 10, 11, 12 |
| USB-MIDI | channel 1, fixed velocity 100 (Note On/Off, CC1, CC123 panic, pitch bend) |

Onboard GP25 LED, GP23 WS2812B and GP24 USR button are **unused** by this sketch.

## Behaviour

- **9 modes** (GP13 short press cycles, ≥1 s hold = MIDI panic / all-notes-off):
  Organ, Saw, Bell, Piano, Prisoner, Theremin-Pitch (ToF → pitch bend, +1 octave max),
  Theremin-Mod (ToF → CC1 vibrato depth), MIDI-Quiet (speaker muted except
  chimes, ToF still sends CC1), Meow (sampled meow voice).
- Prisoner mode: v2.6 hybrid-polyphonic bowed lead. The sketch forwards
  every physical key event and the voice owns the held-key stack: newest
  key is the gliding legato lead, earlier held keys sound as harmony
  (6 voices max, chord-compensated), releasing the lead falls back to the
  newest held key. ToF hand = volume/vibrato/glide expression; no keys
  held = free theremin anchored to the final lead pitch, ±12 semitones,
  no scale snap. Physical C6 key is remapped to D6 (releases still use
  the physical key). Sequenced guitar-loop bed is disabled
  (`LoopMode::Off` in `setup1()`; see Known issues — re-enable with
  `setLoopMode(PrisonerVoice::LoopMode::Instrument)` + level), and
  `PianoRoom` at wet 5200 (Piano mode resets it to 3600). Output gain
  4096 (1/8 of v2). I2S buffers are 6x128.
- Piano mode: fixed strike velocity 92 (the ToF hand no longer affects
  strike loudness/brightness); the hand still works as the sustain pedal
  (hand close = dampers up, with hysteresis). Piano audio bypasses the
  global one-pole low-pass and goes
  through `PianoRoom` instead.
- Mode changes and boot are confirmed with short sine chimes on I2S; `MODE_MEOW`,
  `MODE_PIANO` and `MODE_PRISONER` on entry/exit clear ringing voices.
- Core 0 ↔ Core 1 share state via `volatile` globals and a 32-entry lock-free
  note-event ring queue (`dmb` barriers).
- The ToF sensor is polled non-blockingly with I2C bus recovery; distances
  60–420 mm map to the bend/mod range, out-of-range readings fall back to neutral.

## Corrections to the external report

An earlier AI-generated board report described this project inaccurately in
several places. Corrected, code-verified facts:

1. **The diagnostic sketch in §5 of that report is not this project.**
   This repo has no `LittleFS`, no `Adafruit_NeoPixel`, no `Serial.begin()`,
   no `PICO_FLASH_SIZE_BYTES` / `FSInfo` / `getFreeHeap()` usage, and none of
   the GP25/GP23/GP24 onboard-peripheral code. The report's compile-error
   history (Problems A–D) and flash-format procedure therefore do not apply
   to this sketch unless that separate bring-up sketch is used.
2. **GP26/GP27/GP28 are not free ADC inputs here.** The report suggested
   wiring potentiometers to GP26–GP28 (ADC0–2). In this repo those pins are
   the I2S audio output (BCLK/LRC/DIN). There is no analog input or `VREF`
   use anywhere in the code. Adding pots later requires different pins.
3. **Mode switching is not on GP24.** The report's roadmap suggested the
   onboard USR button (GP24). The actual mode button is an external button
   on **GP13**. GP24 is unused.
4. **What does agree:** board profile (Waveshare RP2040-Plus 16MB, not
   Generic), TinyUSB stack, picotool upload, and USB-MIDI via
   `Adafruit_TinyUSB` / `Adafruit_USBD_MIDI` all match the report's
   recommended setup — those are already the settings in the sketch header.
5. **Not verifiable from this repo:** the report's CachyOS/Linux host setup
   (udev rules, `uucp` group, `/dev/ttyACM0`, `modprobe cdc_acm`) and board
   hardware details (flash chip, crystal, SWD pads…). This workspace is on
   Windows and the repo contains no host-side scripts. Treat those as
   external notes, not repo contents.

## Known issues / verify on hardware

- `GP12` appears in both keybed column lists (`KI_LOW` and `KI_HIGH` in the
  sketch). Harmless in software (set `INPUT_PULLUP` twice), but confirm
  against the physical keybed wiring that this reuse is intentional.
- `PianoVoice.h` as supplied decayed its plain-integer envelope amps by a
  `<1` multiplier, losing ≥1 LSB per 16-sample block — the slow tail (and
  pedal sustain) died in <1 s regardless of T60. Fixed here by storing amps
  in Q8 with 64-bit decay multiplies (host-tested: damper/pedal/retrigger
  behaviour verified on desktop). Target compile verified with the IDE's
  bundled `arduino-cli` (rp2040 core 6.5.0, Waveshare RP2040 Plus,
  TinyUSB, 16MB Sketch 1MB/FS 15MB): sketch 118,368 bytes (11% of the
  1MB sketch partition), globals 85,764 bytes (32% of 262,144).
- Piano polyphony >3 keys garbled (CPU overrun at 44.1 kHz). Mitigated by:
  nearest-entry sine lookup (no interpolation), partial cull raised to
  amp < 48, register partial tiers reduced to 13/11/10/8/7, an adaptive
  partial cap on strikes when ≥3 voices are active (8, then 6 at ≥5),
  I2S buffers 4x128 -> 6x128, and a soft knee above 18000 replacing the
  hard 24000 clip. Still verify dense low chords on hardware; if they
  crackle, try Tools -> Optimize = Optimize Even More (-O3) and/or
  CPU Speed 200 MHz (both are IDE menu settings, not in the sketch).
- Freeze on a single note (Prisoner mode, later also seen as a dead board):
  Core 0 could starve in the VL53L0X re-`begin()` retry (calibration polls
  × 20 ms I2C timeouts, retried every 1 s) while Core 1 sustained the last
  gated note. Fixed by bounding re-init to 5 attempts with I2C bus recovery
  (then hand features stay neutral and keys/button keep working), plus a
  Core 1 heartbeat failsafe: if Core 0 produces no `loop()` beat for >2 s,
  all voices are silenced once instead of droning forever.
- Random automatic mode switches while playing (as if GP13 was pressed;
  `g_mode` has no other writer): the old edge-timed debounce accepted a
  transition instantly and completed the press+release pair after the
  35 ms window, so even a 1-sample LOW glitch on the button wire advanced
  the mode. Fixed with stable-level debounce (new level must persist
  35 ms to commit; host-simulated: 1 ms/20 ms spikes produce no switch,
  taps/holds unchanged) plus a continuous-raw-LOW requirement for the
  1 s panic, so contact chatter cannot accumulate into a panic. An
  earlier version of this fix (without the continuous-hold guard, and
  bundled with unrelated changes) was rolled back after a lockup report;
  buffers/division changes from that attempt are not included.
- Known issue: sustained Prisoner play locks the board up (dead until
  power-cycle, seconds into chords/legato) with the v2.6 guitar-loop bed
  enabled. Host fuzz/bounds tests pass and CPU is 200 MHz, so this is
  hardware-timing related (Core1 producer load vs. I2S DMA handling);
  the auto-switches of the old debounce had masked it by exiting
  Prisoner mode early. Mitigation in place: loop bed off
  (`LoopMode::Off`), which is stable in hardware testing; polyphony,
  legato, free theremin and room are unaffected. Re-enabling the bed
  should wait for a load reduction (e.g. hot functions in SRAM).
- `meow_alt_sample.h` comments conflict: the header comment says the tables
  are kept in flash via `PROGMEM`, the array comment says SRAM. The arrays
  are plain non-`const` globals, i.e. they live in SRAM as the second
  comment states (`PROGMEM` is a no-op define on this core).
