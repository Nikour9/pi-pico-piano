// ============================================================================
// PrisonerVoice.h v2.5.1 — Owlks / Prisoner instrument for RP2040
// v2.1: hardware gain-staging fix. v2 sustained RMS ~8800 (hand close)
// vs 2764 for the reference recording: ~10 dB too hot into a small
// speaker, which distorted even though digital clamp rarely engaged.
// v2.2: output 1/4 of v2 (still a bit loud at 1/3 on hardware).
// v2.3: output 3/16 of v2 (still a bit loud at 1/4 on hardware).
// v2.4: half of v2.3 output amplitude (3/32 of v2, -6.0 dB from v2.3).
// v2.5: demo-fidelity fixes at the same v2.4 output level. LFO phase
// increments now match the 16-sample control rate (vibrato was 0.49 Hz,
// not 7.9 Hz); phrase re-attacks are hard again; attack transient is
// restored; keyed expression is normalised to the playable hand range
// and decoupled from the measured timbre; loop bed persists in gaps;
// pitch extrapolation reaches D6 for anchored-theremin bends.
// v2.5.1: loop-bed gap floor lowered to 25% and held for 4 s, then
// faded with tau ~2 s. On the mono MT-68 speaker the v2.5 50% gap
// floor read as a low synth hum for roughly 10 s after a key.
// Free theremin is now anchored to the last keyed note: the hand
// position at key release is neutral pitch, closer bends up and
// farther bends down, +/-12 semitones by default. No scale snap,
// so the base note is exactly the last key played.
// Reverse-engineered from the Prisoner solo stem (41.8 s reference MP3),
// not from theremin folklore. Measured properties of the reference:
//   * Low register (G4-C5): sine + STRONG octave layer, H2/H1 = -4..-6 dB,
//     H3 only -33..-40 dB, H4 -43..-50 dB. Not a saw, not a triangle.
//   * High register (D5 up): almost pure sine. The octave layer switches
//     off between C5 and D5 (H2 falls >16 dB within about a semitone).
//   * Vibrato ~7.9 Hz (sideband spacing), depth ~21-30 cents peak,
//     present almost immediately, plus slow pitch drift of +/-10-20 cents.
//   * Phrase attacks are HARD: full level within ~10 ms with a +2..4 dB
//     overshoot decaying over 20-40 ms. Legato changes dip <1.5 dB.
//   * Held notes decay -2..-4 dB over 1-2.5 s. Releases fall fast
//     (tau ~80 ms) into a low slow tail at -18..-23 dB.
//   * Underneath is a guitar-loop bed: persistent 248.5 / 287.8 / 335.6 Hz
//     tones (B3/D4/E4-ish) plus their octaves, amplitude undulating with
//     a ~5.23 s period, only ~5.5 dB below the melody in phrase gaps.
//   * Almost no energy above 2 kHz, no audible bow/breath noise.
// Composer Andrew Prahlow: Moog + haunted slide guitar + guitar loop.
// Interface mirrors MeowAltVoice / PianoVoice. Monophonic, legato.
//   Keys = pitch + gate. VL53L0X hand = expression: closer hand swells
//   volume, deepens vibrato, and lengthens glide (75 ms -> 300 ms) so the
//   slow E5->D5 slide is playable. No keys = free theremin anchored
//   to the last keyed note (see v2.2 note above).
// Fixed-point audio path; float only in begin().
// ============================================================================
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

class PrisonerVoice {
public:
  bool    active   = false;
  bool    gate     = false;
  uint8_t midiNote = 0;

  static void begin(uint32_t sampleRate, uint8_t baseMidi,
                    const uint32_t *noteIncs, uint8_t numKeys) {
    sampleRate_ = sampleRate;
    baseMidi_ = baseMidi;
    numKeys_ = (numKeys > 49) ? 49 : numKeys;
    for (uint8_t i = 0; i < numKeys_; i++) noteInc_[i] = noteIncs[i];
    for (int i = 0; i < 1024; i++) {
      sineLut_[i] = (int16_t)(sinf((float)i * 6.28318530718f / 1024.0f) * 32767.0f);
    }
    for (int i = 0; i < 256; i++) {
      semitoneFrac_[i] = (uint32_t)(powf(2.0f, (float)i / 3072.0f) * 65536.0f);
    }
    // Guitar-loop bed frequencies measured in phrase gaps.
    static const float loopFreq[6] = {248.5f, 287.8f, 335.6f, 496.6f, 575.9f, 671.4f};
    for (int i = 0; i < 6; i++) {
      loopInc_[i] = (uint32_t)((double)loopFreq[i] * 4294967296.0 / (double)sampleRate);
    }
  }

