"""Runs a test program against two models hosts of the contract's stand-in (SPLIT_40.md 35.10, tools/throttle_server.py),
for tf40_tests split_net (SPLIT_40.md 35.11 and STEERING_40.md 34.4 on the SDK's real HTTP code).

  python -I split_standin.py --server <throttle_server.py> --work <folder> -- <test program and its arguments>

What it does:
  1. Writes one file of 12 MiB (bytes from SHA-256 in counter mode, so every run serves the same file) under
     <work>/standin, the file a test downloads as a model file.
  2. Starts the stand-in on 127.0.0.1 with two hosts, a and b, on ports the system gives (each host one port; their
     rates, delays and corruption are set by the test through POST /_ctl while it runs).
  3. Runs the test program with TF_SPLIT_A and TF_SPLIT_B (the ports), TF_SPLIT_FILE, TF_SPLIT_SIZE and TF_SPLIT_SHA in
     its environment, and exits with its exit code. The stand-in is stopped whatever happens.

Why a wrapper: the stand-in is the contract's, Python, and has every behaviour 35.11 asks for (a shared rate per host,
the first byte's delay, corrupted ranges, logs of the Range each request asked). A test program cannot start it itself
everywhere: under wine (the Windows build tested on Linux) a Windows program cannot start the Linux Python. Loopback
only; nothing here reaches another machine. Python 3.9+, the standard library only.
"""
import argparse
import hashlib
import os
import socket
import subprocess
import sys
import threading
import time

SIZE = 12 << 20


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--server', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('cmd', nargs=argparse.REMAINDER)
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd and a.cmd[0] == '--' else a.cmd
    root = os.path.join(a.work, 'standin')
    os.makedirs(root, exist_ok=True)
    name = 'weights.bin'
    full = os.path.join(root, name)
    h = hashlib.sha256()
    with open(full, 'wb') as f:
        i = 0
        while f.tell() < SIZE:
            block = b''.join(hashlib.sha256(b'split %d' % (i * 64 + k)).digest() for k in range(2048))
            block = block[:SIZE - f.tell()]
            f.write(block)
            h.update(block)
            i += 1
    pa, pb = free_port(), free_port()
    srv = subprocess.Popen([sys.executable, '-I', a.server, '--root', root, '--strip', '/models/split/',
                            '--host', 'a=%d' % pa, '--host', 'b=%d' % pb],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        t0 = time.time()
        while True:
            line = srv.stdout.readline()
            if not line or line.strip() == 'ready':
                break
            if time.time() - t0 > 20:
                break
        # the stand-in's output is read to its end, so it never waits on a full pipe
        threading.Thread(target=lambda: [None for _ in iter(srv.stdout.readline, '')], daemon=True).start()
        env = dict(os.environ, TF_SPLIT_A=str(pa), TF_SPLIT_B=str(pb), TF_SPLIT_FILE=name, TF_SPLIT_SIZE=str(SIZE), TF_SPLIT_SHA=h.hexdigest())
        return subprocess.call(cmd, env=env)
    finally:
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()


if __name__ == '__main__':
    sys.exit(main())
