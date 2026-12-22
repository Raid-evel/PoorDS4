/* SPDX-License-Identifier: GPL-3.0-or-later */
/* DualShock 4 rumble, part 3: from the converter in the game to the writer.
 *
 * Every 10 ms of a game session the supervisor reads what the in-game
 * converter made of the haptic audio (haptic_rumble_game.h), shapes it with
 * one fixed rule and hands two motor values to the writer (ds4_bt_writer.h).
 * There are no settings: the constants below are what was used on the
 * console. See docs/RUMBLE.md.
 *
 * The rule, the same for every game:
 *  - The converter's two values are the base (lows on the large motor on the
 *    left, highs on the small one on the right).
 *  - An effect that comes on one channel alone moves the motor of that side
 *    alone (left = large, right = small), at a strength that follows the
 *    game's level. Resident Evil Requiem sends running steps that way, one
 *    foot on each channel.
 *  - When the large motor starts from rest it gets a push for 200 ms, so
 *    that it is not late, and the small one with it; never above the pair
 *    that belongs to the game's level at that moment.
 *  - With the console's menu in front the game goes on playing its haptic
 *    audio in the background; the pad stays still.
 */
#ifndef POORDS4_DS4_RUMBLE_H
#define POORDS4_DS4_RUMBLE_H

#include <stdint.h>

#define DS4_RUMBLE_OFF_FILE   POORDS4_DATA_DIR "/no-ds4-rumble"
#define DS4_RUMBLE_SILENCE_MS 60u       /* no new block for this long: the game stopped */
#define DS4_RUMBLE_SIDE_BLOCKS 12u      /* 64 ms: what a hit is held */
#define DS4_RUMBLE_SIDE_OTHER 1638u     /* 5 % of full scale */
#define DS4_RUMBLE_GATE       2949u     /* HR_GATE */
#define DS4_RUMBLE_PUSH_MS    200u
#define DS4_RUMBLE_SIDE_LARGE 40u       /* least pair: a light tap on one side */
#define DS4_RUMBLE_SIDE_SMALL 20u

typedef struct {
    unsigned side_both;                 /* this effect has been on both channels */
    uint64_t large_last_ms, push_until;
} Ds4RumbleShape;

/* 0 = both channels or none, 1 = left alone, 2 = right alone, over the last
 * 64 ms. "Alone" = the other channel is under a quarter of it and under 5 %
 * of full scale (a pistol shot in Requiem starts with one channel at 100 %
 * and the other at 20 % for 10 ms: that is a shot, not a side). */
__attribute__((unused)) static unsigned
ds4_rumble_side(const uint16_t *ring, uint32_t head, uint32_t *level_pct)
{
    uint32_t left = 0, right = 0;
    for (uint32_t i = 1; i <= DS4_RUMBLE_SIDE_BLOCKS; ++i) {
        uint32_t at = (head - i) % 32u;
        if (ring[at * 2u] > left) left = ring[at * 2u];
        if (ring[at * 2u + 1u] > right) right = ring[at * 2u + 1u];
    }
    *level_pct = (left > right ? left : right) * 100u / 32767u;
    if (left > DS4_RUMBLE_GATE && right * 4u <= left && right <= DS4_RUMBLE_SIDE_OTHER)
        return 1u;
    if (right > DS4_RUMBLE_GATE && left * 4u <= right && left <= DS4_RUMBLE_SIDE_OTHER)
        return 2u;
    return 0u;
}

/* The pair that belongs to a level of the game: the least pair up to 25 %,
 * in a straight line to 255/255 at 85 %. */
__attribute__((unused)) static void
ds4_rumble_level_pair(uint32_t pct, uint32_t *large, uint32_t *small)
{
    uint32_t x = pct <= 25u ? 0u : pct >= 85u ? 60u : pct - 25u;
    *large = DS4_RUMBLE_SIDE_LARGE + x * (255u - DS4_RUMBLE_SIDE_LARGE) / 60u;
    *small = DS4_RUMBLE_SIDE_SMALL + x * (255u - DS4_RUMBLE_SIDE_SMALL) / 60u;
}

/* The rule. large/small come in as the converter's values and go out as
 * what the writer gets. ring/head: the converter's left/right peaks. */