  void noteOn(uint8_t note) {
    // A press after all keys were released is a phrase attack, even if
    // the release tail is still active. A press while another key is
    // held (including last-note fallback) remains legato.
    bool phraseAttack = !gate;
    bool wasActive = active;
    midiNote = note;
    lastKeyNote_ = note;
    hasLastKey_ = true;
    loopArmed_ = true;
    loopIdleBlocks_ = 0;
    freeActive_ = false;
    freeAnchorValid_ = false;   // recaptured at next key release
    gate = true;
    targetPitchQ16_ = (int32_t)note << 16;
    if (!wasActive || phraseAttack) {
      active = true;
      // Attacks land on pitch, often a touch sharp, then settle.
      currentPitchQ16_ = targetPitchQ16_ + 786;    // +12 cents
      if (!wasActive) envQ15_ = 0;
      else if (envQ15_ > 6000) envQ15_ = 6000;     // replace tail, no click blast
      transientQ15_ = 7200;                        // +22% overshoot, ~30 ms
      sustainQ15_ = 32767;
      vibratoOnsetQ15_ = 13107;                    // vibrato already 40% there
      if (!wasActive) {
        phase_ = 0; octavePhase_ = 0; detunePhase_ = 0;
        lp1_ = 0; lp2_ = 0;
      }
    } else {
      envQ15_ = (envQ15_ * 30146) >> 15;           // legato dip to 92%
      if (sustainQ15_ < 29000) sustainQ15_ = 29000;
    }
  }

  void noteOff() {
    if (gate) {
      // Anchor the free theremin to this note and to wherever the
      // hand is right now: that hand position becomes neutral pitch.
      // Neutral is clamped to the theremin activation threshold, so
      // releasing with hand absent means the base note sounds as the
      // hand first crosses the threshold, then bends up from there.
      freeBasePitchQ16_ = (int32_t)lastKeyNote_ << 16;
      freeNeutralHandQ15_ = handSmoothQ15_;
      if (freeNeutralHandQ15_ < 10000) freeNeutralHandQ15_ = 10000;
      if (freeNeutralHandQ15_ > 32767) freeNeutralHandQ15_ = 32767;
      freeAnchorValid_ = true;
    }
    gate = false;
  }
  void allOff() {
    gate = false; active = false; envQ15_ = 0; loopEnvQ15_ = 0;
    loopArmed_ = false;
    loopIdleBlocks_ = 0;
    freeActive_ = false; freeAnchorValid_ = false;
    // lastKeyNote_ is kept: re-entering the mode still remembers it.
  }

  void setHandQ15(uint16_t norm) { handQ15_ = norm; }
  void setFreeTheremin(bool enabled) { freeEnabled_ = enabled; }
  // Output gain. Default 3072 = 3/32 of v2 level (see header note).
  // 6144 = v2.3, 8192 = v2.2, 10923 = v2.1, 32767 = v2.
  void setOutputGainQ15(uint16_t gain) { outputGainQ15_ = gain; }
  // Free-theremin bend range each way from the last keyed note.
  void setFreeThereminRangeSemitones(uint8_t semis) {
    if (semis > 24) semis = 24;
    freeRangeQ16_ = (int32_t)semis << 16;
  }
  // Guitar-loop bed level, 0 = off. Default full (as measured).
  void setLoopLevelQ15(uint16_t level) { loopLevelQ15_ = level; }

