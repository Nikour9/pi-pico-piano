// ============================================================================
// Casio Casiotone MT-68 — Dual-Core USB-MIDI + I2S Synth + VL53L0X Theremin
// Board:     Waveshare RP2040-Plus (16MB)
// USB Stack: Adafruit TinyUSB
// Upload:    Default (picotool)
// Libraries: Adafruit_VL53L0X
// ============================================================================

#include <Arduino.h>
#include <Wire.h>
#include <I2S.h>
#include <math.h>
#include <Adafruit_VL53L0X.h>
#include "meowaltvoice.h"
#include "PianoVoice.h"
#include "PrisonerVoice.h"

#ifndef USE_TINYUSB
  #error "In Arduino IDE, set Tools -> USB Stack -> Adafruit TinyUSB"
#endif
#include <Adafruit_TinyUSB.h>

// -------------------- Pin Definitions --------------------
static const uint8_t PIN_BTN_MODE = 13;  // External pushbutton to GND

static const uint8_t PIN_I2C_SDA  = 18;  // VL53L0X SDA (Wire1)
static const uint8_t PIN_I2C_SCL  = 19;  // VL53L0X SCL (Wire1)

static const uint8_t PIN_I2S_BCLK = 26;  // MAX98357A BCLK (LRC = GP27)
static const uint8_t PIN_I2S_DIN  = 28;  // MAX98357A DIN

// Keybed Matrix (49 keys, Active-LOW, MIDI 36..84 / C1..C5)
static const uint8_t KI_LOW[6]  = {22, 16, 17, 15, 14, 12};
static const uint8_t KI_HIGH[6] = {7,  8,  9,  10, 11, 12};
static const uint8_t KC_PINS[9] = {21, 20, 1,  2,  0,  4, 3, 5, 6};

static const uint8_t  NUM_KEYS    = 49;
static const uint8_t  BASE_MIDI   = 36;   // C1
static const uint32_t SAMPLE_RATE = 44100;
static const uint8_t  MAX_VOICES  = 8;

// -------------------- Modes --------------------
enum SynthMode : uint8_t {
  MODE_ORGAN = 0,          // Chime: 1 ping
  MODE_SAW,                // Chime: 2 rising notes
  MODE_BELL,               // Chime: 3 rising notes
  MODE_PIANO,              // Chime: F-A-C arpeggio (upright / CP piano)
  MODE_PRISONER,           // Chime: E-A-E (Owlk bowed lead / theremin)
  MODE_THEREMIN_PITCH,     // Chime: upward pitch slide
  MODE_THEREMIN_MOD,       // Chime: vibrato warble
  MODE_MIDI_QUIET,         // Chime: 2 low descending notes (speaker muted)
  MODE_MEOW,               // Chime: meow pitch chirp (G5 -> C6 -> G5)
  NUM_MODES
};

static const uint8_t CHIME_BOOT = NUM_MODES; // must stay distinct from MODE_MEOW (was 7; collides once MODE_PIANO is added)
static const uint8_t CHIME_NONE = 255;

// -------------------- Objects --------------------
Adafruit_VL53L0X lox;
I2S i2s(OUTPUT);
Adafruit_USBD_MIDI usb_midi;

// -------------------- Shared Core 0 <-> Core 1 State --------------------
volatile uint8_t  g_mode       = MODE_ORGAN;
volatile uint32_t g_bendQ16    = 65536; // 65536 = 1.0x pitch, 131072 = 2.0x (+1 oct)
volatile uint16_t g_modQ15     = 0;     // 0..32767 from ToF hand height
volatile bool     g_tofReady   = false;
volatile uint32_t g_core0Beat  = 0;     // incremented every Core0 loop(); Core1 failsafe watches it
volatile bool     g_panicReq   = false;
volatile uint8_t  g_chimeReq   = CHIME_NONE;

static const uint8_t QUEUE_SIZE = 32;
volatile uint8_t  g_keyEventQueue[QUEUE_SIZE];
volatile bool     g_keyEventOn[QUEUE_SIZE];
volatile uint8_t  g_qHead = 0;
volatile uint8_t  g_qTail = 0;

// -------------------- Core 0 Keybed & Control State --------------------
bool     keyState[NUM_KEYS]    = {false};
bool     keyRawPrev[NUM_KEYS]  = {false};
uint32_t keyDebounce[NUM_KEYS] = {0};

bool     btnPrev       = HIGH;  // committed (debounced) button level
bool     btnCandActive = false; // a differing level is being timed
uint32_t btnCandSince  = 0;     // when that candidate level first appeared
uint32_t btnDownTime   = 0;
bool     btnPanicFired = false;