__attribute__((unused)) static void
ds4_rumble_shape(Ds4RumbleShape *shape, uint8_t *large, uint8_t *small,
                 const uint16_t *ring, uint32_t head, uint64_t now)
{
    uint32_t level = 0, pair_large, pair_small, l = *large, s = *small;
    unsigned side = ds4_rumble_side(ring, head, &level);
    if (level > 100u)
        level = 100u;
    ds4_rumble_level_pair(level, &pair_large, &pair_small);
    /* An effect that has been on both channels stays "both" until the motors
     * are back at rest: the tail of a shot, where one channel fades first,
     * is not a one-sided effect. */
    if (!l && !s)
        shape->side_both = 0;
    else if (!side)
        shape->side_both = 1;
    if (shape->side_both)
        side = 0;
    if (l) {
        if (now - shape->large_last_ms >= 100u)
            shape->push_until = now + DS4_RUMBLE_PUSH_MS;
        shape->large_last_ms = now;
        if (now < shape->push_until) {
            if (l < pair_large) l = pair_large;
            if (s < pair_small) s = pair_small;
        }
    }
    if (side && (l || s)) {
        l = side == 1u ? pair_large : 0u;
        s = side == 1u ? 0u : pair_small;
    }
    *large = (uint8_t)(l > 255u ? 255u : l);
    *small = (uint8_t)(s > 255u ? 255u : s);
}

#if defined(__PROSPERO__) && POORDS4_DS4_RUMBLE

#include "ds4_bt_writer.h"

static struct {
    int enabled;
    pid_t pid;
    intptr_t args;
    uint64_t pad_told_ms, next_ms, last_send, last_block_ms, window_ms, next_report;
    uint32_t last_blocks, window_blocks, grain, sent;
    int announced;
    uint8_t large, small, peak_large, peak_small;
    Ds4RumbleShape shape;
} g_ds4_rumble = {.pid = -1};

/* Main thread, once the DS4 reader runs and before any game is served. */
static void
ds4_rumble_start(void)
{
    g_ds4_rumble.enabled = access(DS4_RUMBLE_OFF_FILE, F_OK) != 0;
    wireless_ds4_rumble_enable(g_ds4_rumble.enabled);
    if (!g_ds4_rumble.enabled) {
        poords4_log("[PoorDS4] DS4 RUMBLE off: " DS4_RUMBLE_OFF_FILE " exists\n");
        return;
    }
    if (!ds4_bt_writer_start()) {
        /* No writer: leave the game's haptic import alone as well. */
        g_ds4_rumble.enabled = 0;
        wireless_ds4_rumble_enable(0);
    }
}

static void
ds4_rumble_send(uint8_t large, uint8_t small, uint64_t now)
{
    if (ds4_bt_writer_feed(large, small))
        g_ds4_rumble.sent++;
    g_ds4_rumble.large = large;
    g_ds4_rumble.small = small;
    g_ds4_rumble.last_send = now;
}

/* Main thread, from every interruptible wait, with or without a game: tells
 * the writer whether the pad is sending input (so that it knows when to look
 * for its link again) and puts out the writer's lines. Read-only, ten times
 * a second. */
static void
ds4_rumble_idle_poll(pid_t reader_pid, intptr_t reader_args)
{
    ScePadData pad;
    uint32_t seq = 0;
    uint64_t now = monotonic_milliseconds();
    if (!g_ds4_rumble.enabled || now - g_ds4_rumble.pad_told_ms < 100u)
        return;
    g_ds4_rumble.pad_told_ms = now;
    ds4_bt_writer_tick();
    if (reader_pid <= 0 || reader_args == 0)
        return;
    memset(&pad, 0, sizeof pad);
    if (wireless_ds4_remote_reader_read(reader_pid, reader_args, &pad, sizeof pad, &seq) == 0 &&
        pad.connected)
        ds4_bt_writer_pad(1, pad.timestamp);
    else
        ds4_bt_writer_pad(0, 0);
}

/* Main thread, every turn of a game session. final: the session ends, the
 * motors are stopped. menu_in_front: the console's menu covers the game. */