  int32_t process() {
    if (++blockCounter_ >= 16) {
      blockCounter_ = 0;
      updateControl();
    }
    if (!active && loopEnvQ15_ < 100) return 0;

    int32_t sum = 0;
    if (active) {
      phase_ += inc_;
      // Octave layer: +3.4 cents, only ~1/3 of the fundamental's vibrato
      // (its energy stays concentrated in the reference spectrum).
      octavePhase_ += (incBase_ << 1) + (incBase_ >> 8) +
                      (uint32_t)((((int32_t)inc_ - (int32_t)incBase_) * 2) / 3);
      detunePhase_ += inc_ - (inc_ >> 8);          // faint second layer, -3.4c
      sum += (sineAt(phase_)          * ampFund_)   >> 15;
      sum += (sineAt(octavePhase_)    * ampOctave_) >> 15;
      sum += (sineAt(phase_ * 3u)     * ampH3_)     >> 15;
      sum += (sineAt(phase_ * 4u)     * ampH4_)     >> 15;
      sum += (sineAt(detunePhase_)    * 800)        >> 15;
      if (noiseGain_ > 20) {
        noiseState_ ^= noiseState_ << 13;
        noiseState_ ^= noiseState_ >> 17;
        noiseState_ ^= noiseState_ << 5;
        int32_t white = (int32_t)(noiseState_ >> 16) - 32768;
        noiseLp_ += (white - noiseLp_) >> 5;
        sum += (noiseLp_ * noiseGain_) >> 15;
      }
      // No saturation: the reference has almost no H3/H5 to explain.
      lp1_ += ((sum - lp1_) * filterAlphaQ15_) >> 15;
      lp2_ += ((lp1_ - lp2_) * filterAlphaQ15_) >> 15;
      int32_t gain = envQ15_ + ((envQ15_ * transientQ15_) >> 15);
      sum = (lp2_ * gain) >> 15;
      sum = (sum * sustainQ15_) >> 15;
    }

    // Guitar-loop bed: six measured tones, slow 5.23 s undulation.
    if (loopEnvQ15_ > 60) {
      static const int32_t loopAmp[6] = {4800, 4400, 2700, 1900, 1250, 900};
      int32_t loop = 0;
      for (int i = 0; i < 6; i++) {
        loopPhase_[i] += loopInc_[i];
        int32_t am = 26870 + ((sineAt(loopLfoPhase_ + (uint32_t)i * 715827882u) * 5900) >> 15);
        int32_t a = (loopAmp[i] * am) >> 15;
        loop += (sineAt(loopPhase_[i]) * a) >> 15;
      }
      sum += (loop * loopEnvQ15_) >> 15;
    }
    int32_t out = (sum * 3) >> 2;
    return (out * outputGainQ15_) >> 15;
  }

private:
  int32_t  currentPitchQ16_ = 69 << 16;
  int32_t  targetPitchQ16_  = 69 << 16;
  uint32_t inc_ = 0;
  uint32_t incBase_ = 0;   // pitch without vibrato, for octave layer
  uint32_t phase_ = 0, octavePhase_ = 0, detunePhase_ = 0;
  uint32_t vibratoPhase_ = 0, driftPhase_ = 0, drift2Phase_ = 0, loopLfoPhase_ = 0;
  uint32_t loopPhase_[6] = {0, 0, 0, 0, 0, 0};
  int32_t  vibratoOnsetQ15_ = 0;
  int32_t  envQ15_ = 0, transientQ15_ = 0, sustainQ15_ = 32767;
  int32_t  loopEnvQ15_ = 0;
  bool     loopArmed_ = false;
  int32_t  loopIdleBlocks_ = 0;
  uint16_t loopLevelQ15_ = 32767;
  uint16_t outputGainQ15_ = 3072;    // 3/32 of v2: half of v2.3
  int32_t  ampFund_ = 15500, ampOctave_ = 8000, ampH3_ = 250, ampH4_ = 80;
  int32_t  lp1_ = 0, lp2_ = 0;
  int32_t  filterAlphaQ15_ = 15000;
  uint16_t handQ15_ = 0;
  int32_t  handSmoothQ15_ = 0;
  bool     freeEnabled_ = false;
  bool     freeActive_ = false;
  int16_t  freeInhibit_ = 0;
  uint8_t  lastKeyNote_ = 69;        // A4 until a key is played
  bool     hasLastKey_ = false;
  bool     freeAnchorValid_ = false;
  int32_t  freeBasePitchQ16_ = 69 << 16;
  int32_t  freeNeutralHandQ15_ = 10000;
  int32_t  freeRangeQ16_ = 12 << 16;
  uint8_t  blockCounter_ = 0;
  uint32_t noiseState_ = 0x2545F491u;
  int32_t  noiseLp_ = 0;
  int32_t  noiseGain_ = 0;

