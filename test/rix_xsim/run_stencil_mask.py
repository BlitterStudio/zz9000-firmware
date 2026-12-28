#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Directed XSim proof of the optional RasterIX EF four-bit stencil.

usage: run_stencil_mask.py --root ROOT --out OUT [--cc GCC] [--only off|on|clock]

ROOT is the repository tree whose rtl/ and ZZ9000OS/src are tested; the
testbench and scene generator come from the tree this script lives in.
The script builds stencil_mask_scene.c against rix_cmd.c and rix_setup.c,
then elaborates the wrapper twice:

  off  default build: scene ef-stencil-csr, the capability CSR 0x54 must read
       0 and ignore writes;
  on   RIX_XSIM_ENABLE_STENCIL (wrapper parameter ENABLE_STENCIL=1): CSR 0x54
       must read 0x53544e31 (STN1) and ignore writes, then scene
       ef-stencil-mask runs four times (ideal memory; randomized, reordered
       shared reads; stalled write channel, two stall lengths) and compares the literal stencil,
       colour and depth bytes, the neighbouring DDR bytes and the bounds of
       every stencil-port burst.

--only clock (not part of the default run) builds the "on" wrapper and runs the
automatic idle clock gating test (plusarg CLOCK_GATE=1, CSR 0x5C) over the same
scene.

Exit status is nonzero on any Fatal/ERROR line or a missing PASS line.
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

VIVADO = r"D:\Xilinx\Vivado\2018.3"
INCLUDES = ["RasterIX", r"Float\rtl\float", "3rdParty", r"3rdParty\verilog-axi",
            r"3rdParty\verilog-axis"]
SIM_DIRS = ["3rdParty", r"3rdParty\verilog-axi", r"3rdParty\verilog-axis",
            r"Float\rtl\float", "RasterIX"]
COMMON = ["CMD=stencil-mask.hex", "SHARED=1", "POLL_LIMIT=30000", "DEADLOCK_LIMIT=10000"]
RUNS = {
    "off": [("csr", "ef-stencil-csr", "00000000", ["LATENCY=0"])],
    "on": [
        ("ideal", "ef-stencil-mask", "53544e31", ["LATENCY=0"]),
        ("random", "ef-stencil-mask", "53544e31",
         ["LATENCY=2", "RAND_SEED=137", "RAND_LATENCY=16"]),
        ("write-stall", "ef-stencil-mask", "53544e31", ["LATENCY=0", "WRITE_STALL_CYCLES=96"]),
        # Longer than the time a triangle needs from its command to its first stencil read:
        # only then can a read overtake the write of the triangle before it.
        ("write-stall-long", "ef-stencil-mask", "53544e31", ["LATENCY=0", "WRITE_STALL_CYCLES=600"]),
    ],
    "clock": [("gate", "ef-stencil-mask", "53544e31", ["LATENCY=0", "CLOCK_GATE=1"])],
}


def run_bat(lines, directory, name):
    bat = directory / name
    bat.write_text("\n".join(lines) + "\n", encoding="ascii", newline="\r\n")
    with open(directory / (name + ".log"), "w", encoding="utf-8", errors="replace") as log:
        return subprocess.run(["cmd.exe", "/c", str(bat)], cwd=str(directory), stdout=log,
                              stderr=subprocess.STDOUT).returncode


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--cc", default=VIVADO + r"\tps\mingw\6.2.0\win64.o\nt\bin\gcc.exe")
    parser.add_argument("--only", choices=["off", "on", "clock"])
    opts = parser.parse_args()
    variants = ["off", "on"] if opts.only is None else [opts.only]

    root = Path(opts.root).resolve()
    out = Path(opts.out).resolve()
    here = Path(__file__).resolve().parent
    sdk = root / "ZZ9000_proto.sdk" / "ZZ9000OS" / "src"
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    exe = out / "stencil_mask_scene.exe"
    subprocess.run([opts.cc, "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(sdk),
                    str(here / "stencil_mask_scene.c"), str(sdk / "rix_cmd.c"),
                    str(sdk / "rix_setup.c"), "-lm", "-o", str(exe)], check=True)
    with open(out / "stencil-mask.hex", "w", encoding="ascii", newline="\n") as hex_file:
        subprocess.run([str(exe)], check=True, stdout=hex_file)

    sim = out / "sim_rtl"
    subprocess.run([sys.executable, str(here / "prepare_xsim_sources.py"), str(root), str(sim)],
                   check=True, stdout=subprocess.DEVNULL)
    inc = " ".join(f'-i "{sim}\\{name}"' for name in INCLUDES)
    lines = ["@echo off", f"call {VIVADO}\\settings64.bat", f'cd /d "{out}"']
    for sub in SIM_DIRS:
        lines += [f'for %%F in ("{sim}\\{sub}\\*.v") do call xvlog --relax -sv -d UNITTEST {inc} "%%F"',
                  "if errorlevel 1 exit /b 1"]
    lines += ['call xvlog --relax "%XILINX_VIVADO%\\data\\verilog\\src\\glbl.v"',
              "if errorlevel 1 exit /b 1"]
    failures = []
    for variant in variants:
        define = "" if variant == "off" else " -d RIX_XSIM_ENABLE_STENCIL"
        snapshot = f"stencil_{variant}"
        lines += [f'call xvlog --relax -sv -d UNITTEST -d RASTERIX_VARIANT_EF{define} {inc} '
                  f'"{root}\\rtl\\zz9k_rix\\zz9k_rasterix.v" "{here}\\tb_zz9k_rasterix.sv"',
                  "if errorlevel 1 exit /b 1",
                  "call xelab -debug typical -timescale 1ns/1ps -L xpm -L unisims_ver "
                  f"-top tb_zz9k_rasterix -top glbl -snapshot {snapshot}",
                  "if errorlevel 1 exit /b 1"]
        for name, scene, capability, extra in RUNS[variant]:
            # xsim runs through its own batch wrapper, which splits unquoted plusargs.
            plus = " ".join(f'--testplusarg "{arg}"' for arg in COMMON + [f"SCENE={scene}"] + extra)
            lines += [f"call xsim {snapshot} -runall {plus} -log {variant}-{name}.txt",
                      f"echo XSIM_RC {variant}-{name} %errorlevel%"]
    run_bat(lines + ["exit /b 0"], out, "run.bat")

    for variant in variants:
        for name, scene, capability, _ in RUNS[variant]:
            log = out / f"{variant}-{name}.txt"
            text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else ""
            ok = (text and not re.search(r"^(Fatal|ERROR):", text, re.M)
                  and f"PASS scene=ef-stencil-csr capability={capability} read-only" in text
                  and (scene != "ef-stencil-mask" or "PASS scene=ef-stencil-mask" in text)
                  and (variant != "clock" or "PASS clock gate" in text))
            for line in text.splitlines():
                if re.match(r"^(RESULT|STENCIL_AXI|SHARED_READS|CLOCK_GATE|PASS|Fatal|ERROR)", line):
                    print(f"{variant}-{name}: {line}")
            if not ok:
                failures.append(f"{variant}-{name}")
    if failures:
        sys.exit("FAILED " + ", ".join(failures) + f", see {out}")
    print("PASS clock gate proof" if opts.only == "clock" else "PASS stencil mask proof")


if __name__ == "__main__":
    main()
