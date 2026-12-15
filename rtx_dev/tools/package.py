"""Puts the built game in D:/releases/raze-rtx as a folder and a zip.

    uv run --no-project tools/package.py [--out DIR]     # then --upload, once it has been looked at
    uv run --no-project tools/package.py --upload        # the zip already there -> dn.bnblab.io/<zip>, not linked

Packs build/Release as it stands (build first with tools/build.py). The map
edits go with it - materials, per-level lighting, emission textures - and so
do the settings they were made under (SETTINGS): with the engine's defaults
d3d12_rt_emissive is 100, not 1, and every lamp is a hundred times too bright.

Never packed: game data and the HD pack. rtx/sky.pfm is Duke's own E1 skyline,
upscaled: the user said it goes in (2026-12-14); without it that sky is blurred.
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]  # the workspace: raze/, build/, gamedata/
REL = ROOT / "build" / "Release"
VERSION = "0.1.0"
NAME = "raze-rtx-%s-win64" % VERSION
HOST, WEB, URL = "advanstage", "/var/www/dn", "https://dn.bnblab.io"

FILES = ["raze.exe", "raze.pk3", "zmusiclite.dll", "openal32.dll", "libsndfile-1.dll",
         "dxcompiler.dll", "dxil.dll", "raze_rtx_dlss.dll"]     # NVIDIA's nvngx_dlssd.dll: the launcher downloads it
# classtiles: which tiles belong to an effect, so the DukeFire*/DukeExplosion* edits find them all.
RTX = ["materials.txt", "levels.txt", "classtiles.txt", "sky_E2.pfm",
       "sky.pfm", "sky_backgrounds.txt"]      # the E1 skyline, and the levels it is for

# A portable ini: the settings stay in this folder and an installed Raze keeps its own.
SETTINGS = """[GlobalSettings]
vid_preferbackend=4
vid_fullscreen=true
vid_vsync=true
vid_maxfps=60
hw_models=true
d3d12_rt=true
d3d12_rt_auto_emissive=0

[Duke.ConsoleVariables]
hw_lightmode=1
d3d12_rt_emissive=1
d3d12_rt_bounces=2
d3d12_rt_clamp=0
d3d12_rt_light_samples=1
d3d12_rt_sky_samples=1
d3d12_rt_gi_boost=1
d3d12_rt_flashlight_cone=35
d3d12_rt_flashlight_power=50370
"""

README = """Raze RTX %s
Duke Nukem 3D, path traced. A fork of the Raze source port by B&B Lab.
Source: https://github.com/bdancer/raze_rtx (branch raze_rtx)
https://dn.bnblab.io

You need
  Windows 10 or 11, 64-bit
  an NVIDIA RTX graphics card with a current driver
  your own copy of Duke Nukem 3D (DUKE3D.GRP). No game data is included.

Start
  1. Unpack anywhere except Program Files: settings are kept in this folder.
  2. Run raze.exe. Steam and GOG copies of the game are found on their own;
     otherwise put DUKE3D.GRP next to raze.exe.
  3. In the launcher, press Download next to "NVIDIA DLSS denoiser" (46 MB, from
     NVIDIA's GitHub, once). Without it the picture is noisy while it moves.
  4. For the HD look, press Download next to "High Resolution Pack" (about 1 GB).
     The displacement, wet ground and emission edits are made for its textures.

In the game
  Tab   the editor: pick a surface, change its material, light or relief
  F6    DLSS on or off

The map edits are in rtx\\: materials.txt (materials, lamps, displacement, rain),
levels.txt (sky and exposure for each level), emission\\ (which pixels glow).
sky.pfm is the game's own city skyline from episode 1, enlarged.

Denoising by NVIDIA DLSS Ray Reconstruction, through raze_rtx_dlss.dll. NVIDIA's
own nvngx_dlssd.dll is not in this package: the launcher downloads it.

Licenses are in licenses\\. Not affiliated with Gearbox, 3D Realms or NVIDIA.
""" % VERSION


def build(out):
    d = out / NAME
    if d.exists():
        shutil.rmtree(d)        # this script's own output, at a fixed path
    (d / "rtx" / "emission").mkdir(parents=True)
    for f in FILES:
        shutil.copy2(REL / f, d / f)
    shutil.copytree(REL / "shaders_d3d12", d / "shaders_d3d12")
    shutil.copytree(REL / "soundfonts", d / "soundfonts")
    for f in RTX:
        shutil.copy2(REL / "rtx" / f, d / "rtx" / f)
    for f in (REL / "rtx" / "emission").glob("*.png"):
        shutil.copy2(f, d / "rtx" / "emission" / f.name)
    (d / "raze_portable.ini").write_text(SETTINGS)
    (d / "README.txt").write_text(README)
    lic = d / "licenses"
    lic.mkdir()
    for f in ["gpl-2.0.txt", "buildlic.txt"]:
        shutil.copy2(ROOT / "raze" / "package" / "common" / f, lic / f)
    shutil.copy2(ROOT / "raze" / "AUTHORS.md", lic / "RAZE-AUTHORS.md")
    shutil.copy2(ROOT / "raze" / "libraries" / "raze_rtx_dlss" / "LICENSE.txt", lic / "RAZE-RTX-DLSS-LICENSE.txt")
    shutil.copy2(ROOT / "sdk" / "DLSS" / "LICENSE.txt", lic / "NVIDIA-DLSS-LICENSE.txt")

    packed = [p.relative_to(d).as_posix() for p in d.rglob("*") if p.is_file()]
    bad = [p for p in packed if p.lower().endswith((".grp", ".pdb", ".log")) or "hrp" in p.lower()]
    assert not bad, bad
    # All of NVIDIA's code stays behind raze_rtx_dlss.dll, out of the GPL program.
    assert b"NVSDK_NGX" not in (d / "raze.exe").read_bytes()
    for f in ["materials.txt", "levels.txt"]:
        assert (d / "rtx" / f).read_bytes() == (REL / "rtx" / f).read_bytes()
    z = Path(shutil.make_archive(str(d), "zip", out, NAME))
    print("%s  %d files\n%s  %.0f MB  sha256 %s" % (d, len(packed), z, z.stat().st_size / 1e6,
                                                   hashlib.sha256(z.read_bytes()).hexdigest()))


def upload(out):
    z = out / (NAME + ".zip")
    subprocess.run(["scp", "-o", "BatchMode=yes", z.name, "%s:%s/" % (HOST, WEB)], cwd=out, check=True)
    there = subprocess.run(["ssh", "-o", "BatchMode=yes", HOST, "sha256sum %s/%s" % (WEB, z.name)],
                           check=True, capture_output=True, text=True).stdout.split()[0]
    if there != hashlib.sha256(z.read_bytes()).hexdigest():
        sys.exit("the uploaded file differs from %s" % z)
    print("%s/%s" % (URL, z.name))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=Path("D:/releases/raze-rtx"))
    ap.add_argument("--upload", action="store_true")
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    upload(a.out) if a.upload else build(a.out)