  static inline uint32_t sampleRate_ = 44100;
  static inline uint8_t  baseMidi_ = 36;
  static inline uint8_t  numKeys_ = 49;
  static inline uint32_t noteInc_[49];
  static inline uint32_t semitoneFrac_[256];
  static inline uint32_t loopInc_[6];
  static inline int16_t  sineLut_[1024];

  static int32_t sineAt(uint32_t phase) {
    uint32_t idx = phase >> 22;
    uint32_t frac = (phase >> 14) & 0xFF;
    int32_t s0 = sineLut_[idx];
    int32_t s1 = sineLut_[(idx + 1) & 1023];
    return s0 + (((s1 - s0) * (int32_t)frac) >> 8);
  }

  uint32_t pitchToInc(int32_t pitchQ16) const {
    int32_t note = pitchQ16 >> 16;
    int32_t topNote = (int32_t)baseMidi_ + numKeys_ - 1;
    int32_t idx = note - baseMidi_;
    if (idx < 0) idx = 0;
    if (idx > numKeys_ - 1) idx = numKeys_ - 1;
    uint32_t frac = (uint32_t)(pitchQ16 >> 8) & 0xFF;
    uint64_t inc = ((uint64_t)noteInc_[idx] * semitoneFrac_[frac]) >> 16;
    // Extrapolate beyond the keybed so anchored bends can reach D6
    // (two semitones above the C6 top key) instead of clamping to C6.
    while (note > topNote) { inc = (inc * 69433u) >> 16; note--; }
    while (note < baseMidi_) { inc = (inc * 61858u) >> 16; note++; }
    return (uint32_t)inc;
  }

  static int32_t nearestElegyNoteQ16(int32_t pitchQ16) {
    static const int8_t scale[7] = {9, 11, 0, 2, 4, 5, 7};  // A natural minor
    int32_t note = (pitchQ16 + 32768) >> 16;
    int32_t best = note, bestDist = 100;
    for (int32_t cand = note - 2; cand <= note + 2; cand++) {
      int32_t pc = ((cand % 12) + 12) % 12;
      for (int i = 0; i < 7; i++) {
        if (pc == scale[i]) {
          int32_t dist = cand > note ? cand - note : note - cand;
          if (dist < bestDist) { bestDist = dist; best = cand; }
        }
      }
    }
    return best << 16;
  }

  // Measured octave-layer ratio (Q15) vs pitch: strong below C5,
  // cliff between C5 and D5, near-sine above.
  static int32_t octaveRatioQ15(int32_t pitchQ16) {
    static const int16_t pts[11][2] = {
      {36, 21500}, {60, 22000}, {67, 22000}, {69, 21500}, {71, 16500},
      {72, 17500}, {73, 6000},  {74, 2100},  {76, 2850},  {79, 800},
      {84, 1100}
    };
    int32_t note = pitchQ16 >> 16;
    if (note <= pts[0][0]) return pts[0][1];
    for (int i = 1; i < 11; i++) {
      if (note < pts[i][0]) {
        int32_t span = pts[i][0] - pts[i - 1][0];
        int32_t fracQ16 = pitchQ16 - ((int32_t)pts[i - 1][0] << 16);
        int32_t totalQ16 = span << 16;
        return pts[i - 1][1] +
               (int32_t)(((int64_t)(pts[i][1] - pts[i - 1][1]) * fracQ16) / totalQ16);
      }
    }
    return pts[10][1];
  }

