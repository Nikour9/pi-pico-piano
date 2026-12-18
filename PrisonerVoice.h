// ============================================================================
// PrisonerVoice.h v2.6 — polyphonic Owlks / Prisoner instrument for RP2040
//
// v2.6 changes from GitHub v2.5:
//   * True polyphony, hybrid style: newest key is the gliding lead;
//     earlier keys still held become harmony voices. Six keyed voices
//     maximum (1 lead + 5 harmony), so chords work without losing the
//     legato slide, last-note fallback, or anchored free theremin.
//   * Sequenced 5.23 s guitar-loop bed: 335.6 Hz early only, 287.8 Hz
//     enters after about 1.3 s, 248.5 Hz swells/dips, weak 396.5 Hz,
//     and much weaker octave partials.
//   * Loop modes: Instrument (default, lower bed for mono speaker),
//     Track (stem-faithful persistent bed), Off.
//   * Duration-based smooth glide; hand position controls glide rate
//     continuously, so moving closer during a slide slows it.
//   * Shorter phrase attack: +45% transient decaying in about 11 ms,
//     +30 cents pitch overshoot settling in about 18 ms.
//   * Phrase pitch offset/sag, vibrato depth 18..26 cents, vibrato AM.
//   * Harmonic corrections: B4/D5 octave lower; low H3 lower except C5.
//   * Default output gain 4096 (small increase from v2.5's 3072), with
//     chord compensation so stacked voices do not simply sum.
//   * Prisoner-only top-key remap enabled by default: physical C6 (84)
//     plays D6 (86). Call setTopKeyD6(false) for chromatic C6.
//
// Interface change: forward every physical key event:
//     if (on) prisonerVoice.noteOn(note);
//     else    prisonerVoice.noteOff(note);
// Do not maintain a monophonic stack or re-noteOn() the fallback key.
// Release the physical key (84), not midiNote (86 for the remapped top key).
// The old no-argument noteOff() remains as release-all compatibility.
//
// Note events are queued for the audio core. Use one producer core for
// noteOn/noteOff/allOff and call process() from the audio core.
// Fixed-point audio path; float only in begin(). Tuned for 44.1 kHz and
// a 16-sample control block.
// ============================================================================
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

class PrisonerVoice {
public:
  enum class LoopMode : uint8_t { Track = 0, Instrument = 1, Off = 2 };
  static constexpr int MAX_VOICES = 6;

  volatile bool active = false;
  volatile bool gate = false;
  volatile uint8_t midiNote = 0;

  static void begin(uint32_t sampleRate, uint8_t baseMidi,
                    const uint32_t *noteIncs, uint8_t numKeys) {
    if (!noteIncs || numKeys == 0) return;
    sampleRate_ = sampleRate ? sampleRate : 44100;
    baseMidi_ = baseMidi;
    numKeys_ = (numKeys > 49) ? 49 : numKeys;
    for (uint8_t i = 0; i < numKeys_; i++) noteInc_[i] = noteIncs[i];
    for (int i = 0; i < 1024; i++) {
      sineLut_[i] = (int16_t)(sinf((float)i * 6.28318530718f / 1024.0f) *
                              32767.0f);
    }
    for (int i = 0; i < 256; i++) {
      semitoneFrac_[i] =
          (uint32_t)(powf(2.0f, (float)i / 3072.0f) * 65536.0f);
    }
    // Integer cycles per 5.23 s loop: phase-coherent at the seam.
    static const float loopFreq[7] = {248.566f, 287.763f, 335.564f,
                                      396.558f, 496.558f, 575.908f,
                                      671.319f};
    for (int i = 0; i < 7; i++) {
      loopInc_[i] = (uint32_t)((double)loopFreq[i] * 4294967296.0 /
                               (double)sampleRate_);
    }
  }

  bool noteOn(uint8_t note) { return enqueue(0, note); }
  bool noteOff(uint8_t note) { return enqueue(1, note); }
  bool noteOff() { return enqueue(3, 0); }
  bool allOff() { return enqueue(2, 0); }
  // Drain events without rendering; call from audio core after allOff()
  // on mode exit if process() will stop being called.
  void serviceEvents() { drainEvents(); }

  void setHandQ15(uint16_t norm) {
    handQ15_ = norm > 32767 ? 32767 : norm;
  }
  void setFreeTheremin(bool enabled) { freeEnabled_ = enabled; }
  void setOutputGainQ15(uint16_t gain) {
    outputGainQ15_ = gain > 32767 ? 32767 : gain;
  }
  void setFreeThereminRangeSemitones(uint8_t semis) {
    if (semis > 24) semis = 24;
    freeRangeQ16_ = (int32_t)semis << 16;
  }
  void setLoopLevelQ15(uint16_t level) {
    loopLevelQ15_ = level > 32767 ? 32767 : level;
  }
  void setLoopMode(LoopMode mode) { loopMode_ = mode; }
  LoopMode loopMode() const { return loopMode_; }
  void setPolyphony(bool enabled) { polyphony_ = enabled; }
  bool polyphony() const { return polyphony_; }
  void setTopKeyD6(bool enabled) { topKeyD6_ = enabled; }
  bool topKeyD6() const { return topKeyD6_; }
  int heldCount() const { return heldCount_; }

