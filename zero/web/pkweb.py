#!/usr/bin/env python3
"""
pkweb - pi-keyboard web interface backend.

Lightweight stdlib-only HTTP server talking to pkdaemon over its unix
control socket. Serves the static UI and a JSON API. Admin actions
(mode switch, config writes, daemon restart, firmware update) require
the bearer token stored in /etc/pi-keyboard/web-token when that file
exists; read-only endpoints are open on the LAN.

Privacy: this service never sees key contents, only daemon counters.
"""
import hashlib
import hmac
import json
import os
import re
import socket
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DAEMON_SOCK_CANDIDATES = ["/run/pi-keyboard/control.sock", "/tmp/pi-keyboard-control.sock"]
PASSWORD_FILE = "/etc/pi-keyboard/web-password"  # sha256 hex of the admin password
DEFAULT_PASSWORD = "changeme"
STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")
UPDATER = "/home/wozt/pi-keyboard/zero/updater/pi_keyboard_flash.py"
FIRMWARE_GLOB = "/tmp/pk_firmware_upload.bin"

update_state = {"running": False, "log": "", "progress": 0, "result": None}


def daemon_sock():
    for path in DAEMON_SOCK_CANDIDATES:
        if os.path.exists(path):
            return path
    return DAEMON_SOCK_CANDIDATES[0]


def daemon_cmd(cmd, timeout=3.0):
    """send one command to the daemon control socket, return raw reply"""
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(timeout)
    try:
        s.connect(daemon_sock())
        s.sendall(cmd.encode() + b"\n")
        chunks = []
        while True:
            try:
                data = s.recv(4096)
            except socket.timeout:
                break
            if not data:
                break
            chunks.append(data)
            if b".\n" in data or sum(len(c) for c in chunks) > 6000:
                break
        return b"".join(chunks).decode(errors="replace")
    finally:
        s.close()


def kv_parse(text):
    out = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def password_hash(password):
    return hashlib.sha256(password.encode()).hexdigest()


def stored_hash():
    try:
        with open(PASSWORD_FILE) as f:
            return f.read().strip()
    except OSError:
        return password_hash(DEFAULT_PASSWORD)


def check_password(pw):
    return hmac.compare_digest(password_hash(pw), stored_hash())


def get_status():
    try:
        raw = daemon_cmd("STATUS")
        data = kv_parse(raw)
        data["_daemon"] = "ok"
    except Exception as e:
        data = {"_daemon": "offline", "_error": str(e)}
    data["_uptime_host"] = int(time.time())
    return data


def get_config():
    try:
        raw = daemon_cmd("GETCONF")
        return kv_parse(raw)
    except Exception:
        return {}


