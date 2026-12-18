// ============================================================================
// PianoVoice.h — Modal/additive upright & electric-grand piano for RP2040
// Target: intimate, close, slightly honky upright / Yamaha CP-60 family piano
//         (LCD Soundsystem, "New York, I Love You but You're Bringing Me Down")
// Design: decaying inharmonic partials + detuned unison strings + hammer noise
//         + damper release + optional ToF sustain pedal. Fixed-point audio
//         path; float is used only in begin()/noteOn(), never per-sample.
// Interface mirrors MeowAltVoice: active / gate / midiNote / noteOn /
// noteOff / process(). One process() call = one mono sample at SAMPLE_RATE.
// ============================================================================
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

class PianoVoice {
public:
  bool    active   = false;
  bool    gate     = false;
  uint8_t midiNote = 0;

  // Call once from setup1() before any noteOn().
  static void begin(uint32_t sampleRate) {
    sampleRate_ = sampleRate;
    for (int i = 0; i < 1024; i++) {
      sineLut_[i] = (int16_t)(sinf((float)i * 6.28318530718f / 1024.0f) * 32767.0f);
    }
    sustainPedal_ = false;
  }

  // Global sustain pedal (e.g. VL53L0X hand height, or MIDI CC64 later).
  static void setSustainPedal(bool down) { sustainPedal_ = down; }
  static bool sustainPedal() { return sustainPedal_; }

  // baseInc is the fundamental phase increment, i.e. NOTE_INC[note-BASE_MIDI]
  // from the main sketch. velocity 1..127 (keybed is fixed; fake it from ToF).
  // partialCap > 0 clamps the partial count (sketch passes 6-8 when many
  // voices are already active, to stay inside the 44.1 kHz CPU budget).
  void noteOn(uint8_t note, uint32_t baseInc, uint8_t velocity = 92, int partialCap = 0) {
    midiNote = note;
    gate = true;
    active = true;
    oscCount_ = 0;
    blockCounter_ = 0;
    voiceGainQ15_ = 0;          // 3 ms attack ramp, avoids clicks
    damperGainQ15_ = 32767;

    const float sr = (float)sampleRate_;
    const float f0 = (float)baseInc * sr / 4294967296.0f;
    const float bright = (float)velocity / 127.0f;      // 92 -> 0.72

    // Inharmonicity: short upright/CP strings stretch partials sharp.
    // B ~0.0013 at F2, ~0.00035 at C4, ~0.00007 at C6.
    float ratio = 261.63f / f0;
    float B = 0.00035f * powf(ratio, 1.2f);
    if (B > 0.0022f) B = 0.0022f;

    // Partial count by register; cull anything above ~9.5 kHz (mono speaker).
    int maxPartial = (f0 < 110.0f) ? 13 : (f0 < 220.0f) ? 11 :
                     (f0 < 440.0f) ? 10 : (f0 < 880.0f) ? 8 : 7;
    if (partialCap > 0 && maxPartial > partialCap) maxPartial = partialCap;

    // Fundamental T60 (extrapolated -60 dB time, not audible ring time):
    // ~18 s in the bass, ~10 s at C4, ~5 s at C6. The fast/slow split
    // below turns this into the familiar prompt-decay + long tail.
    float t60Fund = 16.0f * powf(110.0f / f0, 0.50f);
    if (t60Fund > 20.0f) t60Fund = 20.0f;
    if (t60Fund < 4.0f) t60Fund = 4.0f;

    // Amplitude rolloff exponent: softer strike = steeper rolloff = darker.
    const float p = 1.58f - 0.48f * bright;             // vel 92 -> p=1.23

    // Unison detune in cents: honkier in the bass, calmer in the treble.
    const float detuneCents = (f0 < 220.0f) ? 4.0f : (f0 < 440.0f) ? 3.0f : 2.0f;
    const float detuneFactor = powf(2.0f, detuneCents / 1200.0f);

    for (int n = 1; n <= maxPartial && oscCount_ < MAX_OSC; n++) {
      float fn = f0 * (float)n * sqrtf(1.0f + B * (float)(n * n));
      if (fn > 9500.0f) break;

      // Hammer striking point ~1/8 of string length suppresses partial 8.
      float strike = 0.30f + 0.70f * fabsf(sinf(3.14159265f * (float)n * 0.125f));
      float amp = 9000.0f / powf((float)n, p) * strike;
      if (n == 1 && f0 < 100.0f) amp *= 0.65f;  // small speaker: save headroom
      if (n == 2 && f0 < 100.0f) amp *= 1.15f;  // missing-fundamental illusion
      amp *= 0.55f + 0.45f * bright;

      float t60 = t60Fund / (1.0f + 0.70f * (float)(n - 1));
      addOsc(fn, amp, t60, note, n, 0);

      // Detuned second string for the first 3 partials: this beating is
      // most of the "upright chorus" character. No modulated-delay chorus.
      if (n <= 3 && oscCount_ < MAX_OSC) {
        addOsc(fn * detuneFactor, amp * 0.42f, t60 * 0.92f, note, n, 1);
      }
    }

    // Hammer thump: subtle felt noise, well under the strings.
    // (v1 was ~13 dB too loud and too bright; this is the fix.)
    noiseState_ = 0x9E3779B9u ^ ((uint32_t)note * 2654435761u);
    if (noiseState_ == 0) noiseState_ = 1;
    noiseLp_ = 0;
    noiseEnv_ = (int32_t)(1800.0f + 3200.0f * bright);
  }

