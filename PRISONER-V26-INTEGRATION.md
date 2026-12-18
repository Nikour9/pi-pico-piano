# Prisoner v2.6 integration

Rename `PrisonerVoice_v2_6.h` to `PrisonerVoice.h` in the sketch folder, replacing v2.5.

## Required sketch change: forward physical key events

v2.6 owns the held-key stack, chord allocation, legato lead, and last-note fallback. Remove the Prisoner monophonic stack/fallback logic from `triggerVoice()` and forward every physical transition:

```cpp
if (g_mode == MODE_PRISONER) {
  if (on) prisonerVoice.noteOn(note);
  else    prisonerVoice.noteOff(note);  // physical key, e.g. 84 not 86
  return;
}
```

Do not call `noteOn(fallbackNote)` when the lead key is released. The fallback key is already held inside `PrisonerVoice`; releasing the lead with `noteOff(leadNote)` makes it glide back automatically.

A physical held bitmap/count may remain for UI or other modes, but it must not generate fallback note events for Prisoner.

## Defaults

These are already the v2.6 defaults, so the calls are optional. Remove any old override such as `setOutputGainQ15(3072)` if you want the new default level.

```cpp
prisonerVoice.setPolyphony(true);
prisonerVoice.setTopKeyD6(true);       // physical C6 key plays D6
prisonerVoice.setOutputGainQ15(4096);
prisonerVoice.setLoopMode(PrisonerVoice::LoopMode::Instrument);
prisonerVoice.setLoopLevelQ15(32767);
```

Loop alternatives:

```cpp
prisonerVoice.setLoopMode(PrisonerVoice::LoopMode::Track);      // stem-faithful bed
prisonerVoice.setLoopMode(PrisonerVoice::LoopMode::Instrument); // lower mono-speaker bed
prisonerVoice.setLoopMode(PrisonerVoice::LoopMode::Off);
```

For chromatic top key instead of D6:

```cpp
prisonerVoice.setTopKeyD6(false);
```

For old monophonic behaviour while keeping the new loop/glide/attack:

```cpp
prisonerVoice.setPolyphony(false);
```

## Render branch

Keep one shared `PianoRoom`, wet 5200 in Prisoner mode, and restore the piano wet value in the piano branch.

```cpp
if (mode == MODE_PRISONER) {
  prisonerVoice.setHandQ15(g_modQ15);
  prisonerVoice.setFreeTheremin(true);  // engine only activates with no keys held
  pianoRoom.setWetQ15(5200);
  int32_t out = pianoRoom.process(prisonerVoice.process()) + chimeSample;
  if (out > 24000) out = 24000;
  if (out < -24000) out = -24000;
  int16_t sample = (int16_t)out;
  i2s.write16(sample, sample);
  return;
}
```

If free theremin should be user-disableable, pass that preference to `setFreeTheremin()` instead of `true`. It does not need to be gated by a sketch-side stack length; the engine suppresses it while keys are held and for about 0.6 s after final release.

## Mode exit / allOff ownership

Note events are queued from one producer core to the audio core.

- Call `noteOn()`, `noteOff(note)`, and `allOff()` from the same producer core.
- Call `process()` from the audio core.
- On mode exit, stop forwarding Prisoner key events, call `prisonerVoice.allOff()` from the producer core, and either keep calling `process()` briefly or have the audio core call `prisonerVoice.serviceEvents()` once after rendering stops.
- Do not call `serviceEvents()` concurrently with `process()`.

If `clearAllVoices()` runs on the audio core while key events are produced on the other core, do not call `allOff()` directly there; signal the producer core to send it, or keep the existing mode-change path calling `process()` until the queued clear is drained.

`allOff()` clears Prisoner voices and loop state, but it cannot clear the shared `PianoRoom`. The room tail will decay naturally; clear/reset the room separately on mode change if your sketch already supports that and you want a hard cut.

## How chords play

- Press up to six keys: newest key is the gliding lead; earlier held keys are harmony voices at about 82% lead scale, with chord compensation.
- Pressing chord notes within about 35 ms uses a fast 35 ms lead snap so block/staggered chords form cleanly.
- Pressing a new key later while holding a chord glides the lead to it; the previous lead remains as harmony if still held.
- Releasing the lead glides back to the newest remaining held key.
- Releasing a harmony key only releases that harmony voice.
- Holding more than six keys keeps the lead plus five newest harmony keys; older held keys are silent until a slot frees.
- After all keys are released, anchored free theremin behaves as in v2.5, anchored to the final lead pitch. With top-key remap on, releasing physical C6 anchors to D6.

Performance-card ornament still works, with a polyphonic twist: hold B4, tap C5/A4, and B4 remains underneath as harmony; releasing the tapped note glides the lead back to B4. Use `setPolyphony(false)` for the exact old mono ornament.

## Hardware test order

1. Single notes at gain 4096: check phrase attack for click/distortion on MT-68 speaker.
2. E5 to D5 with hand moving closer during the slide: slide should slow and arrive decisively.
3. Two-, four-, and six-note chords: check level, muddiness, and CPU/audio dropouts.
4. Hold chord, press a new lead note, release it: lead should glide out and fall back.
5. Hold B4 ornament taps; compare polyphony on/off.
6. Top key: confirm D6 with remap on, C6 with remap off; release must use physical key 84.
7. Loop modes Instrument/Track/Off in phrase gaps; Track is intentionally much more present.
8. Mode exit while chord/loop sounding: no stuck notes on re-entry.