def run_update(path):
    st = update_state
    st["running"] = True
    st["log"] = ""
    st["progress"] = 0
    st["result"] = None
    try:
        proc = subprocess.Popen(
            ["python3", UPDATER, "--port", "/dev/serial0", "--baud", "115200", "update", path],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        for line in proc.stdout:
            st["log"] += line
            m = re.search(r"(\d+)%", line)
            if m:
                st["progress"] = int(m.group(1))
            if len(st["log"]) > 20000:
                st["log"] = st["log"][-20000:]
        proc.wait()
        st["progress"] = 100 if proc.returncode == 0 else st["progress"]
        st["result"] = "ok" if proc.returncode == 0 else "error rc=%d" % proc.returncode
    except Exception as e:
        st["result"] = "error: %s" % e
    finally:
        st["running"] = False


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _json(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _static(self, path):
        if path in ("/", "/index.html"):
            path = "/index.html"
        safe = os.path.normpath(path).lstrip("/")
        if safe.startswith(".."):
            self.send_error(403)
            return
        full = os.path.join(STATIC_DIR, safe)
        if not os.path.isfile(full):
            self.send_error(404)
            return
        ctype = {".html": "text/html", ".css": "text/css", ".js": "application/javascript",
                 ".svg": "image/svg+xml"}.get(os.path.splitext(full)[1], "application/octet-stream")
        with open(full, "rb") as f:
            body = f.read()
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _authorized(self):
        auth = self.headers.get("Authorization", "")
        return auth.startswith("Bearer ") and check_password(auth[7:])

    def _read_body(self):
        length = int(self.headers.get("Content-Length", 0) or 0)
        return self.rfile.read(length) if length else b""

    def do_GET(self):
        path = self.path.split("?")[0]
        if path == "/api/auth-check":
            if not self._authorized():
                return self._json({"error": "unauthorized"}, 401)
            return self._json({"ok": True,
                               "default": stored_hash() == password_hash(DEFAULT_PASSWORD)})
        if path.startswith("/api/") and not self._authorized():
            return self._json({"error": "unauthorized"}, 401)
        if path == "/api/status":
            self._json(get_status())
        elif path == "/api/config":
            self._json(get_config())
        elif path == "/api/logs":
            try:
                out = subprocess.check_output(
                    ["journalctl", "-u", "pkdaemon", "-n", "80", "--no-pager", "-o", "short"],
                    text=True, stderr=subprocess.DEVNULL)
            except Exception as e:
                out = "journal unavailable: %s" % e
            self._json({"log": out})
        elif path == "/api/update-status":
            self._json(update_state)
        elif path == "/api/auth-needed":
            self._json({"default_password": stored_hash() == password_hash(DEFAULT_PASSWORD)})
        else:
            self._static(path)

    def do_POST(self):
        path = self.path.split("?")[0]
        if path == "/api/login":
            body = json.loads(self._read_body() or b"{}")
            if check_password(body.get("password", "")):
                self._json({"ok": True,
                            "default": stored_hash() == password_hash(DEFAULT_PASSWORD)})
            else:
                self._json({"error": "mot de passe incorrect"}, 401)
            return
        if path == "/api/mode":
            if not self._authorized():
                return self._json({"error": "unauthorized"}, 401)
            body = json.loads(self._read_body() or b"{}")
            mode = body.get("mode", "")
            if mode not in ("wired", "wireless", "both"):
                return self._json({"error": "bad mode"}, 400)
            reply = daemon_cmd("SETMODE " + mode)
            self._json({"reply": reply.strip()})
        elif path == "/api/config":
            if not self._authorized():
                return self._json({"error": "unauthorized"}, 401)
            body = json.loads(self._read_body() or b"{}")
            results = {}
            for key, val in body.items():
                if not re.match(r"^[a-z_0-9]+$", key) or "\n" in str(val):
                    results[key] = "rejected"
                    continue
                reply = daemon_cmd("SET %s=%s" % (key, val))
                results[key] = reply.strip()
            self._json(results)
        elif path == "/api/password":
            if not self._authorized():
                return self._json({"error": "unauthorized"}, 401)
            body = json.loads(self._read_body() or b"{}")
            new = body.get("new", "")
            current = body.get("current", "")
            if not check_password(current):
                return self._json({"error": "mot de passe actuel incorrect"}, 403)
            if len(new) < 4:
                return self._json({"error": "mot de passe trop court (min 4)"}, 400)
            if new == current:
                return self._json({"error": "le nouveau mot de passe doit etre different"}, 400)
            os.makedirs("/etc/pi-keyboard", exist_ok=True)
            tmp = PASSWORD_FILE + ".tmp"
            with open(tmp, "w") as f:
                f.write(password_hash(new))
            os.chmod(tmp, 0o600)
            os.rename(tmp, PASSWORD_FILE)
            self._json({"result": "OK"})
        elif path == "/api/daemon/restart":
            if not self._authorized():
                return self._json({"error": "unauthorized"}, 401)
            try:
                subprocess.Popen(["systemctl", "restart", "pkdaemon"])
                self._json({"result": "restarting"})
            except Exception as e:
                self._json({"error": str(e)}, 500)
        elif path == "/api/pico/update":
            if not self._authorized():
                return self._json({"error": "unauthorized"}, 401)
            if update_state["running"]:
                return self._json({"error": "update already running"}, 409)
            data = self._read_body()
            if len(data) < 1000 or len(data) > 2 * 1024 * 1024:
                return self._json({"error": "bad firmware size"}, 400)
            with open(FIRMWARE_GLOB, "wb") as f:
                f.write(data)
            threading.Thread(target=run_update, args=(FIRMWARE_GLOB,), daemon=True).start()
            self._json({"result": "started"})
        else:
            self.send_error(404)


def main():
    port = int(os.environ.get("PKWEB_PORT", "8080"))
    server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    print("pkweb listening on :%d" % port)
    server.serve_forever()


if __name__ == "__main__":
    main()