  int32_t process() {
    drainEvents();
    if (++blockCounter_ >= 16) {
      blockCounter_ = 0;
      updateControl();
    }
    int32_t voiceSum = 0;
    for (int i = 0; i < MAX_VOICES; i++) {
      if (voices_[i].active) voiceSum += renderVoice(voices_[i], i == 0);
    }
    voiceSum = (int32_t)(((int64_t)voiceSum * chordCompQ15_) >> 15);

    int32_t loopSum = 0;
    if (loopMode_ != LoopMode::Off && loopEnvQ15_ > 60) {
      static const int32_t loopAmp[7] = {7000, 5000, 3600, 800,
                                         600,  350,  500};
      int32_t loop = 0;
      for (int i = 0; i < 7; i++) {
        loopPhase_[i] += loopInc_[i];
        int32_t a = (loopAmp[i] * loopGainQ15_[i]) >> 15;
        if (a) loop += (sineAt(loopPhase_[i]) * a) >> 15;
      }
      loopSum = (loop * loopEnvQ15_) >> 15;
    }
    int32_t out = ((voiceSum + loopSum) * 3) >> 2;
    return (int32_t)(((int64_t)out * outputGainQ15_) >> 15);
  }

private:
  struct Voice {
    bool active = false;
    bool gate = false;
    uint8_t key = 0;
    int32_t currentPitchQ16 = 69 << 16;
    int32_t targetPitchQ16 = 69 << 16;
    uint32_t inc = 0, incBase = 0;
    uint32_t phase = 0, octavePhase = 0, detunePhase = 0;
    int32_t envQ15 = 0, transientQ15 = 0, sustainQ15 = 32767;
    int32_t vibratoOnsetQ15 = 0, attackPitchQ16 = 0;
    int32_t phraseOffsetQ16 = 0, phraseOffsetTargetQ16 = 0;
    uint8_t fastAttackTicks = 0;
    int32_t ampOctave = 8000, ampH3 = 200, ampH4 = 80;
    int32_t lp1 = 0, lp2 = 0;
    int32_t gainNowQ15 = 0, gainStepQ15 = 0;
    int32_t gainScaleQ15 = 32767, gainScaleTargetQ15 = 32767;
    int32_t noiseLp = 0;
    uint32_t noiseState = 0x2545F491u;
    uint32_t ageTicks = 0;
  };
  struct Event { uint8_t type; uint8_t note; };

  Voice voices_[MAX_VOICES];
  uint8_t held_[49] = {0};
  volatile uint8_t heldCount_ = 0;
  int16_t leadKey_ = -1;
  uint8_t lastKeyNote_ = 69, lastPitchNote_ = 69;
  Event queue_[64];
  volatile uint8_t queueHead_ = 0, queueTail_ = 0;

  volatile uint16_t handQ15_ = 0;
  int32_t handSmoothQ15_ = 0, exprQ15_ = 0;
  volatile bool freeEnabled_ = false;
  bool freeActive_ = false;
  int16_t freeInhibit_ = 0;
  bool freeAnchorValid_ = false;
  int32_t freeBasePitchQ16_ = 69 << 16;
  int32_t freeNeutralHandQ15_ = 10000;
  volatile int32_t freeRangeQ16_ = 12 << 16;

  volatile bool polyphony_ = true;
  volatile bool topKeyD6_ = true;
  volatile uint16_t outputGainQ15_ = 4096;
  int32_t chordCompQ15_ = 32767;

  bool glideActive_ = false, glideSnap_ = false;
  int32_t glideStartQ16_ = 69 << 16, glideDeltaQ16_ = 0;
  int32_t glideM0Q16_ = 0;
  uint32_t glideUQ24_ = 0, glideStepQ24_ = 0;
  int32_t glideVelQ16PerTick_ = 0;

  uint32_t vibratoPhase_ = 0, driftPhase_ = 0, drift2Phase_ = 0;
  int32_t filterAlphaQ15_ = 15000, noiseGain_ = 0;
  uint8_t phraseCounter_ = 0;
  uint32_t tick_ = 0, lastNoteOnTick_ = 0;
  uint8_t blockCounter_ = 0;

  volatile LoopMode loopMode_ = LoopMode::Instrument;
  bool loopArmed_ = false;
  volatile uint16_t loopLevelQ15_ = 32767;
  int32_t loopEnvQ15_ = 0;
  uint32_t loopTick_ = 0, loopIdleTicks_ = 0;
  uint32_t loopPhase_[7] = {0, 0, 0, 0, 0, 0, 0};
  int32_t loopGainQ15_[7] = {0, 0, 0, 0, 0, 0, 0};

  static inline uint32_t sampleRate_ = 44100;
  static inline uint8_t baseMidi_ = 36, numKeys_ = 49;
  static inline uint32_t noteInc_[49];
  static inline uint32_t semitoneFrac_[256];
  static inline uint32_t loopInc_[7];
  static inline int16_t sineLut_[1024];

  static int32_t clamp32(int32_t x, int32_t lo, int32_t hi) {
    return x < lo ? lo : (x > hi ? hi : x);
  }
  static int32_t abs32(int32_t x) { return x < 0 ? -x : x; }
  static int32_t roundedStep(int32_t diff, int32_t coeffQ15) {
    int32_t step = (int32_t)(((int64_t)diff * coeffQ15) >> 15);
    if (step == 0 && diff != 0) step = diff > 0 ? 1 : -1;
    return step;
  }
  static int32_t sineAt(uint32_t phase) {
    uint32_t idx = phase >> 22;
    uint32_t frac = (phase >> 14) & 0xFF;
    int32_t s0 = sineLut_[idx];
    int32_t s1 = sineLut_[(idx + 1) & 1023];
    return s0 + (((s1 - s0) * (int32_t)frac) >> 8);
  }

