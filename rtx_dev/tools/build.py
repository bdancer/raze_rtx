# Builds the game and fails loudly. Filtering the build output for the word
# "error" and echoing success regardless hid two builds that never ran, so the
# game under test was an older binary than the source being reasoned about.
import os
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))  # the repo root; build/, gamedata/, sdk/ sit in it, git-ignored
EXE = os.path.join(ROOT, "build", "Release", "raze.exe")


SHADER_OUT = os.path.join(ROOT, "build", "Release", "shaders_d3d12")


def newest_source():
    """Newest C++ source. Shaders are excluded deliberately: they are copied to
    the output and compiled at runtime, so editing one does not relink the exe
    and comparing it against the exe reports a stale build that is not."""
    newest, path = 0, None
    for base in (os.path.join(ROOT, "source"),):
        for root, _d, files in os.walk(base):
            for fn in files:
                if fn.rsplit(".", 1)[-1].lower() not in ("cpp", "h"):
                    continue
                p = os.path.join(root, fn)
                m = os.path.getmtime(p)
                if m > newest:
                    newest, path = m, p
    return newest, path


def stale_shaders():
    """Shaders whose copy in the output is older than the source."""
    out = []
    for root, _d, files in os.walk(os.path.join(ROOT, "source")):
        for fn in files:
            if not fn.lower().endswith(".hlsl"):
                continue
            src = os.path.join(root, fn)
            dst = os.path.join(SHADER_OUT, fn)
            if not os.path.exists(dst) or os.path.getmtime(dst) < os.path.getmtime(src):
                out.append(fn)
    return out


def main():
    before = os.path.getmtime(EXE) if os.path.exists(EXE) else 0
    r = subprocess.run(["cmake", "--build", os.path.join(ROOT, "build"),
                        "--config", "Release", "--target", "raze", "raze_pk3", "--", "-m", "-v:m"],
                       cwd=ROOT, capture_output=True, text=True)
    out = r.stdout + r.stderr
    if r.returncode != 0:
        print(out[-4000:])
        print("BUILD FAILED (exit %d)" % r.returncode)
        return 1

    bad = stale_shaders()
    if bad:
        print("BUILD STALE: shader(s) not copied to the output: %s" % ", ".join(bad))
        return 2

    src_time, src_path = newest_source()
    exe_time = os.path.getmtime(EXE)
    if exe_time < src_time:
        print("BUILD STALE: %s is newer than raze.exe" % os.path.relpath(src_path, ROOT))
        print("  source %s  exe %s" % (time.ctime(src_time), time.ctime(exe_time)))
        return 2
    print("build ok: raze.exe %s%s" % (time.ctime(exe_time),
                                       "" if exe_time > before else "  (unchanged)"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
