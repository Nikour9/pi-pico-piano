#pragma once
#include <cstdint>
#include "meow_alt_sample.h"

struct MeowAltVoice {
    int32_t  posQ16     = 0;
    uint32_t stepQ16    = 65536;
    uint16_t attackRamp = 0;     // 5 ms (220 samples) anti-click ramp on retrigger
    int8_t   dir        = 1;
    bool     gate       = false;
    bool     active     = false;
    uint8_t  midiNote   = 75;

    static constexpr uint16_t ATTACK_RAMP_LEN = 220; // ~5 ms at 44.1 kHz
    // Fixed-point reciprocals to avoid slow software division on Cortex-M0+
    static constexpr int32_t ATTACK_INV_Q15   = (32768 + (ATTACK_RAMP_LEN / 2)) / ATTACK_RAMP_LEN;
    static constexpr int32_t END_FADE_INV_Q16 = (65536 + (MEOW_ALT_END_FADE / 2)) / MEOW_ALT_END_FADE;
    static constexpr int32_t XFADE_INV_Q15    = (MEOW_ALT_XFADE_LEN > 0)
        ? static_cast<int32_t>((32768LL << 16) / (static_cast<int64_t>(MEOW_ALT_XFADE_LEN) << 16))
        : 0;

    void noteOn(uint8_t note, uint32_t startOffset = 0) {
        if (note > 127) note = 127;
        midiNote   = note;
        stepQ16    = MEOW_ALT_STEP_Q16[note];
        posQ16     = static_cast<int32_t>(startOffset << 16);
        dir        = 1;
        gate       = true;
        active     = true;
        attackRamp = 0;
    }

    // Call on key release: keeps pitch locked and plays full tail (16,428 -> 20,366)
    void noteOff() {
        gate = false;
        dir  = 1;
    }

    // Linear-interpolated sample lookup at a 16.16 fixed-point position
    static inline int32_t readInterpQ16(int32_t pQ16) {
        if (pQ16 <= 0) return MEOW_ALT_DATA[0];
        uint32_t idx = static_cast<uint32_t>(pQ16 >> 16);
        if (idx >= MEOW_ALT_LEN - 1) return MEOW_ALT_DATA[MEOW_ALT_LEN - 1];

        int32_t frac = pQ16 & 0xFFFF;
        int32_t s0   = MEOW_ALT_DATA[idx];
        int32_t s1   = MEOW_ALT_DATA[idx + 1];
        return s0 + (((s1 - s0) * frac) >> 16);
    }

    int16_t process() {
        if (!active) return 0;

        if (posQ16 < 0) posQ16 = 0;
        uint32_t idx = static_cast<uint32_t>(posQ16 >> 16);
        if (idx >= MEOW_ALT_LEN - 1) {
            active = false;
            return 0;
        }

        int32_t sample = readInterpQ16(posQ16);

        // Turnaround crossfade inside sustain loop to prevent slope-reversal pops
        if (gate && MEOW_ALT_XFADE_LEN > 0) {
            constexpr int32_t startQ16 = static_cast<int32_t>(MEOW_ALT_LOOP_START << 16);
            constexpr int32_t endQ16   = static_cast<int32_t>(MEOW_ALT_LOOP_END << 16);
            constexpr int32_t xfadeQ16 = static_cast<int32_t>(MEOW_ALT_XFADE_LEN << 16);

            if (dir > 0 && posQ16 > (endQ16 - xfadeQ16)) {
                int32_t distQ16   = endQ16 - posQ16;
                int32_t mirrorQ16 = endQ16 + distQ16;
                int32_t sRev      = readInterpQ16(mirrorQ16);
                // Linear blend weight (0 at edge -> 32768 before xfade window)
                int32_t w = (distQ16 >> 16) * XFADE_INV_Q15 + (((distQ16 & 0xFFFF) * XFADE_INV_Q15) >> 16);
                if (w < 0) w = 0;
                if (w > 32768) w = 32768;
                sample = ((sample * w) + (sRev * (32768 - w))) >> 15;
            } else if (dir < 0 && posQ16 < (startQ16 + xfadeQ16)) {
                int32_t distQ16   = posQ16 - startQ16;
                int32_t mirrorQ16 = startQ16 - distQ16;
                int32_t sFwd      = readInterpQ16(mirrorQ16);
                int32_t w = (distQ16 >> 16) * XFADE_INV_Q15 + (((distQ16 & 0xFFFF) * XFADE_INV_Q15) >> 16);
                if (w < 0) w = 0;
                if (w > 32768) w = 32768;
                sample = ((sample * w) + (sFwd * (32768 - w))) >> 15;
            }
        }

        // 5 ms anti-click fade-in when triggering or retriggering
        if (attackRamp < ATTACK_RAMP_LEN) {
            int32_t gainQ15 = static_cast<int32_t>(attackRamp) * ATTACK_INV_Q15;
            if (gainQ15 > 32768) gainQ15 = 32768;
            sample = (sample * gainQ15) >> 15;
            attackRamp++;
        }

        // 15 ms anti-click micro-fade at the very end of the release tail
        constexpr uint32_t FADE_START_IDX = MEOW_ALT_LEN - MEOW_ALT_END_FADE;
        if (idx >= FADE_START_IDX) {
            uint32_t rem = MEOW_ALT_LEN - idx;
            int32_t gainQ16 = static_cast<int32_t>(rem) * END_FADE_INV_Q16;
            if (gainQ16 > 65536) gainQ16 = 65536;
            sample = (sample * gainQ16) >> 16;
        }

        // Advance phase and apply 3-stage ping-pong state machine
        posQ16 += static_cast<int32_t>(stepQ16) * dir;

        if (gate) {
            constexpr int32_t startQ16 = static_cast<int32_t>(MEOW_ALT_LOOP_START << 16);
            constexpr int32_t endQ16   = static_cast<int32_t>(MEOW_ALT_LOOP_END << 16);
            if (dir > 0 && posQ16 >= endQ16) {
                posQ16 = endQ16;
                dir    = -1;
            } else if (dir < 0 && posQ16 <= startQ16) {
                posQ16 = startQ16;
                dir    = 1;
            }
        } else {
            dir = 1;
        }

        return static_cast<int16_t>(sample);
    }
};