  bool enqueue(uint8_t type, uint8_t note) {
    uint8_t head = queueHead_;
    uint8_t next = (uint8_t)((head + 1) & 63);
    uint8_t used = (uint8_t)((head - queueTail_) & 63);
    if (next == queueTail_) return false;
    if (type == 0 && used >= 56) return false;  // reserve release slots
    if (type == 1 && used >= 62) return false;  // reserve all-off slot
    queue_[head].type = type;
    queue_[head].note = note;
#if defined(__arm__) || defined(__ARM_ARCH)
    __asm volatile("dmb" ::: "memory");
#endif
    queueHead_ = next;
    return true;
  }
  void drainEvents() {
    uint8_t head = queueHead_;
#if defined(__arm__) || defined(__ARM_ARCH)
    __asm volatile("dmb" ::: "memory");
#endif
    while (queueTail_ != head) {
      Event e = queue_[queueTail_];
      queueTail_ = (uint8_t)((queueTail_ + 1) & 63);
      if (e.type == 0) handleNoteOn(e.note);
      else if (e.type == 1) handleNoteOff(e.note);
      else if (e.type == 2) handleAllOff();
      else if (e.type == 3) releaseAllHeld();
    }
  }

  bool validKey(uint8_t note) const {
    return note >= baseMidi_ && note < baseMidi_ + numKeys_;
  }
  uint8_t mappedPitch(uint8_t key) const {
    if (topKeyD6_ && key == (uint8_t)(baseMidi_ + numKeys_ - 1))
      return (uint8_t)(key + 2);
    return key;
  }
  bool isHeld(uint8_t key) const {
    int n = heldCount_;
    for (int i = 0; i < n; i++) if (held_[i] == key) return true;
    return false;
  }
  void addHeld(uint8_t key) {
    if (heldCount_ < 49 && !isHeld(key)) held_[heldCount_++] = key;
  }
  void removeHeld(uint8_t key) {
    int n = heldCount_;
    for (int i = 0; i < n; i++) {
      if (held_[i] == key) {
        for (int j = i + 1; j < n; j++) held_[j - 1] = held_[j];
        heldCount_ = (uint8_t)(n - 1);
        return;
      }
    }
  }

  Voice *findHarmony(uint8_t key, bool gatedOnly) {
    for (int i = 1; i < MAX_VOICES; i++) {
      Voice &v = voices_[i];
      if (v.active && v.key == key && (!gatedOnly || v.gate)) return &v;
    }
    return nullptr;
  }
  void allocateHarmony(uint8_t key) {
    if (!polyphony_ || key == leadKey_) return;
    Voice *v = findHarmony(key, false);
    if (!v) {
      for (int i = 1; i < MAX_VOICES; i++)
        if (!voices_[i].active) { v = &voices_[i]; break; }
    }
    if (!v) {
      int32_t lowest = 0x7fffffff;
      for (int i = 1; i < MAX_VOICES; i++) {
        if (!voices_[i].gate && voices_[i].envQ15 < lowest) {
          lowest = voices_[i].envQ15;
          v = &voices_[i];
        }
      }
    }
    if (!v) return;
    bool reuse = v->active && v->key == key;
    Voice &lead = voices_[0];
    v->active = true;
    v->gate = true;
    v->key = key;
    v->targetPitchQ16 = (int32_t)mappedPitch(key) << 16;
    v->currentPitchQ16 = v->targetPitchQ16;
    if (!reuse) {
      // Continue the old lead note seamlessly, then fade harmony in as
      // the lead glides away; this avoids a phase-reset doubling click.
      v->phase = lead.phase;
      v->octavePhase = lead.octavePhase;
      v->detunePhase = lead.detunePhase;
      v->lp1 = lead.lp1;
      v->lp2 = lead.lp2;
      v->gainNowQ15 = 0;
      v->gainStepQ15 = 0;
      v->gainScaleQ15 = 0;
      v->envQ15 = lead.active ? ((lead.envQ15 * 30146) >> 15) : 0;
      v->sustainQ15 = lead.sustainQ15;
      v->vibratoOnsetQ15 = lead.vibratoOnsetQ15;
      int32_t offsetCents = (int32_t)((key * 37u) % 17u) - 8;
      v->phraseOffsetQ16 = offsetCents * 655;
      v->phraseOffsetTargetQ16 = (offsetCents - 5) * 655;
    } else if (lead.active) {
      int32_t leadEnv = (lead.envQ15 * 30146) >> 15;
      if (v->envQ15 < leadEnv) v->envQ15 = leadEnv;
    }
    v->transientQ15 = 0;
    v->attackPitchQ16 = 0;
    v->fastAttackTicks = 0;
    v->gainScaleTargetQ15 = 27000;  // harmony at 82% of lead
    v->ageTicks = 0;
  }
  void ensureHarmonyVoices() {
    uint64_t desiredMask = 0;
    int want = 0;
    int n = heldCount_;
    for (int i = n - 1; i >= 0 && want < MAX_VOICES - 1; i--) {
      uint8_t key = held_[i];
      if (key == leadKey_) continue;
      desiredMask |= 1ull << (key - baseMidi_);
      want++;
    }
    for (int i = 1; i < MAX_VOICES; i++) {
      Voice &v = voices_[i];
      bool desired = v.key >= baseMidi_ && v.key < baseMidi_ + 49 &&
                     ((desiredMask >> (v.key - baseMidi_)) & 1ull);
      if (v.gate && (!polyphony_ || !desired)) v.gate = false;
    }
    if (!polyphony_ || leadKey_ < 0) return;
    int gated = 1;
    for (int i = 1; i < MAX_VOICES; i++) if (voices_[i].gate) gated++;
    for (int i = n - 1; i >= 0 && gated < MAX_VOICES; i--) {
      uint8_t key = held_[i];
      if (key == leadKey_ || findHarmony(key, true)) continue;
      allocateHarmony(key);
      if (findHarmony(key, true)) gated++;
    }
  }

