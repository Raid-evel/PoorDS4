# DualShock 4 rumble in PS5 games

Status: **experimental**. Tested by one person on one console. Read
"What was tested" before relying on it.

## What it does

A PS5 game does not send classic rumble to a DualShock 4. It plays haptic audio
for the DualSense. With this change PoorDS4 listens to that audio inside the
game, turns it into two motor values and writes them to the pad over the
console's own Bluetooth link. The game is not told anything different and the
audio it plays is not modified.

```
game ── haptic audio ──> converter ──> supervisor ──> writer ──> DualShock 4
        (sceAudioOut2     (in the game,  (one fixed     (Bluetooth,  (two motors)
         port, type 6)     two values)    rule)          report 0x11)
```

## The three parts

1. **Converter, inside the game** (`payload/haptic_rumble_game.h`, hooked from
   `wireless_ds4.c`). One more import is redirected:
   `sceAudioOut2PortSetAttributes`. The stub reads each block a game sets on a
   port of type 6 (stereo, 32-bit float, 48 kHz), computes a value for the
   large motor (lows) and one for the small motor (highs), keeps the last
   left/right peaks, and then jumps to Sony's function with every argument
   register untouched. It is copied code and follows the same rules as the
   pad callbacks.
2. **Rule, in the supervisor** (`payload/ds4_rumble.h`). Every 10 ms of a game
   session it reads the two values and shapes them: a short push when the
   large motor starts from rest, and an effect that comes on one channel alone
   moves only the motor of that side. Motors are stopped when the game stops
   sending blocks, when the console's menu is in front and when the session
   ends.
3. **Writer** (`payload/ds4_bt_writer.h`). One thread. It opens the console's
   Bluetooth chip (a USB device) beside the system's driver through its
   `ugen` node, finds which link is the pad's and writes the pad's own output
   report `0x11`.

There are no settings. The constants are the ones used on the console.

## The finding behind the writer

While a PS5 game runs, `libScePad` accepts vibration for the DualShock 4 and
the pad does not move. Writing the report directly on the Bluetooth link does
move it, and how it is written matters:

| How the report `0x11` is sent | Motors | Pad speaker |
|---|---|---|
| DATA (`0xA2`) on the interrupt channel `0x41` | turn | **loses its sound** |
| SET_REPORT (`0x52`) on the control channel `0x40`, CRC still seeded with `0xA2` | turn | keeps playing |

Only the second shape is written. Flags are `0x03` (motors and light bar);
with `0xF3` the report also carries volumes and the speaker crackled.

Two things about the chip (MediaTek `0e8d:3603`, `/dev/ugen0.2` on the tested
console) are treated as rules:

- The first bulk OUT in its descriptor (`0x01`) takes HCI commands. ACL data
  goes to the OUT numbered like the ACL IN (`0x02` with `0x82`). If there is no
  such endpoint, nothing is written.
- The chip's ACL IN is read only to learn the pad's link: at the start, and
  again after the pad's input stopped for 3 s and came back. An earlier
  experimental build read it on a timer; during one session with it the
  console stopped receiving every pad until it was restarted, and the timer
  was removed. Whether that was the cause is not established: a similar
  lock-up was reported once more afterwards, with no log, and none of them
  could be reproduced.

## Turning it off

- At build time: `make POORDS4_DS4_RUMBLE=0`. The copied game and reader code
  is then byte-identical to the build without this change.
- On the console: create an empty file `/data/poords4/no-ds4-rumble` and load
  PoorDS4 again. The haptic import is left alone, the writer is not started
  and the chip is not opened.

When the writer cannot start (chip not found, no safe endpoint, the start-up
reports not taken), the haptic import is left alone too or its values are
simply not used, and PoorDS4 goes on as before.

## What is new to the game image

- One optional import hook (kind 12). A symbol that does not resolve, a slot
  that points into another module, or a full hook table leave it alone; the
  pad hooks do not depend on it.
- A gateway variant that passes the arguments block in `r10`
  (`lea r10,[rip+disp32]`), because this function uses `rdx` and `rcx`.
- 2,108 bytes of copied code and about 180 bytes at the end of the arguments
  block.

## What was tested

On a console (PS5 13.42, DualShock 4 `054c:09cc` paired with the console,
Astro Bot and Resident Evil Requiem), with a larger experimental build that
contains this same converter, rule and writer plus settings and diagnostics:
rumble in both games, speaker sound intact, input unaffected.

**This trimmed version itself** (built on `v0.3.0`) was run on the same
console on 22 December 2026, fresh boot, Astro Bot, about three and a half
minutes of play: the start-up buzz came, the pad rumbled with the game, the
pad's speaker kept playing without cuts, the pad stayed still with the
console's menu in front, input was normal, and nothing unusual was seen. The
log shows 128 start-up reports written with none failed, one haptic hook, 94
blocks a second from the game and about 7,900 motor values taken. That is the
session there is a log of. It was also tried in other games with the same
build, Resident Evil Requiem among them, with no logs kept, and no problems
were noticed. Stopping it with the
stop payload worked. Not tried on the console: the `no-ds4-rumble` switch.

On the host it passes `make audit`, including `check_haptic_rumble.py`
(converter and gateway) and `check_ds4_rumble_writer.py` (frame and CRC, link
detection, endpoint choice, rule), and `tools/check_copied_code.py` for `game`
and `reader`. The converter and the rule give the same output as the
experimental build's for the same input (200,000 audio blocks and 3,000,000
rule steps compared on the host).

Not tested: other firmwares, other Bluetooth chips, other DualShock 4 models,
more than one pad, PS4 games.

## Known limits

- Strength is the same for every game. Games differ a lot in how loud their
  haptic audio is.
- A DualShock 4 has two rotating motors, not actuators: fine textures become
  a plain buzz or nothing.
- While rumbling the light bar is set to dim blue (the report carries it).
- One pad: the first DualShock 4 whose input is seen on the chip.
- Unexplained incidents during about a week of development, occasional and
  none reproduced: the pad lock-up described above (three times, one of them
  after the timer was removed), and one console shutdown when PoorDS4 was
  loaded right after rest mode.

## Credits

- How to open the console's Bluetooth chip from a payload and write on the
  system's own links was learned from **AnyPad PS5** by elmonomalvad0
  (GPL-3.0-or-later). No AnyPad file is included.
- The conversion recipe follows the idea described by HamsterCL in
  [KytyPS5 pull request 1397](https://github.com/KytyPS5/KytyPS5/pull/1397);
  the code here was written anew, in integer arithmetic.
- The report layout is the one documented on the PS Developer Wiki, "DS4-BT".
- This change was written with the help of an AI assistant. What is reported
  as tested on a console was done by hand, by the contributor.
