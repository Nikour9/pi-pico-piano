# Prisoner mode integration — Casio MT-68 / YD-RP2040

Put `PrisonerVoice.h` next to `PianoVoice.h` / `MeowAltVoice.h`.
No board/profile changes. It reuses `PianoRoom` as the dream-world reverb
(wetter setting), so no extra 18 KB reverb buffer.

## How it plays
- **Hold keys**: monophonic bowed lead. Keys are pitch + gate, legato
  last-note priority, pitch slides between notes (~110 ms glide).
- **VL53L0X hand while holding keys**: expression. Closer hand = louder
  (55% to 100%), deeper vibrato, and slower glide (75 ms to 300 ms) for
  the long E5 to D5 slide. Hand absent = fast, clean note changes.
- **No keys held + hand over sensor**: free theremin. Hand height is
  absolute pitch, A3..A5, closer = higher, softly attracted (65%) to
  A natural minor, the "Elegy for the Rings" scale. Move hand away to silence.

## 1. Include
```cpp
#include "PianoVoice.h"
#include "PrisonerVoice.h"
```

## 2. Mode enum — insert after MODE_PIANO
```cpp
  MODE_PIANO,              // Chime: F-A-C arpeggio (upright / CP piano)
  MODE_PRISONER,           // Chime: E-A-E (Owlk bowed lead / theremin)
```

## 3. Objects (next to pianoVoices)
```cpp
PianoVoice    pianoVoices[MAX_VOICES];
PianoRoom     pianoRoom;
PrisonerVoice prisonerVoice;
uint8_t prisonerHeld[NUM_KEYS]  = {0};
uint8_t prisonerStack[NUM_KEYS] = {0};
uint8_t prisonerStackLen = 0;
```

## 4. Chime — startChime() case + renderChimeSample() branch
```cpp
    case MODE_PRISONER:       chimeTotal = 12000; break; // E-A-E
```
```cpp
  } else if (chimeType == MODE_PRISONER) {
    uint32_t stepLen = chimeTotal / 3;
    uint32_t step = chimeTick / stepLen;
    uint32_t pos  = chimeTick % stepLen;
    const uint8_t notes[3] = {28, 33, 40}; // E4 -> A4 -> E5 (key indices)
    inc = NOTE_INC[notes[(step < 3) ? step : 2]];
    env = (int32_t)(256 - (pos * 256) / stepLen);
```

## 5. clearAllVoices() — add
```cpp
  prisonerVoice.allOff();
  memset(prisonerHeld, 0, sizeof(prisonerHeld));
  prisonerStackLen = 0;
```

## 6. triggerVoice() — branch after the MODE_PIANO branch
Legato last-note priority: releasing the top note falls back to the
previous held note with a slide, like lifting a finger off a string.
```cpp
  if (g_mode == MODE_PRISONER) {
    uint8_t idx = note - BASE_MIDI;
    if (on) {
      if (!prisonerHeld[idx]) {
        prisonerHeld[idx] = 1;
        prisonerStack[prisonerStackLen++] = note;
      }
      prisonerVoice.noteOn(note);
    } else {
      prisonerHeld[idx] = 0;
      for (uint8_t i = 0; i < prisonerStackLen; i++) {
        if (prisonerStack[i] == note) {
          for (uint8_t j = i + 1; j < prisonerStackLen; j++)
            prisonerStack[j - 1] = prisonerStack[j];
          prisonerStackLen--;
          break;
        }
      }
      if (prisonerStackLen > 0) prisonerVoice.noteOn(prisonerStack[prisonerStackLen - 1]);
      else prisonerVoice.noteOff();
    }
    return;
  }
```

## 7. setup1() — initialise
```cpp
  PrisonerVoice::begin(SAMPLE_RATE, BASE_MIDI, NOTE_INC, NUM_KEYS);
```

## 8. loop1() — mode-change clear + render branch
Extend the mode-change condition with MODE_PRISONER, then add after the
MODE_PIANO render branch. Also add `pianoRoom.setWetQ15(3600);` inside
your piano branch so the room dries back out when you leave Prisoner mode.
```cpp
  if (mode == MODE_PRISONER) {
    prisonerVoice.setHandQ15(g_modQ15);
    prisonerVoice.setFreeTheremin(prisonerStackLen == 0);
    pianoRoom.setWetQ15(5200);          // measured tail: dark, ~16% wet
    int32_t out = pianoRoom.process(prisonerVoice.process()) + chimeSample;
    if (out > 24000) out = 24000;
    if (out < -24000) out = -24000;
    int16_t sample = (int16_t)out;
    i2s.write16(sample, sample);
    return;
  }
```

## Guitar-loop bed
The reference stem has a persistent B3/D4/E4 loop under the melody.
PrisonerVoice includes it: it fades in when you play and decays over
about 2 seconds after release. Disable or reduce with:
```cpp
prisonerVoice.setLoopLevelQ15(0);       // off
prisonerVoice.setLoopLevelQ15(16000);   // half
```

## Tuning knobs in PrisonerVoice.h
- Octave layer strength by register: octaveRatioQ15() table. The cliff
  between C5 (17500) and D5 (2100) is measured; move it if your keybed
  voicing wants the bright register higher or lower.
- Vibrato: rate is vibratoPhase_ increment 769000 = 7.9 Hz, depth
  18..34 cents. Drift depth is 11 + 6 cents slow LFOs.
- Glide: tauMs 75..300 by hand distance in updateControl().
- Attack overshoot: transientQ15_ = 7200 (+22%). Set 0 for soft entry.
- Sustain decay floor: 23593/32768 = 72%. Raise toward 32767 for organ-like hold.
- Loop bed level: setLoopLevelQ15(), or loopAmp[] ratios in process().
- Room: setWetQ15(5200) in the render branch; 3600 is piano-dry.
