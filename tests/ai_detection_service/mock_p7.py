#!/usr/bin/env python3
"""Offline mock printer for the AI detection P7 host-coverage tests (no real printer).

One HTTP server on 127.0.0.1 that speaks both host families the print-fail monitor supports:

  Moonraker family (Moonraker / Snapmaker U1)
    GET  /server/webcams/list                  -> webcam list with snapshot_url = <base>/snap.jpg
    GET  /snap.jpg , /webcam/?action=snapshot  -> current frame JPEG
    GET  /printer/objects/query?<one object>   -> print_stats / pause_resume / heater_bed
                                                  (comma-combined queries return empty status)
    POST /printer/gcode/script {script}        -> PAUSE flips state to paused
    GET  /server/info , POST /server/files/upload (upload pre-test for a GUI smoke)

  OctoPrint family (htOctoPrint / htKlipper)
    GET  /api/job                              -> {"state": "Printing"|"Paused"|"Operational"}
    POST /api/job {"command":"pause",...}      -> 204, flips state to paused
    GET  /api/printer                          -> temperature.bed.target
    POST /api/printer/command {"commands":[...]} -> 204
    GET  /api/version , POST /api/files/local  (upload pre-test for a GUI smoke)

Host-type probe modes selected by a path prefix on print_host:
    <base>/nolist      /server/webcams/list 404 -> falls through to /webcam/?action=snapshot
    <base>/norootcam   /webcam 404             -> OctoPrint falls back to the host root "/"
    <base>/html        both routes return a 200 HTML page (must NOT be accepted as a snapshot)

Control endpoints (not logged):
    GET /ctrl/reset?state=printing|paused|complete&frame=flagged|clear[&bed=60]
    GET /ctrl/log      -> the request log (method path key=<X-Api-Key> body=<raw body>)

Every request is appended to <workdir>/requests.log; the tests assert on that log.
"""
import argparse
import json
import os
import shutil
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit, parse_qs


class MockState:
    def __init__(self, workdir, flagged, clear):
        self.workdir = workdir
        self.flagged = flagged
        self.clear = clear
        self.lock = threading.Lock()
        self.state = "printing"
        self.bed_target = 60.0
        self.frame_name = "clear"
        os.makedirs(workdir, exist_ok=True)
        self._apply_frame("clear")
        self.log_path = os.path.join(workdir, "requests.log")
        with open(self.log_path, "w"):
            pass

    def _apply_frame(self, name):
        src = self.flagged if name == "flagged" else self.clear
        shutil.copyfile(src, os.path.join(self.workdir, "frame.jpg"))
        self.frame_name = name

    def reset(self, state, frame, bed):
        with self.lock:
            self.state = state
            self.bed_target = float(bed)
            self._apply_frame(frame)
            with open(self.log_path, "w"):
                pass

    def log(self, line):
        with self.lock:
            with open(self.log_path, "a") as f:
                f.write(line + "\n")

    def read_log(self):
        with self.lock:
            with open(self.log_path, "r") as f:
                return f.read()

    def frame_bytes(self):
        with open(os.path.join(self.workdir, "frame.jpg"), "rb") as f:
            return f.read()