  int32_t glideDurationMs(int32_t deltaQ16, bool chordSnap) const {
    if (chordSnap) return 35;
    int32_t baseMs = 110 + ((exprQ15_ * 340) >> 15);  // 110..450 ms
    int32_t capped = abs32(deltaQ16);
    if (capped > (5 << 16)) capped = 5 << 16;
    int32_t factorQ15 = 29491 + ((capped * 1966) >> 16);
    return clamp32((baseMs * factorQ15) >> 15, 90, 500);
  }
  void startGlide(int32_t targetQ16, bool chordSnap) {
    Voice &lead = voices_[0];
    lead.targetPitchQ16 = targetQ16;
    glideStartQ16_ = lead.currentPitchQ16;
    glideDeltaQ16_ = targetQ16 - glideStartQ16_;
    glideSnap_ = chordSnap;
    if (abs32(glideDeltaQ16_) < 3277) {
      lead.currentPitchQ16 = targetQ16;
      glideActive_ = false;
      glideVelQ16PerTick_ = 0;
      return;
    }
    int32_t durationMs = glideDurationMs(glideDeltaQ16_, chordSnap);
    uint32_t ticks = (uint32_t)((durationMs * 441 + 159) / 160);
    if (ticks < 1) ticks = 1;
    glideStepQ24_ = ((1u << 24) + ticks - 1) / ticks;
    glideUQ24_ = 0;
    int64_t m0 = (int64_t)glideVelQ16PerTick_ * (int64_t)ticks;
    int64_t lo, hi;
    if (glideDeltaQ16_ > 0) {
      lo = -(int64_t)glideDeltaQ16_;
      hi = ((int64_t)glideDeltaQ16_ * 5) / 2;
    } else {
      lo = ((int64_t)glideDeltaQ16_ * 5) / 2;
      hi = -(int64_t)glideDeltaQ16_;
    }
    if (m0 < lo) m0 = lo;
    if (m0 > hi) m0 = hi;
    glideM0Q16_ = (int32_t)m0;
    glideActive_ = true;
  }
  void updateGlide() {
    Voice &lead = voices_[0];
    if (!glideActive_) { glideVelQ16PerTick_ = 0; return; }
    if (!glideSnap_) {
      int32_t durationMs = glideDurationMs(glideDeltaQ16_, false);
      uint32_t ticks = (uint32_t)((durationMs * 441 + 159) / 160);
      if (ticks < 1) ticks = 1;
      glideStepQ24_ = (1u << 24) / ticks;
    }
    glideUQ24_ += glideStepQ24_;
    if (glideUQ24_ >= (1u << 24)) {
      lead.currentPitchQ16 = lead.targetPitchQ16;
      glideVelQ16PerTick_ = 0;
      glideActive_ = false;
      return;
    }
    int32_t u = (int32_t)(glideUQ24_ >> 9);
    int32_t u2 = (u * u) >> 15;
    int32_t u3 = (u2 * u) >> 15;
    lead.currentPitchQ16 = glideStartQ16_ +
      (int32_t)(((int64_t)glideDeltaQ16_ * (3 * u2 - 2 * u3)) >> 15) +
      (int32_t)(((int64_t)glideM0Q16_ * (u3 - 2 * u2 + u)) >> 15);
    int32_t deriv =
      (int32_t)(((int64_t)glideDeltaQ16_ * (6 * u - 6 * u2)) >> 15) +
      (int32_t)(((int64_t)glideM0Q16_ * (3 * u2 - 4 * u + 32768)) >> 15);
    glideVelQ16PerTick_ = (int32_t)(((int64_t)deriv * glideStepQ24_) >> 24);
  }

  void armLoop() {
    if (loopArmed_) return;
    loopArmed_ = true;
    loopTick_ = 0;
    loopIdleTicks_ = 0;
    loopEnvQ15_ = 0;
    memset(loopPhase_, 0, sizeof(loopPhase_));
    memset(loopGainQ15_, 0, sizeof(loopGainQ15_));
  }

