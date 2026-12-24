#!/usr/bin/env python3
"""Event-driven bidirectional clipboard bridge between Wayland host and xnulinux macOS guest.

Listens strictly on 192.168.77.1:19877 (xnu0). Uses `wl-paste --watch` on the Linux side
so idle CPU is 0% and copies propagate immediately. Supports UTF-8 text and PNG images.
"""

import glob
import hashlib
import os
import socket
import struct
import subprocess
import sys
import threading
import time

BIND_HOST = os.environ.get("XNU_CLIP_HOST", "192.168.77.1")
BIND_PORT = int(os.environ.get("XNU_CLIP_PORT", "19877"))
MAX_BYTES = 32 * 1024 * 1024
KIND_TEXT = 1
KIND_PNG = 2

state_lock = threading.Lock()
last_hash = b""
clients = []
clients_lock = threading.Lock()


def wayland_env():
    env = os.environ.copy()
    rt = env.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    env["XDG_RUNTIME_DIR"] = rt
    disp = env.get("WAYLAND_DISPLAY")
    if disp and os.path.exists(os.path.join(rt, disp)):
        return env
    socks = sorted(glob.glob(os.path.join(rt, "wayland-*")))
    socks = [s for s in socks if not s.endswith(".lock")]
    if socks:
        env["WAYLAND_DISPLAY"] = os.path.basename(socks[0])
    return env


def recv_exact(conn, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf.extend(chunk)
    return bytes(buf)


def send_frame(conn, kind, data):
    hdr = struct.pack("!BI", kind, len(data))
    conn.sendall(hdr)
    if data:
        conn.sendall(data)


def broadcast(kind, data):
    dead = []
    with clients_lock:
        targets = list(clients)
    for c in targets:
        try:
            send_frame(c, kind, data)
        except OSError:
            dead.append(c)
    if dead:
        with clients_lock:
            for c in dead:
                if c in clients:
                    clients.remove(c)
                try:
                    c.close()
                except OSError:
                    pass


def read_host_clipboard(env):
    try:
        r = subprocess.run(
            ["wl-paste", "--list-types"],
            env=env,
            capture_output=True,
            timeout=2,
        )
    except Exception:
        return None, None
    if r.returncode != 0:
        return None, None
    types = [t.strip() for t in r.stdout.decode("utf-8", "ignore").splitlines() if t.strip()]
    if "image/png" in types:
        kind, mime = KIND_PNG, "image/png"
    elif "text/plain;charset=utf-8" in types:
        kind, mime = KIND_TEXT, "text/plain;charset=utf-8"
    elif "text/plain" in types:
        kind, mime = KIND_TEXT, "text/plain"
    elif "UTF8_STRING" in types:
        kind, mime = KIND_TEXT, "UTF8_STRING"
    else:
        return None, None
    try:
        d = subprocess.run(
            ["wl-paste", "--no-newline", "--type", mime],
            env=env,
            capture_output=True,
            timeout=3,
        )
    except Exception:
        return None, None
    if d.returncode != 0 or not d.stdout or len(d.stdout) > MAX_BYTES:
        return None, None
    return kind, d.stdout


def write_host_clipboard(kind, data):
    global last_hash
    env = wayland_env()
    mime = "image/png" if kind == KIND_PNG else "text/plain;charset=utf-8"
    h = hashlib.sha256(bytes([kind]) + data).digest()
    with state_lock:
        if h == last_hash:
            return
        last_hash = h
    try:
        p = subprocess.Popen(
            ["wl-copy", "--type", mime],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        p.communicate(data, timeout=3)
    except Exception as e:
        print(f"xnu-clipd: wl-copy failed: {e}", file=sys.stderr, flush=True)


def host_watcher():
    global last_hash
    while True:
        env = wayland_env()
        if not env.get("WAYLAND_DISPLAY"):
            time.sleep(2)
            continue
        try:
            proc = subprocess.Popen(
                ["wl-paste", "--watch", "echo", "CHANGED"],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                env=env,
                text=True,
                bufsize=1,
            )
            for _line in proc.stdout:
                kind, data = read_host_clipboard(env)
                if not data:
                    continue
                h = hashlib.sha256(bytes([kind]) + data).digest()
                with state_lock:
                    if h == last_hash:
                        continue
                    last_hash = h
                broadcast(kind, data)
            proc.wait()
        except Exception as e:
            print(f"xnu-clipd: watcher error: {e}", file=sys.stderr, flush=True)
        time.sleep(1)


def handle_client(conn, addr):
    print(f"xnu-clipd: guest connected from {addr[0]}:{addr[1]}", flush=True)
    with clients_lock:
        clients.append(conn)
    try:
        while True:
            hdr = recv_exact(conn, 5)
            if not hdr:
                break
            kind, length = struct.unpack("!BI", hdr)
            if length > MAX_BYTES or kind not in (KIND_TEXT, KIND_PNG):
                break
            data = recv_exact(conn, length) if length else b""
            if data is None:
                break
            write_host_clipboard(kind, data)
    except OSError:
        pass
    finally:
        with clients_lock:
            if conn in clients:
                clients.remove(conn)
        try:
            conn.close()
        except OSError:
            pass
        print(f"xnu-clipd: guest disconnected", flush=True)


def main():
    t = threading.Thread(target=host_watcher, daemon=True)
    t.start()
    while True:
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            srv.bind((BIND_HOST, BIND_PORT))
            srv.listen(4)
            print(f"xnu-clipd: listening on {BIND_HOST}:{BIND_PORT}", flush=True)
            while True:
                conn, addr = srv.accept()
                conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                threading.Thread(target=handle_client, args=(conn, addr), daemon=True).start()
        except OSError as e:
            print(f"xnu-clipd: bind {BIND_HOST}:{BIND_PORT} failed ({e}); retrying in 2s", file=sys.stderr, flush=True)
            try:
                srv.close()
            except OSError:
                pass
            time.sleep(2)


if __name__ == "__main__":
    main()