  void updateControl() {
    handSmoothQ15_ += ((int32_t)handQ15_ - handSmoothQ15_) >> 5;
    int32_t hand = handSmoothQ15_;
    // Keyed expression normalised to the playable sensor range.
    // With the sketch's 60..420 mm map, hand 8000 is about 332 mm and
    // 26000 is about 135 mm. Raw hand still drives theremin pitch.
    int32_t expr;
    if (hand <= 8000) expr = 0;
    else if (hand >= 26000) expr = 32767;
    else expr = (int32_t)(((int64_t)(hand - 8000) * 32767) / 18000);

    int32_t gainTarget;
    bool sounding;
    if (gate) {
      freeActive_ = false;
      freeInhibit_ = 1650;   // ~0.6 s before free theremin may take over
      sounding = true;
      gainTarget = 23593 + ((expr * 6554) >> 15);    // 72% .. 92%
    } else if (freeEnabled_ && freeInhibit_ == 0 &&
               (hand > 10000 || (freeActive_ && hand > 2500))) {
      // Hysteresis: starts at hand 10000 (~310 mm), keeps sounding
      // down to 2500 (~393 mm) so downward bends can fade out.
      if (!freeAnchorValid_) {
        freeBasePitchQ16_ = (int32_t)lastKeyNote_ << 16;
        freeNeutralHandQ15_ = 10000;
        freeAnchorValid_ = true;
      }
      if (!freeActive_) {
        freeActive_ = true;
        if (!active) {
          active = true;
          envQ15_ = 0;
          transientQ15_ = 0;
          sustainQ15_ = 32767;
          vibratoOnsetQ15_ = 13107;
          currentPitchQ16_ = freeBasePitchQ16_;
        }
        // If the release tail is still sounding, keep its envelope
        // and pitch: the theremin continues the keyed note instead
        // of retriggering it.
      }
      sounding = true;
      // Bend around the last keyed note. Hand at the neutral
      // position (where it was at key release) = base note exactly.
      // Closest hand = +range, hand fully away = -range. The two
      // sides are scaled separately so both extremes are reachable
      // wherever neutral was captured.
      int32_t delta = hand - freeNeutralHandQ15_;
      int32_t bendQ16;
      if (delta >= 0) {
        int32_t denom = 32767 - freeNeutralHandQ15_;
        if (denom < 1) denom = 1;
        bendQ16 = (int32_t)(((int64_t)delta * freeRangeQ16_) / denom);
      } else {
        int32_t denom = freeNeutralHandQ15_;
        if (denom < 1) denom = 1;
        bendQ16 = (int32_t)(((int64_t)delta * freeRangeQ16_) / denom);
      }
      targetPitchQ16_ = freeBasePitchQ16_ + bendQ16;
      int32_t minPitch = (int32_t)baseMidi_ << 16;
      int32_t maxPitch = (int32_t)(baseMidi_ + numKeys_ + 1) << 16;  // D6 cap
      if (targetPitchQ16_ < minPitch) targetPitchQ16_ = minPitch;
      if (targetPitchQ16_ > maxPitch) targetPitchQ16_ = maxPitch;
      // Softer than keyed playing, fades as the hand withdraws.
      gainTarget = 4000 + (int32_t)(((int64_t)(hand - 2500) * 18000) / 30267);
      if (gainTarget < 0) gainTarget = 0;
      if (gainTarget > 22000) gainTarget = 22000;
    } else {
      freeActive_ = false;
      if (freeInhibit_ > 0) freeInhibit_--;
      sounding = false;
      gainTarget = 0;
    }

    // Glide: hand closer = slower slide. 75 ms (absent) .. 300 ms (close).
    int32_t diff = targetPitchQ16_ - currentPitchQ16_;
    int32_t glideCoeff;
    if (freeActive_) {
      glideCoeff = 198;                              // tau ~60 ms
    } else {
      int32_t tauMs = 60 + ((expr * 240) >> 15);     // 60 .. 300 ms
      glideCoeff = 11890 / tauMs;                    // per-block Q15 coeff
    }
    currentPitchQ16_ += (int32_t)(((int64_t)diff * glideCoeff) >> 15);

    // Vibrato 7.9 Hz, depth 18..34 cents, fast onset; plus slow drift.
    // updateControl() runs every 16 samples, so these increments are
    // 16x the per-sample values. (v2.4 omitted the 16x: vibrato ran
    // at 0.49 Hz and the loop undulation period was 84 s.)
    vibratoPhase_ += 12304000u;                      // 7.9 Hz at 44.1 kHz
    driftPhase_   += 171200u;                        // 0.11 Hz
    drift2Phase_  += 67200u;                         // 0.043 Hz
    loopLfoPhase_ += 297600u;                        // 0.191 Hz = 5.23 s loop
    if (sounding && vibratoOnsetQ15_ < 32767) {
      vibratoOnsetQ15_ += 99;                        // full in ~120 ms
      if (vibratoOnsetQ15_ > 32767) vibratoOnsetQ15_ = 32767;
    }
    int32_t depthCents = 21 + ((expr * 9) >> 15);    // measured 21..30 cents
    int32_t vibCents = (sineAt(vibratoPhase_) * depthCents) >> 15;
    vibCents = (vibCents * vibratoOnsetQ15_) >> 15;
    int32_t driftCents = ((sineAt(driftPhase_) * 11) >> 15) +
                         ((sineAt(drift2Phase_) * 6) >> 15);
    int32_t pitchQ16 = currentPitchQ16_ + (vibCents + driftCents) * 655;
    inc_ = pitchToInc(pitchQ16);
    incBase_ = pitchToInc(currentPitchQ16_ + driftCents * 655);

    // Envelope: hard keyed attack, slow theremin swell, two-stage
    // release, sustain decay, transient.
    if (gainTarget > envQ15_) {
      int32_t attackCoeff = freeActive_ ? 120 : 2838;  // tau ~100 ms / 4 ms
      envQ15_ += (int32_t)(((int64_t)(gainTarget - envQ15_) * attackCoeff) >> 15);
    } else {
      int32_t coeff = (envQ15_ > 3000) ? 148 : 18;  // tau 80 ms, then 650 ms tail
      envQ15_ += (int32_t)(((int64_t)(gainTarget - envQ15_) * coeff) >> 15);
    }
    transientQ15_ -= transientQ15_ >> 6;             // ~23 ms decay
    if (sounding) {
      sustainQ15_ += (int32_t)(((int64_t)(23593 - sustainQ15_) * 8) >> 15); // ->72%, tau 1.5 s
    }
    if (!sounding && envQ15_ < 100) { active = false; envQ15_ = 0; }

    // Loop bed persists through phrase gaps, as in the reference.
    // While sounding it sits at 75..100% by expression. In gaps it
    // settles to a 25% floor for 4 s, then fades to silence so it
    // does not read as a constant low hum on the mono speaker. It is
    // armed by the first key press and cleared by allOff()/mode exit.
    if (sounding) loopIdleBlocks_ = 0;
    else if (loopIdleBlocks_ < 30000) loopIdleBlocks_++;
    int32_t loopTarget = 0;
    if (loopArmed_ && (sounding || loopIdleBlocks_ < 11025)) {
      int32_t loopScale = sounding ? (24576 + ((expr * 8191) >> 15)) : 8192;
      loopTarget = (int32_t)(((int64_t)loopLevelQ15_ * loopScale) >> 15);
    }
    int32_t loopCoeff = (loopTarget > loopEnvQ15_) ? 30 : 6;
    int32_t loopDiff = loopTarget - loopEnvQ15_;
    int64_t loopStep = (int64_t)loopDiff * loopCoeff;
    loopStep += (loopStep >= 0) ? 16384 : -16384;  // avoid fixed-point stall
    loopEnvQ15_ += (int32_t)(loopStep >> 15);

    // Harmonic amps from measured register curve.
    int32_t ratio = octaveRatioQ15(currentPitchQ16_);
    ratio = (ratio * (31457 + ((expr * 2621) >> 15))) >> 15;  // expr: 96%..104%
    ampOctave_ = (ampFund_ * ratio) >> 15;
    int32_t note = currentPitchQ16_ >> 16;
    ampH3_ = (note < 73) ? 280 : (note < 79) ? 150 : 40;
    ampH4_ = (note < 73) ? 90 : (note < 79) ? 50 : 15;
    filterAlphaQ15_ = 15000 + ((expr * 4000) >> 15); // mostly transparent

    // Noise: reference has essentially none. Keep a whisper for slide feel.
    int32_t slideSpeed = diff < 0 ? -diff : diff;
    int32_t noise = 60 + (slideSpeed >> 11);
    if (noise > 300) noise = 300;
    noiseGain_ = sounding ? noise : 0;
  }
};