uint32_t lastScanMs    = 0;
uint32_t lastTofReadMs = 0;
float    smoothMm      = 600.0f;
uint8_t  lastMidiCC    = 0;
uint16_t lastPitchPB   = 8192;

// -------------------- USB-MIDI Helpers --------------------
static inline void sendMidiPacket(uint8_t b0, uint8_t b1, uint8_t b2) {
  if (!TinyUSBDevice.mounted()) return;
  uint8_t packet[4] = { (uint8_t)(b0 >> 4), b0, b1, b2 };
  usb_midi.writePacket(packet);
}

static inline void sendMidiNoteOn(uint8_t note, uint8_t vel = 100) {
  sendMidiPacket(0x90, note & 0x7F, vel & 0x7F);
}

static inline void sendMidiNoteOff(uint8_t note) {
  sendMidiPacket(0x80, note & 0x7F, 0);
}

static inline void sendMidiCC(uint8_t cc, uint8_t val) {
  sendMidiPacket(0xB0, cc & 0x7F, val & 0x7F);
}

static inline void sendMidiPitchBend(uint16_t val14) {
  sendMidiPacket(0xE0, val14 & 0x7F, (val14 >> 7) & 0x7F);
}

static inline void pushNoteEvent(uint8_t note, bool on) {
  uint8_t next = (g_qHead + 1) & (QUEUE_SIZE - 1);
  if (next != g_qTail) {
    g_keyEventQueue[g_qHead] = note;
    g_keyEventOn[g_qHead]    = on;
    asm volatile("dmb" ::: "memory");
    g_qHead = next;
  }
}

void triggerPanic() {
  g_panicReq = true;
  sendMidiCC(123, 0); // MIDI All Notes Off
  if (lastPitchPB != 8192) {
    lastPitchPB = 8192;
    sendMidiPitchBend(8192);
  }
  if (lastMidiCC != 0) {
    lastMidiCC = 0;
    sendMidiCC(1, 0);
  }
}

// -------------------- Keybed Matrix Scanner --------------------
void scanKeybed(uint32_t nowMs) {
  uint8_t keyIdx = 0;

  for (uint8_t row = 0; row < 9; row++) {
    uint8_t kcPin = KC_PINS[row];
    pinMode(kcPin, OUTPUT);
    digitalWrite(kcPin, LOW);
    delayMicroseconds(8);

    uint8_t cols = (row == 8) ? 1 : 6;
    const uint8_t* kiArr = (row < 3) ? KI_LOW : KI_HIGH;

    for (uint8_t col = 0; col < cols; col++) {
      bool rawPressed = (digitalRead(kiArr[col]) == LOW);

      if (rawPressed != keyRawPrev[keyIdx]) {
        keyRawPrev[keyIdx] = rawPressed;
        keyDebounce[keyIdx] = nowMs;
      } else if ((nowMs - keyDebounce[keyIdx]) >= 8) {
        if (rawPressed != keyState[keyIdx]) {
          keyState[keyIdx] = rawPressed;
          uint8_t midiNote = BASE_MIDI + keyIdx;
          if (rawPressed) {
            sendMidiNoteOn(midiNote, 100);
            pushNoteEvent(midiNote, true);
          } else {
            sendMidiNoteOff(midiNote);
            pushNoteEvent(midiNote, false);
          }
        }
      }
      keyIdx++;
    }

    pinMode(kcPin, INPUT); // Hi-Z
  }
}

// -------------------- I2C Bus Recovery (unstick SDA after reset) --------------------
void recoverI2CBus() {
  pinMode(PIN_I2C_SDA, INPUT_PULLUP);
  pinMode(PIN_I2C_SCL, OUTPUT);
  digitalWrite(PIN_I2C_SCL, HIGH);
  for (uint8_t i = 0; i < 9; i++) {
    if (digitalRead(PIN_I2C_SDA) == HIGH) break;
    digitalWrite(PIN_I2C_SCL, LOW);
    delayMicroseconds(5);
    digitalWrite(PIN_I2C_SCL, HIGH);
    delayMicroseconds(5);
  }
  pinMode(PIN_I2C_SCL, INPUT_PULLUP);
}