  void handleNoteOn(uint8_t note) {
    if (!validKey(note) || isHeld(note)) return;
    bool wasAnyHeld = heldCount_ > 0;
    int16_t prevLeadKey = leadKey_;
    addHeld(note);
    lastKeyNote_ = note;
    lastPitchNote_ = mappedPitch(note);
    armLoop();
    freeActive_ = false;
    freeAnchorValid_ = false;
    leadKey_ = note;
    midiNote = lastPitchNote_;
    Voice &lead = voices_[0];
    int32_t target = (int32_t)lastPitchNote_ << 16;
    if (!wasAnyHeld) {
      bool wasActive = lead.active;
      lead.active = true;
      lead.gate = true;
      lead.key = note;
      lead.currentPitchQ16 = target;
      lead.targetPitchQ16 = target;
      glideActive_ = false;
      glideVelQ16PerTick_ = 0;
      if (!wasActive) {
        lead.envQ15 = 0;
        lead.phase = lead.octavePhase = lead.detunePhase = 0;
        lead.lp1 = lead.lp2 = 0;
        lead.gainNowQ15 = lead.gainStepQ15 = 0;
      } else if (lead.envQ15 > 6000) {
        lead.envQ15 = 6000;
      }
      lead.attackPitchQ16 = 19661;  // +30 cents
      lead.transientQ15 = 14746;    // +45%
      lead.fastAttackTicks = 12;
      lead.sustainQ15 = 32767;
      lead.vibratoOnsetQ15 = 13107;
      static const int8_t offsets[8] = {-12, -6, 0, 8, -16, 4, -10, 12};
      int32_t offset = offsets[phraseCounter_++ & 7];
      lead.phraseOffsetQ16 = offset * 655;
      lead.phraseOffsetTargetQ16 = clamp32(offset - 10, -24, 8) * 655;
    } else {
      if (prevLeadKey >= 0 && prevLeadKey != note &&
          isHeld((uint8_t)prevLeadKey)) {
        allocateHarmony((uint8_t)prevLeadKey);
      }
      lead.active = true;
      lead.gate = true;
      lead.key = note;
      lead.envQ15 = (lead.envQ15 * 30146) >> 15;
      if (lead.sustainQ15 < 29000) lead.sustainQ15 = 29000;
      if (lead.transientQ15 < 1800) lead.transientQ15 = 1800;
      lead.attackPitchQ16 = 2620;  // +4 cents articulation
      bool chordSnap = (tick_ - lastNoteOnTick_ <= 96);  // about 35 ms
      startGlide(target, chordSnap);
    }
    lastNoteOnTick_ = tick_;
    ensureHarmonyVoices();
    gate = true;
    active = true;
  }

  void anchorFreeTheremin() {
    freeBasePitchQ16_ = (int32_t)lastPitchNote_ << 16;
    freeNeutralHandQ15_ = clamp32(handSmoothQ15_, 10000, 32767);
    freeAnchorValid_ = true;
    freeInhibit_ = 1650;
  }
  void handleNoteOff(uint8_t note) {
    if (!validKey(note) || !isHeld(note)) return;
    removeHeld(note);
    if (note != leadKey_) {
      Voice *v = findHarmony(note, false);
      if (v) v->gate = false;
      ensureHarmonyVoices();
      return;
    }
    if (heldCount_ > 0) {
      uint8_t newLead = held_[heldCount_ - 1];
      leadKey_ = newLead;
      lastKeyNote_ = newLead;
      lastPitchNote_ = mappedPitch(newLead);
      midiNote = lastPitchNote_;
      Voice *dup = findHarmony(newLead, false);
      if (dup) {
        dup->gate = false;
        dup->envQ15 = 0;
        dup->transientQ15 = 0;
        dup->gainScaleTargetQ15 = 0;
      }
      Voice &lead = voices_[0];
      lead.key = newLead;
      lead.gate = true;
      lead.active = true;
      lead.envQ15 = (lead.envQ15 * 30146) >> 15;
      if (lead.sustainQ15 < 29000) lead.sustainQ15 = 29000;
      if (lead.transientQ15 < 1800) lead.transientQ15 = 1800;
      lead.attackPitchQ16 = 2620;
      startGlide((int32_t)lastPitchNote_ << 16, false);
      ensureHarmonyVoices();
    } else {
      leadKey_ = -1;
      voices_[0].gate = false;
      for (int i = 1; i < MAX_VOICES; i++) voices_[i].gate = false;
      anchorFreeTheremin();
      loopIdleTicks_ = 0;
      gate = false;
    }
  }
  void releaseAllHeld() {
    heldCount_ = 0;
    leadKey_ = -1;
    for (int i = 0; i < MAX_VOICES; i++) voices_[i].gate = false;
    anchorFreeTheremin();
    loopIdleTicks_ = 0;
    gate = false;
  }
  void handleAllOff() {
    heldCount_ = 0;
    leadKey_ = -1;
    for (int i = 0; i < MAX_VOICES; i++) {
      voices_[i].active = false;
      voices_[i].gate = false;
      voices_[i].envQ15 = 0;
      voices_[i].gainNowQ15 = 0;
      voices_[i].gainStepQ15 = 0;
    }
    glideActive_ = false;
    glideVelQ16PerTick_ = 0;
    freeActive_ = false;
    freeAnchorValid_ = false;
    loopArmed_ = false;
    loopEnvQ15_ = 0;
    loopTick_ = 0;
    loopIdleTicks_ = 0;
    memset(loopGainQ15_, 0, sizeof(loopGainQ15_));
    chordCompQ15_ = 32767;
    gate = false;
    active = false;
  }

