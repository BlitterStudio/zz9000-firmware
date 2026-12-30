#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check actual ARM loop targets, not the alignment of the enclosing functions."""

import argparse
import os
import re
import subprocess


# Minimum distinct store loops in the ARM -O2 build. A missing loop (e.g.
# after inlining or a compiler change) needs inspection, not a silent pass.
KERNELS = {
    'fill_rect_solid': 6,  # 8/16/32-bit rectangles and horizontal lines
    'fill_rect': 4,
    'invert_rect': 5,
    'move_pixels': 6,      # forward and backward bursts and tails
    'copy_rect': 2,
    'copy_rect_transparent': 2,
    'aar_card_scale_frame': 1,
    'aar_window_copy_rows': 1,
}


def loop_targets(lines):
    targets = {name: set() for name in KERNELS}
    name = None
    for line in lines:
        symbol = re.match(r'^[0-9a-f]+ <([^>]+)>:', line)
        if symbol:
            name = symbol[1].split('.')[0]  # GCC may add .constprop.N
            store = -1
        if name not in targets:
            continue
        fields = line.split()
        if len(fields) < 3 or not fields[0].endswith(':'):
            continue
        pc = int(fields[0][:-1], 16)
        if fields[1].startswith('vst1.'):
            store = pc
        elif re.fullmatch(r'b(eq|ne|cs|cc|lo|hs|hi|ls|ge|lt|gt|le|mi|pl|vs|vc)?', fields[1]):
            # The backward scroll burst has eight instructions from store
            # to branch. Exclude long outer loops and shared cleanup paths.
            start = int(fields[2], 16)
            if start <= store < pc and pc - store <= 32 and pc - start <= 96:
                targets[name].add(start)
    return targets


def check(elf):
    cmd = [os.getenv('OBJDUMP', 'arm-none-eabi-objdump'), '-d', '-j', '.text',
           '--no-show-raw-insn', elf]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as proc:
        targets = loop_targets(proc.stdout)
    if proc.returncode:
        raise subprocess.CalledProcessError(proc.returncode, cmd)
    print(elf)
    ok = True
    for name, addresses in targets.items():
        if len(addresses) < KERNELS[name]:
            print(f'{name}: found {len(addresses)} loops, expected at least {KERNELS[name]}')
            ok = False
        for address in sorted(addresses):
            bad = address % 16 == 0
            print(f'{name:24} {address:#010x}  +{address % 32:2}', 'CHECK' if bad else '')
            ok &= not bad
    return ok


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', nargs='+')
    args = parser.parse_args()
    passed = True
    for path in args.elf:
        passed &= check(path)
    raise SystemExit(not passed)