// -------------------- VL53L0X Non-Blocking Poll + Auto-Recovery --------------------
void pollThereminSensor(uint32_t nowMs) {
  static uint32_t lastRetryMs = 0;

  if (!g_tofReady) {
    static uint8_t beginAttempts = 0;
    // lox.begin() blocks on calibration polls (each I2C op up to the 20 ms
    // Wire timeout). Retrying every second against a wedged sensor can
    // starve Core0: keys/button freeze while Core1 drones on the last
    // gated note. Bound the attempts, unstick the bus first, skip the
    // begin() if SDA is still held low, and give up after 5 failures
    // (hand features stay neutral; keys/button keep working).
    if (beginAttempts < 5 && (nowMs - lastRetryMs) >= 2000) {
      lastRetryMs = nowMs;
      beginAttempts++;
      recoverI2CBus();
      if (digitalRead(PIN_I2C_SDA) == HIGH) {
        Wire1.setSDA(PIN_I2C_SDA);
        Wire1.setSCL(PIN_I2C_SCL);
        Wire1.begin();
        Wire1.setClock(100000);
        Wire1.setTimeout(20);
        if (lox.begin(0x29, false, &Wire1)) {
          lox.startRangeContinuous(20);
          lastTofReadMs = nowMs;
          g_tofReady = true;
          beginAttempts = 0;
        }
      }
    }
    return;
  }

  if (!lox.isRangeComplete()) {
    if ((nowMs - lastTofReadMs) > 500) {
      g_bendQ16  = 65536;
      g_modQ15   = 0;
      g_tofReady = false; // Force re-init if sensor stalled or was replugged
    }
    return;
  }

  lastTofReadMs = nowMs;
  uint16_t mm = lox.readRangeResult();
  if (mm < 20 || mm > 1200 || lox.readRangeStatus() == 4) {
    mm = 600;
  }

  smoothMm = smoothMm * 0.72f + (float)mm * 0.28f;

  const float minMm = 60.0f;
  const float maxMm = 420.0f;
  uint8_t m = g_mode;

  if (smoothMm <= maxMm) {
    float norm = (maxMm - constrain(smoothMm, minMm, maxMm)) / (maxMm - minMm);

    // Smooth exponential pitch bend (1.0x .. 2.0x = +1 octave)
    g_bendQ16 = (uint32_t)(65536.0f * powf(2.0f, norm));
    g_modQ15  = (uint16_t)(norm * 32767.0f);

    if (m == MODE_THEREMIN_PITCH) {
      uint16_t pb = 8192 + (uint16_t)(norm * 8191.0f);
      if (abs((int)pb - (int)lastPitchPB) >= 64) {
        lastPitchPB = pb;
        sendMidiPitchBend(pb);
      }
    } else if (m == MODE_THEREMIN_MOD || m == MODE_MIDI_QUIET) {
      uint8_t ccVal = (uint8_t)(norm * 127.0f);
      if (abs((int)ccVal - (int)lastMidiCC) >= 2) {
        lastMidiCC = ccVal;
        sendMidiCC(1, ccVal);
      }
    }
  } else {
    g_bendQ16 = 65536;
    g_modQ15  = 0;

    if (lastPitchPB != 8192) {
      lastPitchPB = 8192;
      if (m == MODE_THEREMIN_PITCH) sendMidiPitchBend(8192);
    }
    if (lastMidiCC != 0) {
      lastMidiCC = 0;
      if (m == MODE_THEREMIN_MOD || m == MODE_MIDI_QUIET) sendMidiCC(1, 0);
    }
  }
}

// ============================================================================
// CORE 0: USB-MIDI, Matrix Scan, ToF Sensor, Mode Button
// ============================================================================
void setup() {
  usb_midi.setStringDescriptor("Casio MT-68 MIDI");
  usb_midi.begin();
  if (TinyUSBDevice.mounted()) {
    TinyUSBDevice.detach();
    delay(100);
    TinyUSBDevice.attach();
  }

  pinMode(PIN_BTN_MODE, INPUT_PULLUP);

  for (uint8_t i = 0; i < 6; i++) {
    pinMode(KI_LOW[i], INPUT_PULLUP);
    pinMode(KI_HIGH[i], INPUT_PULLUP);
  }
  for (uint8_t i = 0; i < 9; i++) {
    pinMode(KC_PINS[i], INPUT);
  }

  recoverI2CBus();
  Wire1.setSDA(PIN_I2C_SDA);
  Wire1.setSCL(PIN_I2C_SCL);
  Wire1.begin();
  Wire1.setClock(100000); // Reliable 100 kHz I2C
  Wire1.setTimeout(20);

  if (lox.begin(0x29, false, &Wire1)) {
    lox.startRangeContinuous(20);
    lastTofReadMs = millis();
    g_tofReady = true;
  }
}