  uint32_t pitchToInc(int32_t pitchQ16) const {
    int32_t note = pitchQ16 >> 16;
    int32_t topNote = (int32_t)baseMidi_ + numKeys_ - 1;
    note = clamp32(note, (int32_t)baseMidi_ - 12, topNote + 13);
    int32_t idx = clamp32(note - baseMidi_, 0, numKeys_ - 1);
    uint32_t frac = (uint32_t)(pitchQ16 >> 8) & 0xFF;
    uint64_t inc = ((uint64_t)noteInc_[idx] * semitoneFrac_[frac]) >> 16;
    int32_t n = note;
    while (n > topNote) { inc = (inc * 69433u) >> 16; n--; }
    while (n < baseMidi_) { inc = (inc * 61858u) >> 16; n++; }
    return (uint32_t)inc;
  }

  static int32_t octaveRatioQ15(int32_t pitchQ16) {
    static const int16_t pts[11][2] = {
      {36, 21500}, {60, 22000}, {67, 22000}, {69, 21500}, {71, 13000},
      {72, 17500}, {73, 5200},  {74, 1500},  {76, 2850},  {79, 800},
      {84, 1100}
    };
    int32_t note = pitchQ16 >> 16;
    if (note <= pts[0][0]) return pts[0][1];
    for (int i = 1; i < 11; i++) {
      if (note < pts[i][0]) {
        int32_t span = pts[i][0] - pts[i - 1][0];
        int32_t fracQ16 = pitchQ16 - ((int32_t)pts[i - 1][0] << 16);
        // Local stability patch (lockup fix): constant divisors only, so
        // the compiler emits multiply/shift instead of __aeabi_ldivmod on
        // every voice every control tick. Results are bit-identical
        // (exact truncating division by the same constants).
        int64_t prod = (int64_t)(pts[i][1] - pts[i - 1][1]) * fracQ16;
        int32_t inc;
        switch (span) {
          case 1:  inc = (int32_t)(prod / 65536);   break;
          case 2:  inc = (int32_t)(prod / 131072);  break;
          case 3:  inc = (int32_t)(prod / 196608);  break;
          case 5:  inc = (int32_t)(prod / 327680);  break;
          case 7:  inc = (int32_t)(prod / 458752);  break;
          case 24: inc = (int32_t)(prod / 1572864); break;
          default: inc = (int32_t)(prod / ((int64_t)span << 16)); break;
        }
        return pts[i - 1][1] + inc;
      }
    }
    return pts[10][1];
  }

  void updateLoop(bool sounding) {
    if (loopArmed_ && loopMode_ != LoopMode::Off) {
      static const uint16_t segMs[16] = {
        0, 60, 160, 1180, 1330, 1480, 2250, 2350,
        2450, 2550, 2720, 3400, 4550, 4880, 5100, 5230
      };
      // 248.5, 287.8, 335.6, 396.5, 496.6, 575.9, 671.4 Hz
      static const int32_t gain[16][7] = {
        {14745,     0,     0,     0,  7209,     0,     0},
        {15073,     0, 23592,     0,  7864,     0, 27852},
        {15728,     0, 32767,     0,  8847,     0, 13762},
        {19660,     0, 30801,     0, 13107,     0,  3277},
        {20971, 22282, 22282,  5898, 14745,  3932,  1311},
        {22282, 32767,   983, 11468, 16384,  7209,     0},
        {26214, 32767,     0, 25558, 21626, 19005,     0},
        {25558, 31456,     0, 22937, 19660, 16384,     0},
        { 4587, 30146,     0, 20316,  3277,  9175,     0},
        {26869, 32767,     0, 26214, 22937, 13107,     0},
        {29490, 32767,     0, 28835, 26214, 16384,     0},
        {32767, 32767,     0, 32767, 32767, 23592,     0},
        {32112, 32112,     0, 26869, 30801, 15728,     0},
        {31456, 26869,  0, 12451, 29490,  5243,     0},
        {30146, 14745,     0,  2621, 28180,   983,     0},
        {14745,     0,     0,     0,  7209,     0,     0}
      };
      int32_t ms = (int32_t)((loopTick_ * 16000u) / 44100u);
      int seg = 0;
      while (seg < 14 && ms >= segMs[seg + 1]) seg++;
      int32_t span = segMs[seg + 1] - segMs[seg];
      int32_t frac = span > 0 ? ((ms - segMs[seg]) * 32767) / span : 0;
      for (int i = 0; i < 7; i++) {
        loopGainQ15_[i] = gain[seg][i] +
          (int32_t)(((int64_t)(gain[seg + 1][i] - gain[seg][i]) * frac) >> 15);
      }
      if (++loopTick_ >= 14415) loopTick_ = 0;
    }
    if (sounding) loopIdleTicks_ = 0;
    else if (loopIdleTicks_ < 0xFFFFFFFFu) loopIdleTicks_++;

    int32_t target = 0;
    if (loopArmed_ && loopMode_ == LoopMode::Track) {
      int32_t scale = sounding ? (24576 + ((exprQ15_ * 2048) >> 15)) : 24576;
      target = (scale * loopLevelQ15_) >> 15;
    } else if (loopArmed_ && loopMode_ == LoopMode::Instrument) {
      int32_t scale = sounding ? (16384 + ((exprQ15_ * 4096) >> 15))
                               : (loopIdleTicks_ <= 6064 ? 5120 : 0);
      target = (scale * loopLevelQ15_) >> 15;
    }
    int32_t coeff = (loopMode_ == LoopMode::Off || loopLevelQ15_ == 0)
                        ? 198
                        : (target > loopEnvQ15_ ? 91 : 15);
    loopEnvQ15_ += roundedStep(target - loopEnvQ15_, coeff);
    if (target == 0 && loopEnvQ15_ < 60) loopEnvQ15_ = 0;
  }

