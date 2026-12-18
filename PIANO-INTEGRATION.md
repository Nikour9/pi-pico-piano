# Piano mode integration — Casio MT-68 / YD-RP2040

Put `PianoVoice.h` in the same folder as your `.ino` (next to `MeowAltVoice.h`).
No board/profile changes: keep Waveshare RP2040-Plus (16MB), Adafruit TinyUSB,
picotool. No repartitioning, no LittleFS, no new libraries.

## 1. Include (after the Meow include)
```cpp
#include "MeowAltVoice.h"
#include "PianoVoice.h"
```

## 2. Mode enum — insert MODE_PIANO after MODE_BELL
```cpp
  MODE_BELL,               // Chime: 3 rising notes
  MODE_PIANO,              // Chime: F-A-C arpeggio (upright / CP piano)
  MODE_THEREMIN_PITCH,     // Chime: upward pitch slide
```

## 3. Voice objects (next to meowVoices)
```cpp
Voice        voices[MAX_VOICES];
MeowAltVoice meowVoices[MAX_VOICES];
PianoVoice   pianoVoices[MAX_VOICES];
PianoRoom    pianoRoom;
uint32_t     pianoVoiceAge[MAX_VOICES] = {0};
```

## 4. Chime — add a case in startChime()
```cpp
    case MODE_PIANO:          chimeTotal = 9000; break; // F-A-C (~204 ms)
```
And in renderChimeSample(), add before the MODE_THEREMIN_PITCH branch:
```cpp
  } else if (chimeType == MODE_PIANO) {
    uint32_t stepLen = chimeTotal / 3;
    uint32_t step = chimeTick / stepLen;
    uint32_t pos  = chimeTick % stepLen;
    const uint8_t notes[3] = {17, 21, 24}; // F3 -> A3 -> C4 (key indices)
    inc = NOTE_INC[notes[(step < 3) ? step : 2]];
    env = (int32_t)(256 - (pos * 256) / stepLen);
```

## 5. clearAllVoices() — add piano voices + room
```cpp
    meowVoices[i].active = false;
    meowVoices[i].gate   = false;
    pianoVoices[i].active = false;
    pianoVoices[i].gate   = false;
  }
  lpState = 0;
  pianoRoom.clear();
```

## 6. triggerVoice() — add this branch right after the MODE_MEOW branch
```cpp
  if (g_mode == MODE_PIANO) {
    if (on) {
      // No key velocity on the MT-68 matrix: fake it from hand height.
      // Hand absent -> 92 (song-intro strike). Hand close -> up to ~115,
      // hand far -> ~55. This also brightens the tone, like a real strike.
      uint16_t mod = g_modQ15;
      uint8_t vel = (mod > 1200) ? (uint8_t)(55 + ((mod * 60) >> 15)) : 92;
      int8_t slot = -1;
      uint32_t oldest = 0xFFFFFFFF;
      for (uint8_t i = 0; i < MAX_VOICES; i++) {
        if (pianoVoices[i].active && pianoVoices[i].midiNote == note) { slot = i; break; }
        if (!pianoVoices[i].active && slot == -1) slot = i;
      }
      if (slot == -1) {
        slot = 0;
        for (uint8_t i = 0; i < MAX_VOICES; i++) {
          if (pianoVoiceAge[i] < oldest) { oldest = pianoVoiceAge[i]; slot = i; }
        }
      }
      pianoVoices[slot].noteOn(note, NOTE_INC[note - BASE_MIDI], vel);
      pianoVoiceAge[slot] = ++voiceCounter;
    } else {
      for (uint8_t i = 0; i < MAX_VOICES; i++) {
        if (pianoVoices[i].active && pianoVoices[i].gate && pianoVoices[i].midiNote == note) {
          pianoVoices[i].noteOff();
        }
      }
    }
    return;
  }
```

## 7. setup1() — initialise before i2s.begin()
```cpp
  PianoVoice::begin(SAMPLE_RATE);
  pianoRoom.begin();
```

## 8. loop1() — mode-change clear + piano render branch
Change the mode-change condition to also clear piano voices:
```cpp
  if (prevMode != mode && (prevMode == MODE_MEOW || mode == MODE_MEOW ||
                           prevMode == MODE_PIANO || mode == MODE_PIANO)) {
    clearAllVoices();
  }
```
Then add this render branch after the MODE_MEOW branch (before targetBend):
```cpp
  if (mode == MODE_PIANO) {
    // VL53L0X becomes the sustain pedal: hand close = dampers up.
    // Hysteresis so it does not chatter at the threshold.
    static bool sustain = false;
    uint16_t mod = g_modQ15;
    if (!sustain && mod > 19000) sustain = true;
    if (sustain && mod < 14000) sustain = false;
    PianoVoice::setSustainPedal(sustain);

    int32_t mix = 0;
    for (uint8_t i = 0; i < MAX_VOICES; i++) {
      if (pianoVoices[i].active) mix += pianoVoices[i].process() >> 2;
    }
    int32_t out = pianoRoom.process(mix) + chimeSample;
    if (out > 24000) out = 24000;
    if (out < -24000) out = -24000;
    int16_t sample = (int16_t)out;
    i2s.write16(sample, sample);
    return;
  }
```
Note: piano mode deliberately bypasses your global one-pole `lpState`
(alpha 96/256 is only ~2.6 kHz — it would muffle the hammer attack).

## Tuning knobs in PianoVoice.h
- Too clean/grand: raise `detuneCents` (4/3/2 -> 6/5/3) and inharmonicity `B`.
- Too honky: lower detune to 2/1.5/1.
- Too bright at fixed velocity: raise rolloff exponent `p` (1.58 -> 1.75).
- Ring too short: raise `t60Fund` multiplier 16 -> 20.
- Room too wet/dry: `pianoRoom.setWetQ15(3600)` in setup1 (0 = dry).
- CP-60 leaning: brighter (lower p), more detune, less room wet, shorter t60.
- Wooden upright leaning: darker (higher p), more hammer noise, wet ~4500.

## CPU note
Worst case is 8 low notes: ~19 oscillators each before culling, falling
fast as high partials decay. If you hear underrun crackle in dense low
clusters, set Tools -> Optimize to a faster (-O3) option if your core
version offers it, or drop MAX_PARTIALS for f0<110 from 16 to 12.