void loop() {
  g_core0Beat++;
  while (usb_midi.available()) {
    uint8_t dummy[4];
    usb_midi.readPacket(dummy);
  }

  uint32_t now = millis();

  // Mode Button (GP13 -> GND): Short press = next mode, Hold 1s = MIDI Panic.
  // Stable-level debounce: a new level must persist for 35 ms before it
  // commits, so glitch pulses on the button wire cannot become phantom
  // press+release mode switches (the old edge-timed debounce acted on the
  // stale mismatch after its window, so even a 1-sample LOW glitch
  // switched the mode). Panic additionally requires the raw level to stay
  // LOW continuously for 1 s: any HIGH sample restarts the hold timer, so
  // contact chatter cannot accumulate into a panic / clear-all-voices.
  bool btnNow = digitalRead(PIN_BTN_MODE);
  if (btnNow != btnPrev) {
    if (!btnCandActive) {
      btnCandActive = true;
      btnCandSince = now;
    } else if ((now - btnCandSince) >= 35) {
      btnCandActive = false;
      btnPrev = btnNow;
      if (btnNow == LOW) {
        btnDownTime = now;
        btnPanicFired = false;
      } else if (!btnPanicFired) {
        uint8_t nextMode = (g_mode + 1) % NUM_MODES;
        g_mode = nextMode;
        g_chimeReq = nextMode;

        if (lastPitchPB != 8192) {
          lastPitchPB = 8192;
          sendMidiPitchBend(8192);
        }
        if (lastMidiCC != 0) {
          lastMidiCC = 0;
          sendMidiCC(1, 0);
        }
      }
    }
  } else {
    btnCandActive = false;
  }
  if (btnNow == HIGH && btnPrev == LOW) btnDownTime = now; // not a continuous hold
  if (btnPrev == LOW && btnNow == LOW && !btnPanicFired && (now - btnDownTime) >= 1000) {
    btnPanicFired = true;
    triggerPanic();
  }

  // Pace matrix scan to 1 kHz
  if (now != lastScanMs) {
    lastScanMs = now;
    scanKeybed(now);
  }

  pollThereminSensor(now);
}

// ============================================================================
// CORE 1: Fast Integer Fixed-Point 8-Voice Synth + Boot/Mode Chime Engine
// ============================================================================
struct Voice {
  bool     active;
  bool     gate;
  bool     attacking;
  uint8_t  note;
  uint32_t phase;
  uint32_t baseInc;
  int32_t  envQ15;   // 0 .. 32767
  uint32_t age;
};

Voice        voices[MAX_VOICES];
MeowAltVoice meowVoices[MAX_VOICES];
uint32_t     meowVoiceAge[MAX_VOICES] = {0};
PianoVoice   pianoVoices[MAX_VOICES];
PianoRoom    pianoRoom;
uint32_t     pianoVoiceAge[MAX_VOICES] = {0};
PrisonerVoice prisonerVoice;  // v2.6 owns its held-key stack internally
int16_t  SIN_LUT[256];
uint32_t NOTE_INC[NUM_KEYS];
uint32_t voiceCounter  = 0;
uint32_t lfoPhase      = 0;
uint32_t lfoInc        = 0;
int32_t  bendSmoothQ16 = 65536;
int32_t  lpState       = 0;

// Chime Sequencer State
bool     chimeActive   = false;
uint8_t  chimeType     = CHIME_NONE;
uint32_t chimeTick     = 0;
uint32_t chimeTotal    = 0;
uint32_t chimePhase    = 0;

void startChime(uint8_t type) {
  chimeType   = type;
  chimeTick   = 0;
  chimePhase  = 0;
  chimeActive = true;

  switch (type) {
    case MODE_ORGAN:          chimeTotal = 3500; break; // 1 note  (~80 ms)
    case MODE_SAW:            chimeTotal = 6000; break; // 2 notes (~136 ms)
    case MODE_BELL:           chimeTotal = 8400; break; // 3 notes (~190 ms)
    case MODE_PIANO:          chimeTotal = 9000; break; // F-A-C (~204 ms)
    case MODE_PRISONER:       chimeTotal = 12000; break; // E-A-E
    case MODE_THEREMIN_PITCH: chimeTotal = 7500; break; // Glide   (~170 ms)
    case MODE_THEREMIN_MOD:   chimeTotal = 7500; break; // Vibrato (~170 ms)
    case MODE_MIDI_QUIET:     chimeTotal = 6000; break; // 2 low   (~136 ms)
    case MODE_MEOW:           chimeTotal = 7500; break; // Meow    (~170 ms)
    case CHIME_BOOT:          chimeTotal = 9000; break; // 3 boot  (~204 ms)
    default:                  chimeActive = false; break;
  }
}