static void
ds4_rumble_poll(pid_t game_pid, intptr_t bridge_args, uint64_t now, int final, int menu_in_front)
{
    PoorDS4HapticSnapshot snap;
    uint8_t large = 0, small = 0;
    if (!g_ds4_rumble.enabled)
        return;
    ds4_bt_writer_tick();
    if (final) {
        ds4_rumble_send(0, 0, now);
        return;
    }
    if (now < g_ds4_rumble.next_ms)
        return;
    g_ds4_rumble.next_ms = now + 10u;
    if (g_ds4_rumble.pid != game_pid || g_ds4_rumble.args != bridge_args) {
        g_ds4_rumble.pid = game_pid;
        g_ds4_rumble.args = bridge_args;
        g_ds4_rumble.announced = 0;
        g_ds4_rumble.grain = 256u;
        g_ds4_rumble.window_ms = 0;
        g_ds4_rumble.last_block_ms = 0;
        memset(&g_ds4_rumble.shape, 0, sizeof g_ds4_rumble.shape);
    }
    if (wireless_ds4_game_bridge_haptic(game_pid, bridge_args, &snap) != 0 || !snap.ready) {
        if (g_ds4_rumble.large || g_ds4_rumble.small)
            ds4_rumble_send(0, 0, now);
        return;
    }
    if (!g_ds4_rumble.window_ms) {
        g_ds4_rumble.window_ms = now;
        g_ds4_rumble.window_blocks = snap.blocks;
        g_ds4_rumble.last_blocks = snap.blocks;
    }
    if (now - g_ds4_rumble.window_ms >= 1000u) {
        /* The call does not carry the block's length; blocks a second do:
         * 187 = 256 frames at 48 kHz, 94 = 512, 47 = 1024. */
        uint32_t grain = g_ds4_rumble.grain;
        uint32_t rate = (uint32_t)((uint64_t)(snap.blocks - g_ds4_rumble.window_blocks) * 1000u /
                                   (now - g_ds4_rumble.window_ms));
        if (rate >= 85u && rate <= 100u) grain = 512u;
        else if (rate >= 42u && rate <= 50u) grain = 1024u;
        else if (rate >= 170u) grain = 256u;
        g_ds4_rumble.window_ms = now;
        g_ds4_rumble.window_blocks = snap.blocks;
        if (rate && (grain != g_ds4_rumble.grain || !g_ds4_rumble.announced)) {
            int written = grain == snap.grain ? 0 :
                wireless_ds4_game_bridge_haptic_grain(game_pid, bridge_args, grain);
            poords4_log("[PoorDS4] DS4 RUMBLE haptic port seen hooks=%u blocks_per_second=%u "
                        "frames_per_block=%u grain_write=%d\n", snap.hooks, rate, grain, written);
            g_ds4_rumble.grain = grain;
            g_ds4_rumble.announced = 1;
        }
    }
    if (snap.blocks != g_ds4_rumble.last_blocks) {
        g_ds4_rumble.last_blocks = snap.blocks;
        g_ds4_rumble.last_block_ms = now;
    }
    if (g_ds4_rumble.last_block_ms && now - g_ds4_rumble.last_block_ms <= DS4_RUMBLE_SILENCE_MS &&
        !menu_in_front) {
        large = snap.large;
        small = snap.small;
        ds4_rumble_shape(&g_ds4_rumble.shape, &large, &small, snap.ring, snap.ring_head, now);
    }
    if (large > g_ds4_rumble.peak_large) g_ds4_rumble.peak_large = large;
    if (small > g_ds4_rumble.peak_small) g_ds4_rumble.peak_small = small;
    if (large != g_ds4_rumble.large || small != g_ds4_rumble.small ||
        ((g_ds4_rumble.large || g_ds4_rumble.small) && now - g_ds4_rumble.last_send >= 100u))
        ds4_rumble_send(large, small, now);
    if (now >= g_ds4_rumble.next_report) {
        if (g_ds4_rumble.peak_large || g_ds4_rumble.peak_small)
            poords4_log("[PoorDS4] DS4 RUMBLE peak large=%u small=%u values_taken=%u\n",
                        g_ds4_rumble.peak_large, g_ds4_rumble.peak_small, g_ds4_rumble.sent);
        g_ds4_rumble.peak_large = g_ds4_rumble.peak_small = 0;
        g_ds4_rumble.next_report = now + 5000u;
    }
}

static void
ds4_rumble_stop(void)
{
    if (g_ds4_rumble.enabled)
        ds4_bt_writer_stop();
}

#else

static inline void ds4_rumble_start(void) { }
static inline void ds4_rumble_stop(void) { }
#define ds4_rumble_idle_poll(reader_pid, reader_args) ((void)0)
#define ds4_rumble_poll(game_pid, bridge_args, now, final, menu) ((void)0)

#endif
#endif