  void updateVoice(Voice &v, bool isLead, int32_t gainTarget,
                   bool sounding, int32_t vibCents, int32_t driftCents,
                   int32_t amQ15) {
    if (!v.active) return;
    v.ageTicks++;
    int32_t nominal = isLead ? v.currentPitchQ16 : v.targetPitchQ16;
    v.inc = pitchToInc(nominal + v.attackPitchQ16 + v.phraseOffsetQ16 +
                       (vibCents + driftCents) * 655);
    v.incBase = pitchToInc(nominal + v.attackPitchQ16 + v.phraseOffsetQ16 +
                           driftCents * 655);
    if (gainTarget > v.envQ15) {
      int32_t coeff = (isLead && freeActive_) ? 120
                      : (isLead && v.fastAttackTicks > 0) ? 8192
                      : isLead ? 2200 : 1800;
      v.envQ15 += roundedStep(gainTarget - v.envQ15, coeff);
    } else {
      v.envQ15 += roundedStep(gainTarget - v.envQ15,
                              v.envQ15 > 3000 ? 148 : 18);
    }
    if (v.fastAttackTicks > 0) v.fastAttackTicks--;
    v.transientQ15 = (v.transientQ15 * 31708) >> 15;
    v.attackPitchQ16 = (v.attackPitchQ16 * 32112) >> 15;
    if (abs32(v.attackPitchQ16) < 164) v.attackPitchQ16 = 0;
    if (sounding) {
      v.sustainQ15 += roundedStep(23593 - v.sustainQ15, 8);
      if (v.vibratoOnsetQ15 < 32767) {
        v.vibratoOnsetQ15 += 99;
        if (v.vibratoOnsetQ15 > 32767) v.vibratoOnsetQ15 = 32767;
      }
    }
    v.phraseOffsetQ16 +=
        roundedStep(v.phraseOffsetTargetQ16 - v.phraseOffsetQ16, 10);
    int32_t ratio = octaveRatioQ15(nominal);
    ratio = (ratio * (31457 + ((exprQ15_ * 2621) >> 15))) >> 15;
    v.ampOctave = (15500 * ratio) >> 15;
    int32_t note = nominal >> 16;
    v.ampH3 = note < 69 ? 200 : note < 72 ? 220 : note == 72 ? 280
              : note < 79 ? 150 : 40;
    v.ampH4 = note < 73 ? 90 : note < 79 ? 50 : 15;

    if (isLead) v.gainScaleQ15 = 32767;
    else v.gainScaleQ15 +=
             roundedStep(v.gainScaleTargetQ15 - v.gainScaleQ15, 180);
    int32_t desired = v.envQ15 + ((v.envQ15 * v.transientQ15) >> 15);
    desired = (desired * v.sustainQ15) >> 15;
    desired = (desired * amQ15) >> 15;
    desired = (desired * v.gainScaleQ15) >> 15;
    v.gainStepQ15 = (desired - v.gainNowQ15) / 16;
    if (!sounding && v.envQ15 < 100) {
      v.active = false;
      v.envQ15 = 0;
      v.gainNowQ15 = 0;
      v.gainStepQ15 = 0;
    }
  }

