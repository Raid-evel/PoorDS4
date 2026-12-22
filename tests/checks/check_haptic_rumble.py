# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the in-game haptic converter and the audio gateway on the host.

The converter is the production header the game stub calls; the blocks are
synthetic 32-bit float stereo audio, not captured game audio. No console is
contacted. Copied machine code is checked by tools/check_copied_code.py, and
whether a pad really rumbles only by playing.
"""
import argparse, hashlib, json, os, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from fixture_support import function
p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--payload", type=Path, required=True)
payload = p.parse_args().payload
s = (payload / "wireless_ds4.c").read_text(encoding="utf-8-sig")
program = r'''
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "haptic_rumble_game.h"
static int
''' + function(s, "game_bridge_make_gateway") + r'''
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d: %s\n",__LINE__,#x);return 1;}}while(0)
static float block[2048], copy[2048];
static PoorDS4HapticState state;
static const double PI = 3.14159265358979323846;
/* frames of a sine on the chosen channels; returns after the converter ran */
static void play(double hz, double amplitude, int left, int right, unsigned frames, unsigned *clock) {
    for (unsigned i = 0; i < frames; ++i) {
        float v = (float)(amplitude * sin(2.0 * PI * hz * (double)(*clock + i) / 48000.0));
        block[2u * i] = left ? v : 0.0f;
        block[2u * i + 1u] = right ? v : 0.0f;
    }
    *clock += frames;
    memcpy(copy, block, sizeof copy);
    poords4_haptic_block(&state, (const volatile uint32_t *)block);
}
static unsigned large(void) { return state.motors & 0xffu; }
static unsigned small(void) { return (state.motors >> 8) & 0xffu; }
static unsigned peak(unsigned right) {
    unsigned best = 0;
    for (unsigned i = 0; i < POORDS4_HAPTIC_RING; ++i)
        if (state.ring[2u * i + right] > best) best = state.ring[2u * i + right];
    return best;
}
static void rest(unsigned *clock) { for (int i = 0; i < 400; ++i) play(100.0, 0.0, 1, 1, 256, clock); }
int main(void) {
    unsigned clock = 0;
    /* Silence, and a hum under the 9 % gate, move nothing. */
    for (int i = 0; i < 50; ++i) play(100.0, 0.0, 1, 1, 256, &clock);
    CHECK(state.ready == POORDS4_HAPTIC_READY && state.grain == 256u && state.blocks == 50u);
    CHECK(state.motors == 0 && state.ring_head == 50u);
    for (int i = 0; i < 50; ++i) play(60.0, 0.05, 1, 1, 256, &clock);
    CHECK(state.motors == 0);
    /* A strong low hit: the large motor, raised at once to a starting push. */
    rest(&clock);
    play(60.0, 0.95, 1, 1, 256, &clock);
    play(60.0, 0.95, 1, 1, 256, &clock);
    play(60.0, 0.95, 1, 1, 256, &clock);
    CHECK(large() >= 150u);
    /* It is held 64 ms after the game falls silent, then it dies away. */
    for (int i = 0; i < 6; ++i) play(60.0, 0.0, 1, 1, 256, &clock);
    CHECK(large() >= 100u);
    rest(&clock);
    CHECK(state.motors == 0);
    /* A high effect goes to the small motor and leaves the large one alone. */
    for (int i = 0; i < 40; ++i) play(1500.0, 0.6, 1, 1, 256, &clock);
    CHECK(small() >= 45u && large() == 0u);
    rest(&clock);
    /* Left alone and right alone are told apart by the ring of peaks. */
    for (int i = 0; i < 40; ++i) play(200.0, 0.5, 1, 0, 256, &clock);
    CHECK(peak(0) > 15000u && peak(1) == 0u);
    for (int i = 0; i < 40; ++i) play(200.0, 0.5, 0, 1, 256, &clock);
    CHECK(peak(1) > 15000u && peak(0) == 0u);
    rest(&clock);
    /* Infinities and NaN are silence; more than full scale is full scale. */
    memset(block, 0, sizeof block);
    for (unsigned i = 0; i < 512u; ++i) { uint32_t bits = i & 1u ? UINT32_C(0x7f800000) : UINT32_C(0x7fc00001); memcpy(&block[i], &bits, 4); }
    poords4_haptic_block(&state, (const volatile uint32_t *)block);
    CHECK(state.motors == 0);
    for (int i = 0; i < 40; ++i) play(60.0, 8.0, 1, 1, 256, &clock);
    CHECK(large() >= 250u && peak(0) == 32767u);
    rest(&clock);
    /* The supervisor's grain: a block of 1024 frames is four of 256. */
    uint32_t head = state.ring_head, blocks = state.blocks;
    state.grain = 1024u;
    play(60.0, 0.9, 1, 1, 1024, &clock);
    CHECK(state.ring_head == head + 4u && state.blocks == blocks + 1u);
    state.grain = 777u;                       /* anything else is read as 256 */
    head = state.ring_head;
    play(60.0, 0.9, 1, 1, 256, &clock);
    CHECK(state.ring_head == head + 1u);
    /* The game's block is only read. */
    CHECK(!memcmp(copy, block, sizeof copy));
    /* Gateways: rdx and rcx as before, r10 for the audio stub. */
    uint8_t g[16];
    CHECK(!game_bridge_make_gateway(g, 0x1000, 0x3000, 0x2000, 0) && g[0] == 0x48 && g[1] == 0x8d && g[2] == 0x15);
    CHECK(!game_bridge_make_gateway(g, 0x1000, 0x3000, 0x2000, 1) && g[0] == 0x48 && g[1] == 0x8d && g[2] == 0x0d);
    CHECK(!game_bridge_make_gateway(g, 0x1000, 0x3000, 0x2000, 2) && g[0] == 0x4c && g[1] == 0x8d && g[2] == 0x15);
    int32_t rel; memcpy(&rel, g + 3, 4);
    CHECK(rel == 0x3000 - 0x1007 && g[7] == 0xe9);
    memcpy(&rel, g + 8, 4);
    CHECK(rel == 0x2000 - 0x100c && g[12] == 0x90 && g[15] == 0x90);
    printf("converter_and_gateway=ok blocks=%u\n", state.blocks);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="poords4-haptic-") as temporary:
    td = Path(temporary); c = td / "check.c"; exe = td / "check.exe"; c.write_text(program, encoding="utf-8")
    cc = os.environ.get("POORDS4_HOST_CC", "gcc")
    built = subprocess.run([cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-I", str(payload), str(c), "-o", str(exe), "-lm"],
                           capture_output=True, text=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True) if not built.returncode else None
    result = {"compiled": not built.returncode, "passed": bool(run and not run.returncode),
              "output": run.stdout.strip() if run else "", "error": run.stderr if run else built.stderr[-4000:],
              "source_sha256": hashlib.sha256((payload / "haptic_rumble_game.h").read_bytes()).hexdigest(),
              "console_contacted": False, "audio_is_synthetic": True, "physical_rumble_verified": False}
    print(json.dumps(result, indent=2)); sys.exit(0 if result["passed"] else 1)
