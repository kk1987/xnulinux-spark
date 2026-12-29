#!/usr/bin/env python3
"""Have the hosted macOS give its NFS delegations back, before mac-pause parks it. Root.

A paused macOS cannot answer a recall: the first write, rename or delete here of a file it holds a delegation on waited
for the lease to run out (93 s measured, 2026-12-29), and then macOS had lost all its open files on the shares. Opening
each such file for writing with O_NONBLOCK starts the recall and does not wait for it; no new delegations are given
meanwhile (fs.leases-enable, put back at the end). Finds files by inode number with btrfs-progs, so the shares have to
be on btrfs. Exit 1: some were still out after WAIT s.
"""
import glob, os, re, subprocess, sys, time
GUEST, ROOT, WAIT = "192.168.77.77", "/home", 3.0
LEASES = "/proc/sys/fs/leases-enable"

def delegations():
    """(inode, name) of each file delegation of the guest's"""
    r = set()
    for c in glob.glob("/proc/fs/nfsd/clients/*"):
        try:
            if GUEST not in open(c + "/info").read():
                continue
            for l in open(c + "/states", errors="replace"):
                m = re.search(r'type: deleg.*superblock: "[0-9a-f]+:[0-9a-f]+:(\d+)".*filename: "(.*)"', l)
                if m:
                    r.add((int(m[1]), m[2]))
        except OSError:
            pass
    return r

def recall(ino):
    out = subprocess.run(["btrfs", "inspect-internal", "inode-resolve", str(ino), ROOT], capture_output=True, text=True).stdout
    for p in out.splitlines()[:1]:
        try:
            if os.path.isfile(p) and not os.path.islink(p):
                os.close(os.open(p, os.O_WRONLY | os.O_NONBLOCK | os.O_NOFOLLOW))
        except OSError:	# EWOULDBLOCK: the recall is on its way
            pass

was = open(LEASES).read()
open(LEASES, "w").write("0")
try:
    end, asked, n = time.time() + WAIT, set(), None
    while (d := delegations()):
        n = len(d) if n is None else n
        for ino, _ in d - asked:
            recall(ino)
        asked |= d
        if time.time() > end:
            print(f"mac-pause: {len(d)} of {n} NFS delegations not given back, e.g. {sorted(d)[0][1]}", file=sys.stderr)
            sys.exit(1)
        time.sleep(0.02)
    if n:
        print(f"mac-pause: {n} NFS delegations given back")
finally:
    open(LEASES, "w").write(was)
