/* SPDX-License-Identifier: GPL-3.0-or-later */
/* DualShock 4 rumble, part 1: the converter that runs inside the game.
 *
 * A PS5 game does not send classic rumble to a DualShock 4. It plays haptic
 * audio for the DualSense: a stereo stream of 32-bit floats at 48 kHz on a
 * sceAudioOut2 port of type 6 (left and right actuator). This file turns one
 * block of that stream into the two motor values of a DualShock 4 (large on
 * the left, small on the right, 0-255) and keeps the last left/right peaks so
 * that the supervisor can tell a one-sided effect from one on both channels.
 *
 * The recipe follows the one described for pads without haptics in KytyPS5
 * pull request 1397: mono mix, a one-pole low pass at about 160 Hz (lows to
 * the large motor, highs to the small one), block peak, noise gate, fast
 * attack and slow release. Added here: a short hit is held for 64 ms and
 * raised to a starting push, because a DualShock 4 motor needs time to start.
 *
 * It is copied into the game with the pad callbacks, so it must stay position
 * independent: integers only, no tables, no library calls, no globals, and
 * every constant an immediate operand. The payload is built with
 * -fno-vectorize -fno-slp-vectorize; without them clang merges the arithmetic
 * into SIMD code that loads constants from .rodata, which is not copied.
 * tools/check_copied_code.py --kind game checks the final machine code.
 */
#ifndef POORDS4_HAPTIC_RUMBLE_GAME_H
#define POORDS4_HAPTIC_RUMBLE_GAME_H
#include <stdint.h>

#define POORDS4_HAPTIC_READY   UINT32_C(0x31525348) /* "HSR1" */
#define POORDS4_HAPTIC_RING    32u    /* left/right peaks of the last 32 x 5.33 ms */
#define POORDS4_HAPTIC_FRAMES  256u   /* frames converted at a time (5.33 ms at 48 kHz) */

/* Tuning, in 16-bit sample units unless said otherwise. Chosen by ear on a
 * DualShock 4 (054c:09cc) with Astro Bot and Resident Evil Requiem. */
#define HR_GATE           2949    /* 9 % of full scale: below it nothing moves */
#define HR_FULL_SCALE     32767   /* the level that gives full strength */
#define HR_MOTOR_START    45      /* the least value at which a motor turns */
#define HR_ALPHA_Q15      679     /* low pass: 1 - exp(-2 pi 160 / 48000) */
#define HR_ATTACK_Q8      151     /* per block: about 6 ms */
#define HR_RELEASE_Q8     128
#define HR_SLOW_Q8        247     /* slow level, falls in about 150 ms */
#define HR_HOLD_BLOCKS    12      /* a hit lasts at least 64 ms */
#define HR_KICK           150     /* and is raised to at least this */
#define HR_HOLD_MIN_SMALL 60      /* small motor: hits from this strength, after calm */
#define HR_QUIET_SMALL    20
#define HR_HOLD_MIN_LARGE 150     /* large motor: strong hits only */
#define HR_QUIET_LARGE    120

typedef struct {
    int32_t env_q8, slow_q8;        /* motor envelope and slow level, value * 256 */
    int32_t hold, hold_left;        /* held level and blocks it still lasts */
} HapticMotor;

/* One per game, at the end of the bridge arguments. The game's audio thread
 * writes everything but grain, which the supervisor sets once it has measured
 * how often the game sends a block (the call does not carry its length). */
typedef struct {
    volatile uint32_t ready;        /* POORDS4_HAPTIC_READY once the first block ran */
    volatile uint32_t grain;        /* frames in a block: 256, 512 or 1024 */
    volatile uint32_t motors;       /* large | small << 8 */
    volatile uint32_t blocks;       /* blocks converted so far */
    volatile uint32_t ring_head;    /* next entry of ring to be written */
    uint32_t reserved;
    volatile uint16_t ring[2u * POORDS4_HAPTIC_RING]; /* left peak, right peak */
    int32_t low_q8;                 /* low-pass output, sample * 256 */
    HapticMotor large, small;
} PoorDS4HapticState;