def octo_state(state):
    return {"printing": "Printing", "paused": "Paused", "complete": "Operational"}.get(state, "Operational")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):  # keep stderr quiet
        pass

    def _send(self, code, body=b"", ctype="application/json"):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def _json(self, code, obj):
        self._send(code, json.dumps(obj), "application/json")

    def _read_body(self):
        length = int(self.headers.get("Content-Length", "0") or 0)
        if length <= 0:
            return ""
        return self.rfile.read(length).decode("utf-8", "replace")

    def _log(self, method, raw_path, body=""):
        key = self.headers.get("X-Api-Key", "")
        line = f"{method} {raw_path}" + (f" key={key}" if key else "")
        if body:
            line += f" body={body}"
        self.server.state.log(line)

    def _base_url(self):
        host = self.headers.get("Host") or f"127.0.0.1:{self.server.server_port}"
        return f"http://{host}"

    # ---- dispatch -------------------------------------------------------------------------

    def do_GET(self):
        self._route("GET")

    def do_POST(self):
        self._route("POST")

    def _route(self, method):
        st = self.server.state
        split = urlsplit(self.path)
        raw = self.path
        p = split.path
        q = parse_qs(split.query)
        body = self._read_body() if method == "POST" else ""

        # control endpoints (never logged)
        if p == "/ctrl/log":
            self._send(200, st.read_log(), "text/plain")
            return
        if p == "/ctrl/reset":
            state = q.get("state", ["printing"])[0]
            frame = q.get("frame", ["clear"])[0]
            bed = q.get("bed", ["60"])[0]
            st.reset(state, frame, bed)
            self._json(200, {"ok": True})
            return

        self._log(method, raw, body)

        prefix = ""
        p_norm = p
        for pre in ("/nolist", "/norootcam", "/html"):
            if p == pre or p.startswith(pre + "/"):
                prefix = pre
                p_norm = p[len(pre):] or "/"
                break

        if method == "GET":
            if p_norm == "/server/webcams/list":
                if prefix == "/nolist":
                    self._json(404, {"error": {"code": 404, "message": "not found"}})
                    return
                base = self._base_url()
                self._json(200, {"result": {"webcams": [
                    {"name": "mock", "snapshot_url": base + "/snap.jpg", "stream_url": base + "/stream"},
                ]}})
                return
            if p_norm == "/snap.jpg" or (p_norm == "/webcam/" and q.get("action") == ["snapshot"]):
                if prefix == "/html":
                    self._send(200, "<html><body>login required</body></html>", "text/html")
                    return
                if prefix == "/norootcam":
                    self._send(404, "<html><body>not found</body></html>", "text/html")
                    return
                self._send(200, st.frame_bytes(), "image/jpeg")
                return
            if p_norm == "/":
                if prefix == "/html":
                    self._send(200, "<html><body>login required</body></html>", "text/html")
                    return
                if prefix == "/norootcam":
                    self._send(200, st.frame_bytes(), "image/jpeg")
                    return
                self._send(200, "<html><body>mock printer</body></html>", "text/html")
                return

            if p_norm == "/api/job":
                with st.lock:
                    state = st.state
                self._json(200, {"state": octo_state(state),
                                 "job": {"file": {"name": "cube.gcode"}},
                                 "progress": {"completion": 42.0}})
                return
            if p_norm == "/api/printer":
                with st.lock:
                    bed = st.bed_target
                self._json(200, {"temperature": {
                    "bed": {"actual": 59.5, "offset": 0, "target": bed},
                    "tool0": {"actual": 210.0, "target": 210.0},
                }})
                return
            if p_norm == "/api/version":
                self._json(200, {"api": "0.1", "server": "1.9.0", "text": "OctoPrint 1.9.0"})
                return

            if p_norm == "/printer/objects/query":
                raw_q = split.query
                if not raw_q or "," in raw_q:
                    self._json(200, {"result": {"eventtime": 1.0, "status": {}}})
                    return
                with st.lock:
                    state = st.state
                    bed = st.bed_target
                if raw_q == "print_stats":
                    self._json(200, {"result": {"eventtime": 1.0, "status": {
                        "print_stats": {"filename": "cube.gcode", "state": state, "print_duration": 12.0}}}})
                    return
                if raw_q == "pause_resume":
                    self._json(200, {"result": {"eventtime": 1.0, "status": {
                        "pause_resume": {"is_paused": state == "paused"}}}})
                    return
                if raw_q == "heater_bed":
                    self._json(200, {"result": {"eventtime": 1.0, "status": {
                        "heater_bed": {"temperature": 59.5, "target": bed}}}})
                    return
                self._json(200, {"result": {"eventtime": 1.0, "status": {}}})
                return
            if p_norm == "/server/info":
                self._json(200, {"result": {"moonraker_version": "0.9.5", "klippy_state": "ready"}})
                return

            self._send(404, "not found", "text/plain")
            return

        # POST
        if p_norm == "/api/job":
            try:
                doc = json.loads(body) if body else {}
            except Exception:
                self._send(400, "bad json", "text/plain")
                return
            if doc.get("command") == "pause" and doc.get("action") == "pause":
                with st.lock:
                    st.state = "paused"
                self._send(204)
                return
            self._send(400, "unsupported", "text/plain")
            return
        if p_norm == "/api/printer/command":
            try:
                doc = json.loads(body) if body else {}
            except Exception:
                self._send(400, "bad json", "text/plain")
                return
            for cmd in doc.get("commands", []):
                if isinstance(cmd, str) and cmd.strip() == "M140 S60":
                    pass  # accepted; the log already carries the body
            self._send(204)
            return
        if p_norm == "/printer/gcode/script":
            try:
                doc = json.loads(body) if body else {}
            except Exception:
                self._json(400, {"error": "bad json"})
                return
            script = (doc.get("script") or "").strip()
            if script == "PAUSE":
                with st.lock:
                    st.state = "paused"
            self._json(200, {"result": "ok"})
            return
        if p_norm in ("/server/files/upload", "/api/files/local"):
            self._json(201, {"done": True, "item": {"path": "cube.gcode"}})
            return

        self._send(404, "not found", "text/plain")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=7851)
    ap.add_argument("--workdir", required=True)
    ap.add_argument("--flagged", required=True)
    ap.add_argument("--clear", required=True)
    args = ap.parse_args()

    server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
    server.state = MockState(args.workdir, args.flagged, args.clear)
    print(f"mock_p7 listening on http://127.0.0.1:{args.port} workdir={args.workdir}", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
