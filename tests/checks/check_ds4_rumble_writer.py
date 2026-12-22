# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the pure parts of DualShock 4 rumble on the host.

Covered: the Bluetooth frame (layout, and its CRC against zlib), which ACL
packet names the pad's link, which endpoints of the chip may be used, and the
fixed rule that shapes the motor values. Descriptors and packets are
synthetic. Not covered: the chip, the thread, the console. No console is
contacted.
"""
import argparse, hashlib, json, os, subprocess, sys, tempfile, zlib
from pathlib import Path

p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--payload", type=Path, required=True)
payload = p.parse_args().payload
program = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define POORDS4_DATA_DIR "/data/poords4"
#include "ds4_bt_writer.h"
#include "ds4_rumble.h"
#define CHECK(x) do{if(!(x)){fprintf(stderr,"line %d: %s\n",__LINE__,#x);return 1;}}while(0)
#define IFACE(n, alt, c, s, pr) 9, 4, n, alt, 0, c, s, pr, 0
#define EP(addr, kind) 7, 5, addr, kind, 0, 2, 0
static uint16_t ring[64];
static uint32_t head;
static void blocks(unsigned n, unsigned left, unsigned right) {
    while (n--) { ring[(head % 32u) * 2u] = (uint16_t)left; ring[(head % 32u) * 2u + 1u] = (uint16_t)right; head++; }
}
int main(void) {
    /* The frame, printed for the CRC to be checked against zlib. */
    uint8_t f[BTW_FRAME_LEN];
    btw_frame(f, 0x0123, 0xAB, 0x45, 0x40);
    CHECK(f[0] == 0x23 && f[1] == 0x21 && f[2] == 83 && f[3] == 0 && f[4] == 79 && f[5] == 0);
    CHECK(f[6] == 0x40 && f[7] == 0 && f[8] == 0x52);            /* control channel, SET_REPORT */
    CHECK(f[9] == 0x11 && f[10] == 0xC8 && f[11] == 0x20 && f[12] == 0x03 && f[13] == 0x04);
    CHECK(f[15] == 0x45 && f[16] == 0xAB);                      /* small, then large */
    CHECK(f[17] == 0 && f[18] == 0 && f[19] == 0x40);           /* red, green, blue */
    printf("frame=");
    for (unsigned i = 0; i < sizeof f; ++i) printf("%02x", f[i]);
    printf("\n");

    /* Which packet names the pad's link. */
    uint8_t in[16] = {0x45, 0x20, 12, 0, 8, 0, 0x41, 0, 0xA1, 0x11};
    CHECK(btw_acl_pad_handle(in, sizeof in) == 0x045);
    in[9] = 0x01; CHECK(btw_acl_pad_handle(in, sizeof in) == 0x045);
    in[9] = 0x31; CHECK(btw_acl_pad_handle(in, sizeof in) == -1);   /* a DualSense report */
    in[9] = 0x11; in[8] = 0xA2; CHECK(btw_acl_pad_handle(in, sizeof in) == -1);
    in[8] = 0xA1; in[1] = 0x10; CHECK(btw_acl_pad_handle(in, sizeof in) == -1); /* continuation */
    in[1] = 0x20; CHECK(btw_acl_pad_handle(in, 9) == -1);

    /* Endpoints. The command endpoint must never be chosen for ACL. */
    uint8_t ep_in = 0, ep_out = 0;
    static const uint8_t plain[] = {9, 2, 0, 0, 1, 1, 0, 0xe0, 50,
        IFACE(0, 0, 0xe0, 1, 1), EP(0x81, 3), EP(0x82, 2), EP(0x02, 2)};
    CHECK(btw_pick_endpoints(plain, sizeof plain, &ep_in, &ep_out) == 1 && ep_in == 0x82 && ep_out == 0x02);
    static const uint8_t command_first[] = {9, 2, 0, 0, 1, 1, 0, 0xe0, 50,
        IFACE(0, 0, 0xe0, 1, 1), EP(0x81, 3), EP(0x01, 2), EP(0x82, 2), EP(0x02, 2),
        IFACE(1, 0, 0xe0, 1, 1), EP(0x83, 1), EP(0x03, 1)};
    ep_in = ep_out = 0;
    CHECK(btw_pick_endpoints(command_first, sizeof command_first, &ep_in, &ep_out) == 1 && ep_in == 0x82 && ep_out == 0x02);
    static const uint8_t command_only[] = {9, 2, 0, 0, 1, 1, 0, 0xe0, 50,
        IFACE(0, 0, 0xe0, 1, 1), EP(0x81, 3), EP(0x01, 2), EP(0x82, 2)};
    ep_out = 0;
    CHECK(btw_pick_endpoints(command_only, sizeof command_only, &ep_in, &ep_out) == 0 && ep_out == 0);
    static const uint8_t not_bluetooth[] = {9, 2, 0, 0, 1, 1, 0, 0xe0, 50,
        IFACE(0, 0, 3, 0, 0), EP(0x81, 3), EP(0x82, 2), EP(0x02, 2)};
    CHECK(btw_pick_endpoints(not_bluetooth, sizeof not_bluetooth, &ep_in, &ep_out) == 0);
    CHECK(btw_pick_endpoints(plain, 0, &ep_in, &ep_out) == 0);
    CHECK(btw_pick_endpoints(plain, sizeof plain - 3, &ep_in, &ep_out) == 0);   /* cut short */

    /* The rule. */
    uint32_t a, b;
    ds4_rumble_level_pair(0, &a, &b);   CHECK(a == 40 && b == 20);
    ds4_rumble_level_pair(25, &a, &b);  CHECK(a == 40 && b == 20);
    ds4_rumble_level_pair(55, &a, &b);  CHECK(a == 147 && b == 137);
    ds4_rumble_level_pair(85, &a, &b);  CHECK(a == 255 && b == 255);
    ds4_rumble_level_pair(100, &a, &b); CHECK(a == 255 && b == 255);
    Ds4RumbleShape shape; uint8_t l, s; uint64_t now = 1000;
    memset(&shape, 0, sizeof shape);
    /* nothing in, nothing out */
    l = s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(!l && !s);
    /* both channels at 50 %: the start gets a push to that level's pair... */
    blocks(12, 16384, 16384); now += 10;
    l = 60; s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(l == 129 && s == 117);
    /* ...never lowers what the converter asks for... */
    now += 10; l = 250; s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(l == 250 && s == 117);
    /* ...and is over after 200 ms. */
    for (int i = 0; i < 20; ++i) { now += 10; l = 60; s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now); }
    CHECK(l == 60 && s == 0);
    /* The tail of that effect on one channel is still "both". */
    blocks(12, 16384, 0); now += 10;
    l = 60; s = 30; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(l == 60 && s == 30);
    /* After rest, left alone moves the large motor alone, right the small. */
    now += 500; l = s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now);
    l = 0; s = 90; now += 10; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(l == 129 && s == 0);
    now += 500; l = s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now);
    blocks(12, 0, 7000); now += 10;                         /* 21 %: the least pair */
    l = 80; s = 80; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(l == 0 && s == 20);
    /* 100 % against 20 % is a shot, not a side. */
    now += 500; l = s = 0; ds4_rumble_shape(&shape, &l, &s, ring, head, now);
    blocks(12, 6553, 32767); now += 10;
    l = 0; s = 200; ds4_rumble_shape(&shape, &l, &s, ring, head, now); CHECK(l == 0 && s == 200);
    printf("writer_and_rule=ok\n");
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="poords4-ds4-rumble-") as temporary:
    td = Path(temporary); c = td / "check.c"; exe = td / "check.exe"; c.write_text(program, encoding="utf-8")
    cc = os.environ.get("POORDS4_HOST_CC", "gcc")
    built = subprocess.run([cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-I", str(payload), str(c), "-o", str(exe)],
                           capture_output=True, text=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True) if not built.returncode else None
    crc_ok = False
    if run and not run.returncode:
        frame = bytes.fromhex(run.stdout.split("frame=")[1].split()[0])
        report = frame[9:]
        crc_ok = (len(frame) == 87 and
                  int.from_bytes(report[74:78], "little") == zlib.crc32(b"\xa2" + report[:74]))
    result = {"compiled": not built.returncode, "passed": bool(run and not run.returncode and crc_ok),
              "crc_matches_zlib": crc_ok,
              "output": run.stdout.strip().splitlines()[-1] if run and run.stdout.strip() else "",
              "error": run.stderr if run else built.stderr[-4000:],
              "source_sha256": hashlib.sha256((payload / "ds4_bt_writer.h").read_bytes()).hexdigest(),
              "console_contacted": False, "chip_contacted": False, "physical_rumble_verified": False}
    print(json.dumps(result, indent=2)); sys.exit(0 if result["passed"] else 1)