/* Integer square root of a 32-bit value. */
static __attribute__((always_inline)) inline uint32_t
hr_isqrt(uint32_t value)
{
    uint32_t result = 0, bit = UINT32_C(1) << 30;
    while (bit > value)
        bit >>= 2;
    while (bit) {
        if (value >= result + bit) {
            value -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
        bit >>= 2;
    }
    return result;
}

/* A 32-bit float sample (its bit pattern) as a 16-bit one. 1.0 is exponent
 * 127: mantissa (24 bits) >> 8 = 32768. Infinities and NaN are silence. */
static __attribute__((always_inline)) inline int32_t
hr_f32_bits_to_s16(uint32_t bits)
{
    uint32_t magnitude = bits & UINT32_C(0x7fffffff);
    uint32_t exponent = magnitude >> 23;
    uint32_t mantissa = (magnitude & UINT32_C(0x7fffff)) | UINT32_C(0x800000);
    uint32_t level = 0;
    if (exponent >= 255u)
        level = 0;
    else if (exponent > 135u)
        level = 32767u;
    else if (exponent && 135u - exponent < 24u)
        level = mantissa >> (135u - exponent);
    if (level > 32767u)
        level = 32767u;
    return (bits >> 31) ? -(int32_t)level : (int32_t)level;
}

/* Peak of a band to a motor value: the level above the gate, raised to 1.5
 * so that a steady effect stays in the middle and hits stand out, on top of
 * the least value at which a motor turns. */
static __attribute__((always_inline)) inline int32_t
hr_level(int32_t peak)
{
    if (peak < HR_GATE)
        return 0;
    int64_t n = (int64_t)(peak - HR_GATE) * 65535 / (HR_FULL_SCALE - HR_GATE);
    if (n > 65535)
        n = 65535;
    if (n <= 0)
        return 0;
    uint32_t root = hr_isqrt((uint32_t)n * UINT32_C(65535));    /* sqrt(n) in 0..65535 */
    uint32_t y = (uint32_t)(((uint64_t)n * root) / 65535u);     /* n^1.5 in 0..65535 */
    return (int32_t)((uint32_t)HR_MOTOR_START + y * (255u - (uint32_t)HR_MOTOR_START) / 65535u);
}

/* One block of one motor: hold a new hit, then smooth. Returns 0-255. */
static __attribute__((always_inline)) inline uint8_t
hr_motor(volatile HapticMotor *m, int32_t target, int32_t hold_min, int32_t quiet)
{
    int32_t slow = m->slow_q8, level = m->hold, left = m->hold_left, env = m->env_q8;
    int32_t calm_before = (slow >> 8) < quiet;
    int32_t decayed = (int32_t)(((int64_t)slow * HR_SLOW_Q8) >> 8);
    m->slow_q8 = (target << 8) > decayed ? (target << 8) : decayed;
    if (target >= hold_min && target > 0 && (target > level || left <= 0) &&
        (calm_before || left > 0)) {
        level = target > HR_KICK ? target : HR_KICK;
        left = HR_HOLD_BLOCKS;
    }
    int32_t out = target;
    if (left > 0) {
        if (level > out)
            out = level;
        left--;
    } else {
        level = 0;
    }
    m->hold = level;
    m->hold_left = left;
    int32_t out_q8 = out << 8;
    env += (int32_t)(((int64_t)(out_q8 - env) * (out_q8 > env ? HR_ATTACK_Q8 : HR_RELEASE_Q8)) >> 8);
    m->env_q8 = env;
    env = (env + 128) >> 8;
    return (uint8_t)(env < 0 ? 0 : env > 255 ? 255 : env);
}

/* One block the game is about to play on its haptic port: stereo 32-bit
 * float, state->grain frames. Only reads the game's buffer. */
static __attribute__((always_inline)) inline void
poords4_haptic_block(PoorDS4HapticState *state, const volatile uint32_t *stereo)
{
    if (state->ready != POORDS4_HAPTIC_READY) {
        /* Field by field through volatile storage: plain stores of constants
         * get merged into one SIMD store from .rodata. */
        volatile HapticMotor *large = &state->large, *small = &state->small;
        large->env_q8 = 0; large->slow_q8 = 0; large->hold = 0; large->hold_left = 0;
        small->env_q8 = 0; small->slow_q8 = 0; small->hold = 0; small->hold_left = 0;
        state->low_q8 = 0;
        state->motors = 0;
        state->blocks = 0;
        state->ring_head = 0;
        if (state->grain != 512u && state->grain != 1024u)
            state->grain = POORDS4_HAPTIC_FRAMES;
        state->ready = POORDS4_HAPTIC_READY;
    }
    uint32_t grain = state->grain;
    if (grain != 512u && grain != 1024u)
        grain = POORDS4_HAPTIC_FRAMES;
    uint8_t large = 0, small = 0;
    for (uint32_t offset = 0; offset < grain; offset += POORDS4_HAPTIC_FRAMES) {
        const volatile uint32_t *frame = stereo + (uintptr_t)offset * 2u;
        int32_t peak_low = 0, peak_high = 0, peak_left = 0, peak_right = 0;
        int32_t low_q8 = state->low_q8;
        for (uint32_t i = 0; i < POORDS4_HAPTIC_FRAMES; ++i) {
            int32_t left = hr_f32_bits_to_s16(frame[2u * i]);
            int32_t right = hr_f32_bits_to_s16(frame[2u * i + 1u]);
            int32_t mono = (left + right) / 2;
            if (left < 0) left = -left;
            if (right < 0) right = -right;
            if (left > peak_left) peak_left = left;
            if (right > peak_right) peak_right = right;
            low_q8 += (int32_t)(((int64_t)(mono * 256 - low_q8) * HR_ALPHA_Q15) >> 15);
            int32_t low = low_q8 / 256;
            int32_t high = mono - low;
            if (low < 0) low = -low;
            if (high < 0) high = -high;
            if (low > peak_low) peak_low = low;
            if (high > peak_high) peak_high = high;
        }
        state->low_q8 = low_q8;
        large = hr_motor(&state->large, hr_level(peak_low), HR_HOLD_MIN_LARGE, HR_QUIET_LARGE);
        small = hr_motor(&state->small, hr_level(peak_high), HR_HOLD_MIN_SMALL, HR_QUIET_SMALL);
        uint32_t head = state->ring_head;
        state->ring[(head % POORDS4_HAPTIC_RING) * 2u] = (uint16_t)peak_left;
        state->ring[(head % POORDS4_HAPTIC_RING) * 2u + 1u] = (uint16_t)peak_right;
        __atomic_store_n(&state->ring_head, head + 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&state->motors, (uint32_t)large | (uint32_t)small << 8, __ATOMIC_RELEASE);
    (void)__atomic_fetch_add(&state->blocks, 1u, __ATOMIC_RELEASE);
}
#endif