  void noteOff() {
    gate = false;
    // Small damper/key thump on release (kept quiet if pedal is down).
    if (!sustainPedal_ && noiseEnv_ < 900) noiseEnv_ = 900;
  }

  // One mono sample. Peak per note is roughly +/-12000; sum voices with >>2.
  int32_t process() {
    if (!active) return 0;

    if (++blockCounter_ >= 16) {          // envelope updates at sr/16
      blockCounter_ = 0;
      int32_t ampSum = 0;
      for (uint8_t i = 0; i < oscCount_; i++) {
        Osc &o = osc_[i];
        // 64-bit multiply: Q8 amps (~1.3M) x decay (~32748) overflow int32.
        o.ampFast = (int32_t)(((int64_t)o.ampFast * o.decayFastQ15) >> 15);
        o.ampSlow = (int32_t)(((int64_t)o.ampSlow * o.decaySlowQ15) >> 15);
        ampSum += o.ampFast + o.ampSlow;
      }
      noiseEnv_ = (noiseEnv_ * 32030) >> 15;   // ~16 ms hammer decay
      if (!gate && !sustainPedal_) {
        // Damper: silence in roughly 150-300 ms.
        damperGainQ15_ = (damperGainQ15_ * 32570) >> 15;
        if (damperGainQ15_ < 180) { active = false; return 0; }
      }
      if (ampSum < (26 << 8) && noiseEnv_ < 60) { active = false; return 0; } // ampSum is Q8
    }

    if (voiceGainQ15_ < 32767) {
      voiceGainQ15_ += 256;               // ~2.9 ms ramp at 44.1 kHz
      if (voiceGainQ15_ > 32767) voiceGainQ15_ = 32767;
    }

    int32_t sum = 0;
    for (uint8_t i = 0; i < oscCount_; i++) {
      Osc &o = osc_[i];
      int32_t amp = (o.ampFast + o.ampSlow) >> 8; // Q8 -> plain amplitude
      if (amp < 48) continue;             // culled partial: saves CPU as note decays
      o.phase += o.inc;
      // Nearest-entry 1024-entry LUT (no interpolation): at up to ~16 osc
      // x 8 voices x 44.1 kHz the saved multiply/load matters on the M0+.
      sum += (sineLut_[o.phase >> 22] * amp) >> 15;
    }

    if (noiseEnv_ > 40) {
      noiseState_ ^= noiseState_ << 13;   // xorshift32 white noise
      noiseState_ ^= noiseState_ >> 17;
      noiseState_ ^= noiseState_ << 5;
      int32_t white = (int32_t)(noiseState_ >> 16) - 32768;
      noiseLp_ += (white - noiseLp_) >> 4;             // ~440 Hz one-pole, felt not hiss
      sum += (noiseLp_ * noiseEnv_) >> 15;
    }

    sum = (sum * voiceGainQ15_) >> 15;
    sum = (sum * damperGainQ15_) >> 15;
    return sum;
  }

private:
  static const uint8_t MAX_OSC = 20;
  struct Osc {
    uint32_t phase;
    uint32_t inc;
    int32_t  ampFast;       // prompt sound: decays ~3.5x faster (Q8)
    int32_t  ampSlow;       // aftersound: the long piano tail (Q8)
    uint16_t decayFastQ15;  // per 16-sample block
    uint16_t decaySlowQ15;
  };
  Osc      osc_[MAX_OSC];
  uint8_t  oscCount_ = 0;
  uint8_t  blockCounter_ = 0;
  int32_t  voiceGainQ15_ = 0;
  int32_t  damperGainQ15_ = 32767;
  uint32_t noiseState_ = 1;
  int32_t  noiseLp_ = 0;
  int32_t  noiseEnv_ = 0;