  void updateControl() {
    tick_++;
    int32_t handDiff = (int32_t)handQ15_ - handSmoothQ15_;
    handSmoothQ15_ += handDiff >> 5;
    if (handDiff > 0 && (handDiff >> 5) == 0 &&
        handSmoothQ15_ < handQ15_) handSmoothQ15_++;
    int32_t hand = handSmoothQ15_;
    exprQ15_ = hand <= 8000 ? 0 : hand >= 26000 ? 32767
               : (int32_t)(((int64_t)(hand - 8000) * 32767) / 18000);

    Voice &lead = voices_[0];
    if (heldCount_ > 0) ensureHarmonyVoices();
    int32_t leadGainTarget = 0;
    bool leadSounding = false;
    if (heldCount_ > 0) {
      freeActive_ = false;
      freeInhibit_ = 1650;
      leadSounding = true;
      leadGainTarget = 23593 + ((exprQ15_ * 6554) >> 15);
      updateGlide();
    } else if (freeEnabled_ && freeInhibit_ == 0 &&
               (hand > 10000 || (freeActive_ && hand > 2500))) {
      if (!freeAnchorValid_) {
        freeBasePitchQ16_ = (int32_t)lastPitchNote_ << 16;
        freeNeutralHandQ15_ = 10000;
        freeAnchorValid_ = true;
      }
      if (!freeActive_) {
        freeActive_ = true;
        lead.key = lastKeyNote_;
        midiNote = lastPitchNote_;
        if (!lead.active || lead.envQ15 < 100) {
          lead.active = true;
          lead.envQ15 = 0;
          lead.transientQ15 = 0;
          lead.sustainQ15 = 32767;
          lead.vibratoOnsetQ15 = 13107;
          lead.currentPitchQ16 = freeBasePitchQ16_;
          lead.phraseOffsetQ16 = 0;
          lead.phraseOffsetTargetQ16 = 0;
        }
      }
      leadSounding = true;
      int32_t delta = hand - freeNeutralHandQ15_;
      int32_t denom = delta >= 0 ? 32767 - freeNeutralHandQ15_
                                 : freeNeutralHandQ15_;
      if (denom < 1) denom = 1;
      int32_t bend =
          (int32_t)(((int64_t)delta * freeRangeQ16_) / denom);
      lead.targetPitchQ16 = clamp32(
          freeBasePitchQ16_ + bend, (int32_t)baseMidi_ << 16,
          (int32_t)(baseMidi_ + numKeys_ + 1) << 16);
      glideActive_ = false;
      int32_t step =
          roundedStep(lead.targetPitchQ16 - lead.currentPitchQ16, 198);
      lead.currentPitchQ16 += step;
      glideVelQ16PerTick_ = step;
      leadGainTarget = clamp32(
          4000 + (int32_t)(((int64_t)(hand - 2500) * 18000) / 30267),
          0, 22000);
    } else {
      freeActive_ = false;
      if (freeInhibit_ > 0) freeInhibit_--;
      if (glideActive_) updateGlide();
    }

    vibratoPhase_ += 12304000u;
    driftPhase_ += 171200u;
    drift2Phase_ += 67200u;
    int32_t depthCents = 18 + ((exprQ15_ * 8) >> 15);
    int32_t leadVib = (sineAt(vibratoPhase_) * depthCents) >> 15;
    leadVib = (leadVib * lead.vibratoOnsetQ15) >> 15;
    int32_t driftCents = ((sineAt(driftPhase_) * 8) >> 15) +
                         ((sineAt(drift2Phase_) * 5) >> 15);
    int32_t amQ15 = 32767 +
        ((sineAt(vibratoPhase_ + 0x40000000u) * 1400) >> 15);
    filterAlphaQ15_ = 15000 + ((exprQ15_ * 4000) >> 15);

    int32_t keyedGainTarget = 23593 + ((exprQ15_ * 6554) >> 15);
    updateVoice(lead, true, leadGainTarget, leadSounding, leadVib,
                driftCents, amQ15);
    for (int i = 1; i < MAX_VOICES; i++) {
      Voice &v = voices_[i];
      if (!v.active) continue;
      int32_t vib = (sineAt(vibratoPhase_ +
                            (uint32_t)v.key * 715827882u) *
                     depthCents) >> 15;
      vib = (vib * v.vibratoOnsetQ15) >> 15;
      vib = (vib * 22938) >> 15;
      updateVoice(v, false, v.gate ? keyedGainTarget : 0, v.gate, vib,
                  driftCents, amQ15);
    }

    int32_t noise = 60 + (abs32(glideVelQ16PerTick_) >> 1);
    if (noise > 300) noise = 300;
    noiseGain_ = leadSounding ? noise : 0;

    int soundingVoices = 0;
    for (int i = 0; i < MAX_VOICES; i++) {
      if (voices_[i].gate ||
          (voices_[i].active && voices_[i].envQ15 > 8000))
        soundingVoices++;
    }
    if (freeActive_ && soundingVoices < 1) soundingVoices = 1;
    if (soundingVoices > 4) soundingVoices = 4;
    static const int32_t comp[5] = {32767, 32767, 23170, 18919, 16384};
    chordCompQ15_ += roundedStep(comp[soundingVoices] - chordCompQ15_, 256);

    updateLoop(heldCount_ > 0 || freeActive_);
    gate = heldCount_ > 0 || freeActive_;
    active = loopEnvQ15_ >= 100;
    for (int i = 0; i < MAX_VOICES; i++)
      if (voices_[i].active) active = true;
  }

  int32_t renderVoice(Voice &v, bool isLead) {
    v.phase += v.inc;
    v.octavePhase += (v.incBase << 1) + (v.incBase >> 8) +
        (uint32_t)((((int32_t)v.inc - (int32_t)v.incBase) * 2) / 3);
    int32_t sum = (sineAt(v.phase) * 15500) >> 15;
    sum += (sineAt(v.octavePhase) * v.ampOctave) >> 15;
    sum += (sineAt(v.phase * 3u) * v.ampH3) >> 15;
    if (isLead) {
      v.detunePhase += v.inc - (v.inc >> 8);  // about -6.8 cents
      sum += (sineAt(v.phase * 4u) * v.ampH4) >> 15;
      sum += (sineAt(v.detunePhase) * 800) >> 15;
      if (noiseGain_ > 20) {
        uint32_t x = v.noiseState;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        v.noiseState = x;
        int32_t white = (int32_t)(x >> 16) - 32768;
        v.noiseLp += (white - v.noiseLp) >> 5;
        sum += (v.noiseLp * noiseGain_) >> 15;
      }
    }
    v.lp1 += ((sum - v.lp1) * filterAlphaQ15_) >> 15;
    v.lp2 += ((v.lp1 - v.lp2) * filterAlphaQ15_) >> 15;
    int32_t out = (v.lp2 * v.gainNowQ15) >> 15;
    v.gainNowQ15 += v.gainStepQ15;
    return out;
  }
};
