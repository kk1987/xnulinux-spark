#!/usr/bin/env python3
"""Moves files the hosted macOS deletes from the shared folders into this user's Trash.

macOS has no Trash on a network volume, so the xnulinux Toolbox menu bar app takes Finder's Cmd-Delete there and asks this
service instead. Listens on 192.168.77.1:3244 for the guest only. One JSON line in, one out:

    {"trash": ["Downloads/a.txt", "code/x/y"]}   ->   {"ok": true, "trashed": 2}
                                                      {"ok": false, "trashed": 1, "error": "code/x/y: No such file"}

A path is <share>/<path in it>. The shares are the bind mounts under /home/xnulinux-shares in /etc/fstab, the same list
the guest sees; files are moved from the directory behind the mount, because a rename across mounts fails. A share
itself can't be trashed, and no symlink is followed on the way to a file, so nothing outside the shares is reachable.
Only a rename is ever done: a file on another filesystem than the Trash is refused, not copied or deleted.
"""

import json
import os
import socket
import sys
import threading
import time
import unicodedata
from urllib.parse import quote

HOST = os.environ.get("XNU_TRASH_HOST", "192.168.77.1")
PORT = int(os.environ.get("XNU_TRASH_PORT", "3244"))
GUEST = os.environ.get("XNU_TRASH_GUEST", "192.168.77.77")
SHARES = os.environ.get("XNU_TRASH_SHARES", "/home/xnulinux-shares")
FSTAB = os.environ.get("XNU_TRASH_FSTAB", "/etc/fstab")
TRASH = os.path.join(os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share"), "Trash")
MAX_REQUEST = 16 * 1024 * 1024
DIR = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC

lock = threading.Lock()


def shares():
    """{name: directory behind the bind mount}, read at every request so that a new share needs no restart."""
    found = {}
    with open(FSTAB) as f:
        for line in f:
            fields = line.split()
            if len(fields) < 4 or fields[0].startswith("#") or "bind" not in fields[3].split(","):
                continue
            source, mount = (x.replace("\\040", " ") for x in fields[:2])
            if os.path.dirname(mount) == SHARES:
                found[os.path.basename(mount)] = source
    return found


def real_name(fd, name):
    """The entry of directory fd that macOS means by name: it may spell accents and kana decomposed."""
    try:
        os.lstat(name, dir_fd=fd)
        return name
    except FileNotFoundError:
        want = unicodedata.normalize("NFC", name)
        same = [n for n in os.listdir(fd) if unicodedata.normalize("NFC", n) == want]
        if len(same) != 1:
            raise
        return same[0]


def trash(path, table):
    parts = path.split("/")
    if len(parts) < 2 or any(p in ("", ".", "..") or "\0" in p for p in parts):
        raise ValueError("not a file in a share")
    if parts[0] not in table:
        raise ValueError("no such share")
    where = table[parts[0]]
    fd = os.open(where, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in parts[1:-1]:
            part = real_name(fd, part)
            down = os.open(part, DIR, dir_fd=fd)
            os.close(fd)
            fd = down
            where = os.path.join(where, part)
        name = real_name(fd, parts[-1])
        move(fd, name, os.path.join(where, name))
    finally:
        os.close(fd)


def move(fd, name, original):
    """The freedesktop.org Trash: reserve a name with its .trashinfo, then rename the file in."""
    files, info = os.path.join(TRASH, "files"), os.path.join(TRASH, "info")
    for d in (files, info):
        os.makedirs(d, mode=0o700, exist_ok=True)
    text = f"[Trash Info]\nPath={quote(os.fsencode(original))}\nDeletionDate={time.strftime('%Y-%m-%dT%H:%M:%S')}\n"
    stem, ext = os.path.splitext(name)
    n = 1
    while True:
        target = name if n == 1 else f"{stem}.{n}{ext}"
        n += 1
        if os.path.lexists(os.path.join(files, target)):
            continue
        note = os.path.join(info, target + ".trashinfo")
        try:
            out = os.open(note, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o600)
        except FileExistsError:
            continue
        break
    try:
        with os.fdopen(out, "w") as f:
            f.write(text)
        os.rename(name, os.path.join(files, target), src_dir_fd=fd)
    except BaseException:
        os.unlink(note)
        raise


def handle(line):
    try:
        paths = json.loads(line)["trash"]
        if not isinstance(paths, list) or not all(isinstance(p, str) for p in paths):
            raise TypeError
    except (ValueError, KeyError, TypeError):
        return {"ok": False, "trashed": 0, "error": "bad request"}
    done, errors = 0, []
    with lock:
        table = shares()
        for path in paths:
            try:
                trash(path, table)
                done += 1
            except (OSError, ValueError) as e:
                errors.append(f"{path}: {getattr(e, 'strerror', None) or e}")
    print(f"xnu-trashd: {done} of {len(paths)} moved to the Trash", *errors, sep="\n  ", flush=True)
    reply = {"ok": not errors, "trashed": done}
    if errors:
        reply["error"] = "\n".join(errors[:5]) + (f"\n+{len(errors) - 5}" if len(errors) > 5 else "")
    return reply


def serve(conn):
    with conn:
        conn.settimeout(10)
        try:
            with conn.makefile("rb") as f:
                line = f.readline(MAX_REQUEST)
            if line.endswith(b"\n"):
                conn.sendall(json.dumps(handle(line)).encode() + b"\n")
        except OSError as e:
            print(f"xnu-trashd: {e}", file=sys.stderr, flush=True)


def main():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.setsockopt(socket.IPPROTO_IP, getattr(socket, "IP_FREEBIND", 15), 1)  # xnu0 is only there while macOS runs
    srv.bind((HOST, PORT))
    srv.listen(8)
    while True:
        conn, peer = srv.accept()
        if peer[0] != GUEST:
            conn.close()
            continue
        threading.Thread(target=serve, args=(conn,), daemon=True).start()


if __name__ == "__main__":
    main()