  static inline uint32_t sampleRate_ = 44100;
  static inline int16_t  sineLut_[1024];
  static inline bool     sustainPedal_ = false;

  void addOsc(float freq, float amp, float t60, uint8_t note, int n, int detuned) {
    if (oscCount_ >= MAX_OSC || amp < 8.0f) return;
    Osc &o = osc_[oscCount_++];
    o.inc = (uint32_t)((double)freq * 4294967296.0 / (double)sampleRate_);
    // Deterministic pseudo-random starting phase per partial/string.
    o.phase = (uint32_t)(note * 374761393u + (uint32_t)n * 668265263u +
                         (uint32_t)detuned * 2246822519u);
    // Amps stored Q8: plain-integer amps lose >=1 LSB/block under a
    // decay<1 multiplier, killing the slow tail in <1 s whatever T60 says.
    o.ampFast = (int32_t)(amp * 0.55f * 256.0f);
    o.ampSlow = (int32_t)(amp * 0.45f * 256.0f);
    o.decaySlowQ15 = decayCoeff(t60);
    o.decayFastQ15 = decayCoeff(t60 * 0.22f);
  }

  uint16_t decayCoeff(float t60Seconds) const {
    // Multiplier per 16-sample block for a T60 decay.
    float c = expf(-6.907755f * 16.0f / (t60Seconds * (float)sampleRate_));
    int32_t q = (int32_t)(c * 32767.0f);
    if (q > 32766) q = 32766;
    if (q < 0) q = 0;
    return (uint16_t)q;
  }
};

// ============================================================================
// PianoRoom — mono shortened Freeverb-style small room (public-domain tuning,
// reimplemented in fixed point). 8 damped combs -> 4 allpasses, lengths
// scaled ~0.72x so it reads as a room, not a hall. ~18 KB SRAM.
// ============================================================================
class PianoRoom {
public:
  void begin() { clear(); }
  void clear() {
    memset(combBuf_, 0, sizeof(combBuf_));
    memset(allpassBuf_, 0, sizeof(allpassBuf_));
    memset(combIdx_, 0, sizeof(combIdx_));
    memset(combLp_, 0, sizeof(combLp_));
    memset(allpassIdx_, 0, sizeof(allpassIdx_));
    wetLp_ = 0;
  }
  void setWetQ15(int32_t wet) { wetQ15_ = wet; }  // default 3600 ~= 11%

  int32_t process(int32_t dry) {
    int32_t input = dry >> 2;
    int32_t wet = 0;
    for (int i = 0; i < 8; i++) {
      int32_t delayed = combBuf_[combOffset_[i] + combIdx_[i]];
      combLp_[i] += ((delayed - combLp_[i]) * 11468) >> 15;  // damping 0.35
      int32_t fb = input + ((combLp_[i] * 28508) >> 15);     // feedback 0.87
      if (fb > 30000) fb = 30000;
      if (fb < -30000) fb = -30000;
      combBuf_[combOffset_[i] + combIdx_[i]] = (int16_t)fb;
      if (++combIdx_[i] >= combLen_[i]) combIdx_[i] = 0;
      wet += delayed;
    }
    wet >>= 3;
    for (int i = 0; i < 4; i++) {
      int32_t delayed = allpassBuf_[allpassOffset_[i] + allpassIdx_[i]];
      int32_t out = -wet + delayed;
      int32_t store = wet + (delayed >> 1);                  // g = 0.5
      if (store > 30000) store = 30000;
      if (store < -30000) store = -30000;
      allpassBuf_[allpassOffset_[i] + allpassIdx_[i]] = (int16_t)store;
      if (++allpassIdx_[i] >= allpassLen_[i]) allpassIdx_[i] = 0;
      wet = out;
    }
    // High-pass the wet path (~110 Hz) so the small speaker is not fed mud.
    wetLp_ += (wet - wetLp_) >> 6;
    int32_t wetHp = wet - wetLp_;
    return dry + ((wetHp * wetQ15_) >> 15);
  }

private:
  static inline const int16_t combLen_[8]       = {804, 855, 919, 976, 1024, 1074, 1121, 1164};
  static inline const int16_t combOffset_[8]    = {0, 804, 1659, 2578, 3554, 4578, 5652, 6773};
  static inline const int16_t allpassLen_[4]    = {400, 318, 245, 162};
  static inline const int16_t allpassOffset_[4] = {0, 400, 718, 963};
  int16_t combBuf_[7937];
  int16_t allpassBuf_[1125];
  int16_t combIdx_[8] = {0};
  int32_t combLp_[8] = {0};
  int16_t allpassIdx_[4] = {0};
  int32_t wetLp_ = 0;
  int32_t wetQ15_ = 3600;
};
