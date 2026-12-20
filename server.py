#!/usr/bin/env python3
"""Tiny live-demo server (Python standard library only).
Runs ./pipeline on request and streams its live output to the browser (Server-Sent Events).
Start:  python3 server.py     then open  http://localhost:8000  in Firefox.
"""
import http.server, socketserver, subprocess, os, json, tempfile, shutil, urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = 8000
MODES = {"nobp", "bp", "adapt"}
WORKLOADS = {"steady", "bursty"}

def clamp(v, lo, hi, default):
    try:
        v = int(v)
    except (TypeError, ValueError):
        return default
    return max(lo, min(hi, v))

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):          # keep the terminal quiet
        pass

    def do_GET(self):
        url = urllib.parse.urlparse(self.path)
        if url.path in ("/", "/index.html"):
            self.serve_file("gui.html", "text/html; charset=utf-8")
        elif url.path == "/frame":
            self.serve_file("frame.html", "text/html; charset=utf-8")
        elif url.path == "/demo":
            self.serve_file("demo.html", "text/html; charset=utf-8")
        elif url.path == "/run":
            self.run(urllib.parse.parse_qs(url.query))
        elif url.path == "/runframe":
            self.run_frame(urllib.parse.parse_qs(url.query))
        else:
            self.send_error(404)

    def serve_file(self, name, ctype):
        try:
            with open(os.path.join(HERE, name), "rb") as f:
                body = f.read()
        except OSError:
            self.send_error(404)
            return
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def sse(self, obj, event=None):
        msg = ("event: %s\n" % event if event else "") + "data: %s\n\n" % json.dumps(obj)
        self.wfile.write(msg.encode())
        self.wfile.flush()

    def run(self, q):
        mode = q.get("mode", ["bp"])[0]
        wl = q.get("workload", ["steady"])[0]
        if mode not in MODES or wl not in WORKLOADS:
            self.send_error(400)
            return
        pus = clamp(q.get("process_us", [2000])[0], 500, 6000, 2000)
        items = clamp(q.get("items", [3000])[0], 500, 10000, 3000)
        binary = os.path.join(HERE, "pipeline")
        if not os.path.exists(binary):
            self.send_error(500, "pipeline binary not found - run: make")
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()

        tmp = tempfile.mkdtemp(prefix="pipegui_")
        env = dict(os.environ, PIPE_LIVE="1", PIPE_ITEMS=str(items))
        proc = subprocess.Popen([binary, mode, wl, str(pus), tmp],
                                stdout=subprocess.PIPE, text=True, bufsize=1, env=env, cwd=HERE)
        try:
            for line in proc.stdout:
                p = line.strip().split(",")
                if p[0] == "S" and len(p) == 5:
                    self.sse({"type": "sample", "t": float(p[1]), "depth": int(p[2]),
                              "throttled": int(p[3]), "high": int(p[4])})
                elif p[0] == "E" and len(p) == 4:
                    self.sse({"type": "event", "t": float(p[1]), "kind": p[2], "depth": int(p[3])})
                elif p[0] == "R" and len(p) == 11:
                    self.sse({"type": "result", "mode": p[1], "workload": p[2],
                              "throughput": float(p[3]), "p50": float(p[4]), "p95": float(p[5]),
                              "p99": float(p[6]), "max": float(p[7]), "peak": int(p[8]),
                              "throttles": int(p[9]), "avg_high": float(p[10])})
            self.sse({}, event="done")
        except (BrokenPipeError, ConnectionResetError):
            pass                               # browser closed the page
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            shutil.rmtree(tmp, ignore_errors=True)

def _run_frame(self, q):
    mode = q.get("mode", ["bp"])[0]
    scn = q.get("scenario", ["spikes"])[0]
    if mode not in ("nobp", "bp") or scn not in ("smooth", "spikes", "overload", "intensive"):
        self.send_error(400)
        return
    secs = clamp(q.get("seconds", [10])[0], 5, 20, 10)
    binary = os.path.join(HERE, "framegen")
    if not os.path.exists(binary):
        self.send_error(500, "framegen binary not found - run: make")
        return
    self.send_response(200)
    self.send_header("Content-Type", "text/event-stream")
    self.send_header("Cache-Control", "no-cache")
    self.end_headers()
    tmp = tempfile.mkdtemp(prefix="framegui_")
    env = dict(os.environ, PIPE_LIVE="1")
    proc = subprocess.Popen([binary, mode, scn, str(secs), tmp], stdout=subprocess.PIPE,
                            text=True, bufsize=1, env=env, cwd=HERE)
    try:
        batch = []
        for line in proc.stdout:
            ev = frame_event(line.strip().split(","))
            if ev is None:
                continue
            batch.append(ev)
            # send frames in small batches so the browser is not flooded (120 lines/s)
            if ev["type"] in ("sample", "result", "event") or len(batch) >= 12:
                self.sse(batch)
                batch = []
        if batch:
            self.sse(batch)
        self.sse({}, event="done")
    except (BrokenPipeError, ConnectionResetError):
        pass
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)

Handler.run_frame = _run_frame

def frame_event(p):
    """Turn one output line of ./framegen into a JSON-able dict (or None)."""
    k = p[0]
    if k == "F" and len(p) == 5:
        return {"type": "frame", "t": float(p[1]), "lat": float(p[2]), "iv": float(p[3]), "gen": int(p[4])}
    if k == "X" and len(p) == 2:
        return {"type": "miss", "t": float(p[1])}
    if k == "S" and len(p) == 5:
        return {"type": "sample", "t": float(p[1]), "q1": int(p[2]), "q2": int(p[3]), "throttled": int(p[4])}
    if k == "E" and len(p) == 4:
        return {"type": "event", "t": float(p[1]), "kind": p[2], "depth": int(p[3])}
    if k == "R" and len(p) == 15:
        names = ["mode", "scenario", "lat_p50", "lat_p95", "lat_p99", "lat_max", "fps", "game_fps",
                 "miss_pct", "hitches", "jitter", "low1", "peak_q1", "throttles"]
        d = {"type": "result"}
        for n, v in zip(names, p[1:]):
            d[n] = v if n in ("mode", "scenario") else float(v)
        return d
    return None

class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

if __name__ == "__main__":
    print(f"Open http://localhost:{PORT} in your browser (Ctrl+C to stop)")
    Server(("127.0.0.1", PORT), Handler).serve_forever()
