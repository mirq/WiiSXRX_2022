# xinput.class with a report-rate cap

XInputClassic 1.0 (Aminet driver/input/XInputClassic, GPL-2.0-or-later)
with `xinput-ratecap.patch`: after each pad report the interrupt pipe stays
unarmed for one vblank, so a moving stick sends ~20-50 reports a second
instead of ~135.

Why: each report costs the A4000's 68k far more in Poseidon/PrometheusUSB
than in the class, and that 68k time starves MiniGL's host. Tekken 3 fight
(2026-12-08, WiiStation ignoring the pad, `WSX_XINPUT 0`, stick moved the
whole run): 56.41 fps with the original class, 59.67 with this one, 59.71
with the pad untouched.

Build (bebbo amiga-gcc 6.5):

    m68k-amigaos-gcc -m68020 -mcrt=nix20 -O2 -fomit-frame-pointer -fno-builtin \
      -fno-toplevel-reorder -fno-tree-loop-distribute-patterns -nostartfiles \
      -nostdlib -o xinput.class xinput.c -lgcc

Install: copy to `SYS:Classes/USB/xinput.class` and add it in Trident (or
`C:AddUSBClasses`), then replug the receiver.
