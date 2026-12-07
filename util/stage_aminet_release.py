#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage both Aminet uploads from an existing, matched GitHub release."""

import argparse
import base64
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from textwrap import TextWrapper
from zipfile import BadZipFile, ZipFile


FIRMWARE = "zz9000-firmware"
DRIVERS = "zz9000-drivers"
OWNER = "BlitterStudio"


def gh(*args):
    return subprocess.check_output(["gh", *args])


def verify_sdk_pin(tag):
    firmware_commit = gh("api", f"repos/{OWNER}/{FIRMWARE}/commits/{tag}",
                         "--jq", ".sha").strip()
    sdk_ref = gh("api", f"repos/{OWNER}/{DRIVERS}/contents/sdk/SDK_REF?ref={tag}",
                 "--jq", ".content")
    if base64.b64decode(sdk_ref).strip() != firmware_commit:
        raise ValueError(f"drivers {tag} SDK_REF does not point to firmware {tag}")


def download(repo, tag, directory, *patterns):
    args = ["release", "download", tag, "--repo", f"{OWNER}/{repo}",
            "--dir", str(directory)]
    for pattern in patterns:
        args.extend(["--pattern", pattern])
    subprocess.run(["gh", *args], check=True)


def unpack_firmware(directory, tag, destination):
    prefix = f"{FIRMWARE}-{tag}-"
    variants = sorted(directory.glob(f"{prefix}*.zip"))
    if not variants:
        raise ValueError(f"no firmware variant ZIPs for {tag}")
    required = ("BOOT.bin", "ZZ9000.CFG")
    for path in variants:
        variant = path.stem.removeprefix(prefix)
        if not re.fullmatch(r"[a-z0-9][a-z0-9-]{0,29}", variant):
            raise ValueError(f"{path.name}: invalid Amiga variant drawer name")
        drawer = destination / variant
        with ZipFile(path) as archive:
            root = path.stem + "/"
            for name in required:
                if archive.getinfo(root + name).file_size == 0:
                    raise ValueError(f"{path.name}: empty {name}")
            for member in archive.infolist():
                if member.is_dir():
                    continue
                filename = member.filename.rsplit("/", 1)[-1].casefold()
                if filename.startswith(("minigl.", "minigl-source-")):
                    raise ValueError(f"{path.name}: {member.filename} belongs in the separate MiniGL release")
                name = member.filename.removeprefix(root)
                if name == member.filename or (
                    name not in required and not re.fullmatch(r"ZZ9K/[A-Z0-9][A-Z0-9_-]{0,25}\.ZZM", name)
                ):
                    raise ValueError(f"{path.name}: unexpected file {member.filename}")
                target = drawer / name
                target.parent.mkdir(parents=True, exist_ok=True)
                # Reading every member in full also verifies its ZIP CRC.
                with archive.open(member) as source, target.open("xb") as output:
                    shutil.copyfileobj(source, output)


def create_firmware_lha(work):
    # Match the drivers LHA: LH5 compression and level-1 directory headers.
    command = ["lha", "c1o5", f"upload/{FIRMWARE}.lha", FIRMWARE]
    if shutil.which("lha"):
        subprocess.run(command, cwd=work, check=True)
    else:
        subprocess.run([
            "docker", "run", "--rm", "--network", "none",
            "--mount", f"type=bind,source={work.resolve()},target=/package",
            "--workdir", "/package", "amigadev/crosstools:m68k-amigaos", *command,
        ], check=True)


def readme(short, uploader, version, requires, body):
    text = (f"Short:        {short}\n"
            f"Uploader:     {uploader}\n"
            "Author:       BlitterStudio\n"
            "Type:         driver/video\n"
            f"Version:      {version}\n"
            f"Requires:     {requires}\n"
            "Architecture: m68k-amigaos\n\n" + body)
    if re.search(r"[^\x20-\x7e\n]", text):
        raise ValueError("Aminet readmes must contain only printable ASCII and LF")
    if any(len(line) > 78 for line in text.splitlines()):
        raise ValueError("Aminet readme lines must be at most 78 characters")
    return text.encode("ascii")


def read_highlights(path, version):
    try:
        lines = path.read_text(encoding="ascii").splitlines()
    except UnicodeDecodeError as exc:
        raise ValueError(f"{path}: highlights must use ASCII") from exc
    wrap = TextWrapper(width=78, initial_indent="- ", subsequent_indent="  ",
                       break_long_words=False, break_on_hyphens=False)
    bullets = [wrap.fill(line.strip()) for line in lines if line.strip()]
    if not bullets:
        raise ValueError(f"{path}: include at least one release highlight")
    return f"What's new in {version}\n\n" + "\n".join(bullets)