int32_t renderChimeSample() {
  if (!chimeActive) return 0;
  if (chimeTick >= chimeTotal) {
    chimeActive = false;
    return 0;
  }

  uint32_t inc = 0;
  int32_t  env = 0; // 0..256

  if (chimeType == MODE_ORGAN) {
    inc = NOTE_INC[36]; // C4
    env = (int32_t)(256 - (chimeTick * 256) / chimeTotal);
  } else if (chimeType == MODE_SAW) {
    uint32_t step = chimeTick / 3000;
    uint32_t pos  = chimeTick % 3000;
    inc = (step == 0) ? NOTE_INC[36] : NOTE_INC[38]; // C4 -> D4
    env = (int32_t)(256 - (pos * 256) / 3000);
  } else if (chimeType == MODE_BELL || chimeType == CHIME_BOOT) {
    uint32_t stepLen = chimeTotal / 3;
    uint32_t step = chimeTick / stepLen;
    uint32_t pos  = chimeTick % stepLen;
    const uint8_t notes[3] = {36, 40, 43}; // C4 -> E4 -> G4
    inc = NOTE_INC[notes[(step < 3) ? step : 2]];
    env = (int32_t)(256 - (pos * 256) / stepLen);
  } else if (chimeType == MODE_PIANO) {
    uint32_t stepLen = chimeTotal / 3;
    uint32_t step = chimeTick / stepLen;
    uint32_t pos  = chimeTick % stepLen;
    const uint8_t notes[3] = {17, 21, 24}; // F3 -> A3 -> C4 (key indices)
    inc = NOTE_INC[notes[(step < 3) ? step : 2]];
    env = (int32_t)(256 - (pos * 256) / stepLen);
  } else if (chimeType == MODE_PRISONER) {
    uint32_t stepLen = chimeTotal / 3;
    uint32_t step = chimeTick / stepLen;
    uint32_t pos  = chimeTick % stepLen;
    const uint8_t notes[3] = {28, 33, 40}; // E4 -> A4 -> E5 (key indices)
    inc = NOTE_INC[notes[(step < 3) ? step : 2]];
    env = (int32_t)(256 - (pos * 256) / stepLen);
  } else if (chimeType == MODE_THEREMIN_PITCH) {
    // Smooth upward octave glide (C4 -> C5)
    inc = NOTE_INC[36] + (uint32_t)(((uint64_t)NOTE_INC[36] * chimeTick) / chimeTotal);
    env = (int32_t)(256 - (chimeTick * 256) / chimeTotal);
  } else if (chimeType == MODE_THEREMIN_MOD) {
    // Warbling vibrato on G4
    int32_t vib = SIN_LUT[(uint8_t)(chimeTick >> 4)];
    inc = NOTE_INC[43] + (int32_t)((((int64_t)NOTE_INC[43] * vib) >> 15) >> 4);
    env = (int32_t)(256 - (chimeTick * 256) / chimeTotal);
  } else if (chimeType == MODE_MIDI_QUIET) {
    // 2 descending low notes (G3 -> C3)
    uint32_t step = chimeTick / 3000;
    uint32_t pos  = chimeTick % 3000;
    inc = (step == 0) ? NOTE_INC[31] : NOTE_INC[24];
    env = (int32_t)(256 - (pos * 256) / 3000);
  } else if (chimeType == MODE_MEOW) {
    // Rising-then-falling meow chirp
    uint32_t half = chimeTotal / 2;
    if (chimeTick < half) {
      inc = NOTE_INC[43] + (uint32_t)(((uint64_t)(NOTE_INC[48] - NOTE_INC[43]) * chimeTick) / half);
    } else {
      uint32_t t = chimeTick - half;
      inc = NOTE_INC[48] - (uint32_t)(((uint64_t)(NOTE_INC[48] - NOTE_INC[43]) * t) / (chimeTotal - half));
    }
    env = (int32_t)(256 - (chimeTick * 256) / chimeTotal);
  }

  chimePhase += inc;
  chimeTick++;

  int32_t s = SIN_LUT[(uint8_t)(chimePhase >> 24)];
  return ((s * env) >> 8) >> 3;
}

void clearAllVoices() {
  for (uint8_t i = 0; i < MAX_VOICES; i++) {
    voices[i].active    = false;
    voices[i].gate      = false;
    voices[i].attacking = false;
    voices[i].envQ15    = 0;
    meowVoices[i].active = false;
    meowVoices[i].gate   = false;
    pianoVoices[i].active = false;
    pianoVoices[i].gate   = false;
  }
  lpState = 0;
  pianoRoom.clear();
  // v2.6: allOff() only enqueues. triggerVoice()/clearAllVoices()/process()
  // all run sequentially on Core1 here, so drain the queue now to apply
  // the clear immediately even when Prisoner mode is being exited (in
  // which case process() will not be called again until re-entry).
  prisonerVoice.allOff();
  prisonerVoice.serviceEvents();
}

