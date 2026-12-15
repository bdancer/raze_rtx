# Logs the running game's frame cost once a second, so a slowdown can be traced
# back to the moment it started and to what was going on then.
#
#   uv run --no-project tools/perf_log.py [out.csv]      (Ctrl+C or the game quitting ends it)
#
# Columns: time, map, x, y, frozen, editor open, selected surface, frame ms,
# CPU ms (whole frame), capture ms, GPU accel/trace ms, captured triangles.
import csv
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rtxlink

out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(rtxlink.ROOT, "selftest_out", "perf_log.csv")
with open(out, "a", newline="") as f:
    w = csv.writer(f)
    if f.tell() == 0:
        w.writerow(["time", "map", "x", "y", "frozen", "editor", "selected", "frame_ms", "cpu_ms", "capture_ms",
                    "gpu_accel_ms", "gpu_trace_ms", "tris"])
    misses = 0
    while misses < 30:
        try:
            s = rtxlink.state(max_age=5)
            misses = 0
        except Exception:
            misses += 1
            time.sleep(1)
            continue
        sc, sel = s.get("scene") or {}, s.get("selection") or {}
        selected = ";".join(x.get("key", "") for x in sel.get("selected") or [])
        w.writerow([time.strftime("%H:%M:%S"), s.get("map"), round(s["pos"][0]), round(s["pos"][1]), s.get("frozen"),
                    sel.get("editor_open"), selected, sc.get("frame_ms"), (sc.get("frame_split") or {}).get("cpu"),
                    (sc.get("cpu_ms") or {}).get("capture"), (sc.get("gpu_ms") or {}).get("accel"),
                    (sc.get("gpu_ms") or {}).get("trace"), sc.get("captured_tris")])
        f.flush()
        time.sleep(1)