def stage(tag, uploader, output, firmware_highlights, drivers_highlights):
    if output.exists():
        raise ValueError(f"output directory already exists: {output}")
    version = tag[1:]
    firmware_url = f"https://github.com/{OWNER}/{FIRMWARE}"
    drivers_url = f"https://github.com/{OWNER}/{DRIVERS}"
    firmware_body = f"""\
What the firmware does

Switch from a PAL or NTSC game to a Picasso96 Workbench on the same HDMI
monitor. Center the native picture in a 1080p output and set scanlines
and gamma to suit the display. You can also boot the Amiga from an HDF
on the ZZ9000's microSD card.

Let the card decode supported MPEG and WebM video for ZZPlay. With a
ZZ9000AX, the card can also mix up to 32 voices instead of making the
Amiga CPU do the mixing. On supported Zorro III setups, the Amiga ARM
Runtime (AAR) runs several compatible ARM apps on the card while you
keep using Workbench. Both Zorro III images include RasterIX for
hardware 3D.

Choose from seven boot images for Zorro III (including A4000 AGA
video-slot capture), 2 MB and 4 MB Zorro II, and ZZ9500CX adapters.

The MiniGL module is available separately under a different license.

{read_highlights(firmware_highlights, version)}

Installation

Unpack the LhA and choose your board variant under zz9000-firmware. Use
that drawer with ZZFwUpdate, or follow the tagged firmware README to update
the microSD card. Keep your existing ZZ9000.CFG and install the matching
drivers from zz9000-drivers.lha.

Board variants, licence and corresponding source:
{firmware_url}/tree/{tag}
Release notes:
{firmware_url}/releases/tag/{tag}
"""
    drivers_body = f"""\
What the drivers do

Run one Workbench installer to set up accelerated Picasso96 graphics,
Ethernet and the driver for Poseidon USB. With a ZZ9000AX, you also get
AHI and MHI audio support. The tools come with AmiGuide manuals you can
read on the Amiga.

ZZPlay puts video in a Picasso96 overlay on supported setups. It also
plays internet radio and lets you browse and play your Plex music.
Enable the supplied DataTypes so Amiga programs can use the card to
decode JPEG, PNG, WebP, MP3, FLAC and Ogg Vorbis where supported.

Use ZZTop to line up the native picture, adjust the ZZ9000AX mixer and
check the board from Workbench. You can install firmware without pulling
the microSD card or restore a saved boot image while the card still boots.
On supported Zorro III setups, launch AAR apps from a Workbench icon or
the Shell with aar-run.

{read_highlights(drivers_highlights, version)}

Installation

Use the matching firmware from zz9000-firmware.lha. Unpack this archive on
the Amiga, open ZZ9000Installer/Install ZZ9000, and reboot after installation.
If you are switching from XACP, back up your setup and replace both the
firmware and drivers. Do not mix the two sets.

Licence and corresponding drivers source:
{drivers_url}/tree/{tag}
The tagged sdk/SDK_REF selects the SDK and AmiSSL build inputs:
{firmware_url}/tree/{tag}
Release notes:
{drivers_url}/releases/tag/{tag}
"""
    firmware_readme = readme("Boot images for the ZZ9000 card", uploader,
                             version, "MNT ZZ9000 or ZZ9500CX", firmware_body)
    drivers_readme = readme("Drivers and tools for the ZZ9000 card", uploader,
                            version, "MNT ZZ9000, matching firmware", drivers_body)

    verify_sdk_pin(tag)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        work = Path(temp)
        variants = work / "variants"
        firmware = work / FIRMWARE
        lha_name = f"{DRIVERS}-{tag}.lha"
        download(FIRMWARE, tag, variants, f"{FIRMWARE}-{tag}-*.zip")
        unpack_firmware(variants, tag, firmware)
        download(DRIVERS, tag, work, lha_name)

        staging = work / "upload"
        staging.mkdir()
        (firmware / "README.txt").write_bytes(firmware_body.encode("ascii"))
        create_firmware_lha(work)
        (work / lha_name).rename(staging / f"{DRIVERS}.lha")
        (staging / f"{FIRMWARE}.readme").write_bytes(firmware_readme)
        (staging / f"{DRIVERS}.readme").write_bytes(drivers_readme)
        staging.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", help="published release tag, vX.Y.Z")
    parser.add_argument("--uploader", required=True, help="Aminet contact email address")
    parser.add_argument("--firmware-highlights", type=Path, required=True,
                        help="ASCII firmware highlights file, one item per line")
    parser.add_argument("--drivers-highlights", type=Path, required=True,
                        help="ASCII drivers highlights file, one item per line")
    parser.add_argument("--output", type=Path, required=True, help="new upload directory")
    args = parser.parse_args()
    if not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", args.tag):
        parser.error("tag must be vX.Y.Z, without a prerelease suffix")
    if not re.fullmatch(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}", args.uploader):
        parser.error("--uploader must be a plain email address")
    try:
        stage(args.tag, args.uploader, args.output, args.firmware_highlights,
              args.drivers_highlights)
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"Aminet staging failed: {exc}\n")
    print(f"Aminet upload files staged in {args.output}")


if __name__ == "__main__":
    main()