void triggerVoice(uint8_t note, bool on) {
  if (note < BASE_MIDI || note >= BASE_MIDI + NUM_KEYS) return;

  if (g_mode == MODE_MEOW) {
    if (on) {
      int8_t slot = -1;
      uint32_t oldest = 0xFFFFFFFF;
      for (uint8_t i = 0; i < MAX_VOICES; i++) {
        if (meowVoices[i].active && meowVoices[i].midiNote == note) {
          slot = i;
          break;
        }
        if (!meowVoices[i].active && slot == -1) {
          slot = i;
        }
      }
      if (slot == -1) {
        slot = 0;
        for (uint8_t i = 0; i < MAX_VOICES; i++) {
          if (meowVoiceAge[i] < oldest) {
            oldest = meowVoiceAge[i];
            slot = i;
          }
        }
      }
      meowVoices[slot].noteOn(note);
      meowVoiceAge[slot] = ++voiceCounter;
    } else {
      for (uint8_t i = 0; i < MAX_VOICES; i++) {
        if (meowVoices[i].active && meowVoices[i].gate && meowVoices[i].midiNote == note) {
          meowVoices[i].noteOff();
        }
      }
    }
    return;
  }

  if (g_mode == MODE_PIANO) {
    if (on) {
      // Fixed strike velocity: the MT-68 matrix has no velocity sensing,
      // and hand-height velocity made strikes randomly loud/bright.
      // (The ToF hand still drives the sustain pedal in loop1().)
      const uint8_t vel = 92;
      // CPU guard: each piano voice costs up to ~16 oscillators/sample.
      // Past ~3 active voices the 44.1 kHz budget overruns and the I2S
      // buffer drains (garbled/underrun audio), so cap partials on new
      // strikes as polyphony grows. 1-3 voices keep the full timbre.
      int activeCount = 0;
      for (uint8_t i = 0; i < MAX_VOICES; i++) {
        if (pianoVoices[i].active) activeCount++;
      }
      int partialCap = (activeCount >= 5) ? 6 : (activeCount >= 3) ? 8 : 0;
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
      pianoVoices[slot].noteOn(note, NOTE_INC[note - BASE_MIDI], vel, partialCap);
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

  if (g_mode == MODE_PRISONER) {
    // v2.6 owns the held-key stack, chord allocation, legato lead and
    // last-note fallback: forward every physical transition as-is.
    // Never synthesize a fallback noteOn here — releasing the lead with
    // noteOff(leadNote) makes the engine glide back to the newest held
    // key automatically. Release uses the physical key (e.g. 84), not
    // the remapped pitch (86 for the D6 top key).
    if (on) prisonerVoice.noteOn(note);
    else    prisonerVoice.noteOff(note);
    return;
  }

  if (on) {
    int8_t slot = -1;
    bool reusingSame = false;
    uint32_t oldest = 0xFFFFFFFF;
    for (uint8_t i = 0; i < MAX_VOICES; i++) {
      if (voices[i].active && voices[i].note == note) {
        slot = i;
        reusingSame = true;
        break;
      }
      if (!voices[i].active && slot == -1) {
        slot = i;
      }
    }
    if (slot == -1) {
      slot = 0;
      for (uint8_t i = 0; i < MAX_VOICES; i++) {
        if (voices[i].age < oldest) {
          oldest = voices[i].age;
          slot = i;
        }
      }
    }
    voices[slot].active    = true;
    voices[slot].gate      = true;
    voices[slot].attacking = true;
    voices[slot].note      = note;
    voices[slot].baseInc   = NOTE_INC[note - BASE_MIDI];
    if (!reusingSame) {
      voices[slot].phase   = 0;
      voices[slot].envQ15  = 256;
    }
    voices[slot].age       = ++voiceCounter;
  } else {
    for (uint8_t i = 0; i < MAX_VOICES; i++) {
      if (voices[i].active && voices[i].gate && voices[i].note == note) {
        voices[i].gate = false;
      }
    }
  }
}

void setup1() {
  for (uint16_t i = 0; i < 256; i++) {
    SIN_LUT[i] = (int16_t)(sinf((float)i * 6.2831853f / 256.0f) * 32767.0f);
  }
  for (uint8_t i = 0; i < NUM_KEYS; i++) {
    double freq = 440.0 * pow(2.0, ((double)(BASE_MIDI + i) - 69.0) / 12.0);
    NOTE_INC[i] = (uint32_t)((freq * 4294967296.0) / (double)SAMPLE_RATE);
  }

  lfoInc = (uint32_t)((5.5 * 4294967296.0) / (double)SAMPLE_RATE);
  clearAllVoices();

  PianoVoice::begin(SAMPLE_RATE);
  pianoRoom.begin();
  PrisonerVoice::begin(SAMPLE_RATE, BASE_MIDI, NOTE_INC, NUM_KEYS);
  // v2.6 defaults, set explicitly per PRISONER-V26-INTEGRATION.md:
  prisonerVoice.setPolyphony(true);       // newest key leads; earlier held keys are harmony
  prisonerVoice.setTopKeyD6(true);        // physical C6 key (84) plays D6 (86)
  prisonerVoice.setOutputGainQ15(4096);   // new header default (1/8 of v2)
  prisonerVoice.setLoopMode(PrisonerVoice::LoopMode::Instrument); // lower mono-speaker bed
  prisonerVoice.setLoopLevelQ15(32767);   // full bed level (was 0/off under v2.5.1)

  i2s.setBCLK(PIN_I2S_BCLK); // LRC automatically on GP27
  i2s.setDATA(PIN_I2S_DIN);
  i2s.setBitsPerSample(16);
  i2s.setBuffers(6, 128); // slack absorbs noteOn bursts (was 4x128, briefly 8x128)
  i2s.begin(SAMPLE_RATE);

  startChime(CHIME_BOOT);
}

void loop1() {
  while (g_qTail != g_qHead) {
    asm volatile("dmb" ::: "memory");
    uint8_t note = g_keyEventQueue[g_qTail];
    bool on      = g_keyEventOn[g_qTail];
    g_qTail = (g_qTail + 1) & (QUEUE_SIZE - 1);
    triggerVoice(note, on);
  }

  if (g_panicReq) {
    g_panicReq = false;
    clearAllVoices();
  }

  // Failsafe: if Core0 stalls (>2 s without a loop() beat, e.g. wedged
  // sensor recovery), silence all voices once instead of droning forever
  // on the last gated note. Re-arms when the beat resumes.
  {
    static uint32_t lastBeatSeen = 0xFFFFFFFF;
    static uint32_t lastBeatChangeMs = 0;
    static bool stallSilenced = false;
    uint32_t beat = g_core0Beat;
    if (beat != lastBeatSeen) {
      lastBeatSeen = beat;
      lastBeatChangeMs = millis();
      stallSilenced = false;
    } else if (!stallSilenced && (millis() - lastBeatChangeMs) > 2000) {
      stallSilenced = true;
      clearAllVoices();
    }
  }

  uint8_t chime = g_chimeReq;
  if (chime != CHIME_NONE) {
    g_chimeReq = CHIME_NONE;
    startChime(chime);
  }

  int32_t chimeSample = renderChimeSample();

  static uint8_t prevMode = MODE_ORGAN;
  uint8_t mode = g_mode;
  if (prevMode != mode && (prevMode == MODE_MEOW || mode == MODE_MEOW ||
                           prevMode == MODE_PIANO || mode == MODE_PIANO ||
                           prevMode == MODE_PRISONER || mode == MODE_PRISONER)) {
    clearAllVoices();
  }
  prevMode = mode;

  if (mode == MODE_MIDI_QUIET) {
    clearAllVoices();
    int16_t s = (int16_t)chimeSample;
    i2s.write16(s, s);
    return;
  }

  if (mode == MODE_MEOW) {
    int32_t mix = 0;
    for (uint8_t i = 0; i < MAX_VOICES; i++) {
      if (meowVoices[i].active) {
        mix += meowVoices[i].process() >> 3;
      }
    }
    lpState += ((mix - lpState) * 160) >> 8;
    int32_t out = lpState + chimeSample;
    if (out > 24000) out = 24000;
    if (out < -24000) out = -24000;
    int16_t sample = (int16_t)out;
    i2s.write16(sample, sample);
    return;
  }

  if (mode == MODE_PIANO) {
    // VL53L0X becomes the sustain pedal: hand close = dampers up.
    // Hysteresis so it does not chatter at the threshold.
    static bool sustain = false;
    uint16_t mod = g_modQ15;
    if (!sustain && mod > 19000) sustain = true;
    if (sustain && mod < 14000) sustain = false;
    PianoVoice::setSustainPedal(sustain);
    pianoRoom.setWetQ15(3600); // piano-dry (Prisoner mode raises this to 5200)

    int32_t mix = 0;
    for (uint8_t i = 0; i < MAX_VOICES; i++) {
      if (pianoVoices[i].active) mix += pianoVoices[i].process() >> 2;
    }
    int32_t out = pianoRoom.process(mix) + chimeSample;
    // Gentle knee above 18000 instead of a hard clip: dense chords (and
    // room buildup with the pedal down) otherwise slam the limiter.
    if (out > 18000) out = 18000 + ((out - 18000) >> 2);
    if (out < -18000) out = -18000 - ((-out - 18000) >> 2);
    if (out > 24000) out = 24000;
    if (out < -24000) out = -24000;
    int16_t sample = (int16_t)out;
    i2s.write16(sample, sample);
    return;
  }

  if (mode == MODE_PRISONER) {
    prisonerVoice.setHandQ15(g_modQ15);
    // Engine alone decides: it activates only with no keys held and
    // stays inhibited ~0.6 s after the final release.
    prisonerVoice.setFreeTheremin(true);
    pianoRoom.setWetQ15(5200);          // measured tail: dark, ~16% wet
    int32_t out = pianoRoom.process(prisonerVoice.process()) + chimeSample;
    if (out > 24000) out = 24000;
    if (out < -24000) out = -24000;
    int16_t sample = (int16_t)out;
    i2s.write16(sample, sample);
    return;
  }

  int32_t targetBend = (mode == MODE_THEREMIN_PITCH) ? (int32_t)g_bendQ16 : 65536;
  bendSmoothQ16 += (targetBend - bendSmoothQ16) >> 9;

  lfoPhase += lfoInc;
  int32_t modQ15 = (int32_t)g_modQ15;
  int32_t vibQ16 = 0;
  if (mode == MODE_THEREMIN_MOD && modQ15 > 0) {
    int32_t lfo = SIN_LUT[(uint8_t)(lfoPhase >> 24)];
    vibQ16 = ((lfo * modQ15) >> 15) >> 5;
  }

  int32_t pitchScaleQ16 = bendSmoothQ16 + vibQ16;
  int32_t mix = 0;

  for (uint8_t i = 0; i < MAX_VOICES; i++) {
    Voice &v = voices[i];
    if (!v.active) continue;

    // Envelope (Q15: 0..32767)
    if (v.gate) {
      if (mode == MODE_BELL) {
        if (v.attacking) {
          v.envQ15 += 1024;
          if (v.envQ15 >= 32000) {
            v.envQ15 = 32000;
            v.attacking = false;
          }
        } else {
          v.envQ15 -= (v.envQ15 >> 12) + 1;
          if (v.envQ15 < 0) v.envQ15 = 0;
        }
      } else {
        v.envQ15 += (32767 - v.envQ15) >> 6;
      }
    } else {
      v.envQ15 -= (v.envQ15 >> 10) + 1;
      if (v.envQ15 <= 0) {
        v.active = false;
        v.envQ15 = 0;
        continue;
      }
    }

    uint32_t inc = (uint32_t)(((uint64_t)v.baseInc * (uint32_t)pitchScaleQ16) >> 16);
    v.phase += inc;

    int32_t osc = 0;
    if (mode == MODE_ORGAN) {
      int32_t sq1 = (v.phase & 0x80000000u) ? 12000 : -12000;
      int32_t sq2 = (v.phase & 0x40000000u) ? 4500 : -4500;
      osc = sq1 + sq2;
    } else if (mode == MODE_SAW || mode == MODE_THEREMIN_MOD) {
      osc = (int32_t)(v.phase >> 17) - 16384;
    } else if (mode == MODE_BELL) {
      int32_t modOsc = SIN_LUT[(uint8_t)((v.phase * 3) >> 24)];
      uint8_t carIdx = (uint8_t)((v.phase >> 24) + ((modOsc * v.envQ15) >> 24));
      osc = SIN_LUT[carIdx] >> 1;
    } else if (mode == MODE_THEREMIN_PITCH) {
      uint8_t idx = (uint8_t)(v.phase >> 24);
      osc = (SIN_LUT[idx] >> 1) + (SIN_LUT[(uint8_t)(idx << 1)] >> 3);
    }

    mix += ((osc * v.envQ15) >> 15) >> 3;
  }

  int32_t cutoffQ8 = (mode == MODE_THEREMIN_MOD) ? (22 + ((modQ15 * 180) >> 15)) : 96;
  lpState += ((mix - lpState) * cutoffQ8) >> 8;

  int32_t out = lpState + chimeSample;
  if (out > 24000) out = 24000;
  if (out < -24000) out = -24000;

  int16_t sample = (int16_t)out;
  i2s.write16(sample, sample);
}