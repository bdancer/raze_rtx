# The lighting and texture editor's backend.
#
# Serves the map plan to a browser and relays edits to the running game. It is
# deliberately thin: every operation is a call into rtxlink, which the MCP
# server also uses, so the editor and the assistant drive the game the same
# way.
#
# Run: uv run --with pillow tools/lighted.py     then open http://127.0.0.1:8765
import io
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rtxlink

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = int(os.environ.get("RTX_EDITOR_PORT", "8765"))

# The level is large and does not change while a map is loaded, so it is read
# once and re-read only when the map does.
_cache = {"map": None, "level": None}
_lock = threading.Lock()


def level_for(map_name):
    with _lock:
        if _cache["map"] != map_name or _cache["level"] is None:
            _cache["level"] = rtxlink.level()
            _cache["map"] = map_name
        return _cache["level"]


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass                      # the console belongs to the game's output

    # ---------------------------------------------------------------- utils
    def _send(self, code, body, ctype="application/json", extra=None):
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
        elif isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _body(self):
        n = int(self.headers.get("Content-Length", 0))
        return json.loads(self.rfile.read(n) or b"{}")

    def _fail(self, e):
        self._send(503, {"error": str(e)})

    # ------------------------------------------------------------------ GET
    def do_GET(self):
        path = self.path.split("?", 1)[0]
        try:
            if path in ("/", "/index.html"):
                with open(os.path.join(HERE, "editor.html"), "rb") as f:
                    return self._send(200, f.read(), "text/html; charset=utf-8")
            if path == "/api/state":
                return self._send(200, rtxlink.state())
            if path == "/api/level":
                st = rtxlink.state()
                lv = level_for(st.get("map"))
                return self._send(200, lv)
            if path == "/api/overrides":
                return self._send(200, rtxlink.overrides())
            if path == "/api/frame.jpg":
                img = rtxlink.frame(0.5)
                if img is None:
                    return self._send(503, {"error": "game window not found"})
                buf = io.BytesIO()
                img.save(buf, format="JPEG", quality=70)
                return self._send(200, buf.getvalue(), "image/jpeg")
        except rtxlink.NotRunning as e:
            return self._fail(e)
        except Exception as e:
            return self._send(500, {"error": repr(e)})
        self._send(404, {"error": "no " + path})

    # ----------------------------------------------------------------- POST
    def do_POST(self):
        path = self.path.split("?", 1)[0]
        try:
            b = self._body()
            if path == "/api/emissive":
                rtxlink.set_material(b["name"], float(b["emissive"]),
                                     tuple(b.get("tint", (1, 1, 1))), bool(b.get("full", False)))
            elif path == "/api/surface":
                rtxlink.set_surface(b["name"], float(b["metallic"]), float(b["roughness"]))
            elif path == "/api/clear":
                rtxlink.clear(b["name"])
            elif path == "/api/save":
                rtxlink.save()
            elif path == "/api/cvar":
                rtxlink.cvar(b["name"], b["value"])
            elif path == "/api/place":
                rtxlink.place(int(b["sector"]), float(b["x"]), float(b["y"]), b.get("yaw"))
            elif path == "/api/freeze":
                rtxlink.freeze(bool(b.get("on", True)))
            elif path == "/api/step":
                rtxlink.step(int(b.get("tics", 1)))
            else:
                return self._send(404, {"error": "no " + path})
            return self._send(200, {"ok": True})
        except rtxlink.NotRunning as e:
            return self._fail(e)
        except Exception as e:
            return self._send(500, {"error": repr(e)})


def main():
    if rtxlink.window() is None:
        print("note: no Raze window found yet - start the game and reload the page")
    srv = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    print("RTX lighting editor on http://127.0.0.1:%d  (Ctrl+C to stop)" % PORT)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
