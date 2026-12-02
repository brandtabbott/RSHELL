#!/usr/bin/env python3
"""Drive RSHELL with a script of commands, printing what comes back with
timestamps so streaming behaviour is visible.

Usage: rsh-test.py HOST PORT 'cmd1' 'cmd2' ...
  A step of the form '@wait N' just waits N seconds while still reading.
  A step of the form '@raw TEXT' sends TEXT as-is (Python escapes allowed,
  e.g. '@raw \\x03' for Ctrl-C), without waiting for a prompt.
"""
import re
import socket
import sys
import time

host, port, steps = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
s = socket.create_connection((host, port), timeout=10)
s.settimeout(0.1)
t0 = time.time()
buf = b""
PROMPT = re.compile(rb"[A-Z]:\\[^\r\n>]*>$")


def pump(seconds, until_prompt=False):
    global buf
    end = time.time() + seconds
    while time.time() < end:
        try:
            data = s.recv(4096)
        except socket.timeout:
            continue
        if not data:
            print(f"[{time.time()-t0:6.2f}] <connection closed>")
            return False
        buf += data
        for line in data.decode("cp437").replace("\r", "").split("\n"):
            if line:
                print(f"[{time.time()-t0:6.2f}] {line}")
        if until_prompt and PROMPT.search(buf.rstrip(b" ")):
            buf = b""
            return True
    return True


pump(3, until_prompt=True)
for step in steps:
    if step.startswith("@wait "):
        pump(float(step.split()[1]))
        continue
    if step.startswith("@raw "):
        raw = step[5:].encode().decode("unicode_escape").encode("latin-1")
        print(f"[{time.time()-t0:6.2f}] >>> raw {raw!r}")
        s.sendall(raw)
        continue
    print(f"[{time.time()-t0:6.2f}] >>> {step}")
    s.sendall(step.encode() + b"\r\n")
    if not pump(30, until_prompt=True):
        break
s.close()
