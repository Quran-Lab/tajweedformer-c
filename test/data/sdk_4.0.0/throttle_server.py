"""A stand-in for several models hosts, for SDK tests and the staging field tests of SPLIT_40.md (section 35.10).

Each host is one port. Each serves the files under --root at any path (a request for /models/<...>/<file> is read as
<root>/<file>'s relative path after --strip, so a real build path works), with GET and HEAD, one byte range, 206 with
Content-Range, Accept-Ranges, Content-Length, an ETag in the host's style, CORS for the web frame (preflight included)
and Timing-Allow-Origin. What makes it a test server is each host's mode, set in the config or changed while it runs:

  rate          bytes a second for the whole host, shared by its open answers (a token bucket), or a list of bytes a
                second per second since the server started (the last value held). 0 = no limit.
  ttfb_ms       wait this long before the status line
  stall         [[from_ms, to_ms], ...] since the server started: no byte is sent inside them (the connection stays open)
  stall_after   send this many body bytes of each answer, then stop sending for stall_ms (default: forever)
  corrupt       [[lo, end], ...] file byte ranges whose bytes are sent with each byte xor 0xff
  answer        taken (default) | ignore_range (a 200 with the whole file to a Range) | 429 | 503 (with Retry-After)
                | refusal (403 with a JSON error, a stop) | 404 | reset (close before the status)
  retry_after   seconds, for 429 and 503 (default 300)
  etag          sha256 (our nodes, Google) | md5 (CloudFront, R2) | none
  answer_paths  {"<path suffix>": "<answer>"} an answer for some files only

Control, on every host's port:
  GET  /_health                    200 {"ok": true, "host": name}
  GET  /_log                       the requests this host saw: t_ms (since start), method, path, range, status, sent,
                                   ms, ended (done, cut by the client, error)
  POST /_ctl  {"host": "a", ...}   change that host's mode (any field above); {"reset_log": true} empties the logs
  POST /_ctl  {"time_zero": true}  restart the clock for stall and per-second rates

Config (JSON): {"root": "<dir>", "strip": "/models/Quran-Lab/tajweedformer-v4/<build>/sdk/v4.0/",
                "bind": "127.0.0.1", "cert": null, "key": null,
                "hosts": {"a": {"port": 18441, "rate": 256000}, "b": {"port": 18442, "rate": 8000000}}}

Usage:
  python -I throttle_server.py --config hosts.json
  python -I throttle_server.py --root <dir> --host a=18441:rate=256000 --host b=18442:rate=8000000,ttfb_ms=200

Staging only. It is a test server for loopback and a throwaway staging machine, never a production host, and it is
not a load tester: it serves what the SDK under test asks, at the rates given. Binding anything but loopback needs
--staging. Python 3.9+, the standard library only.
"""
import argparse
import hashlib
import json
import os
import re
import socket
import ssl
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CHUNK = 16384
T0 = [time.monotonic()]
LOCK = threading.Lock()
FIELDS = {'rate', 'ttfb_ms', 'stall', 'stall_after', 'stall_ms', 'corrupt', 'answer', 'retry_after', 'etag', 'answer_paths'}
ANSWERS = {'taken', 'ignore_range', '429', '503', 'refusal', '404', 'reset'}


def now_ms():
    return int((time.monotonic() - T0[0]) * 1000)


class Host:
    def __init__(self, name, conf, root, strip):
        self.name = name
        self.root = os.path.abspath(root)
        self.strip = strip
        self.mode = {'rate': 0, 'ttfb_ms': 0, 'stall': [], 'stall_after': None, 'stall_ms': None, 'corrupt': [],
                     'answer': 'taken', 'retry_after': 300, 'etag': 'sha256', 'answer_paths': {}}
        self.set(conf)
        self.log = []
        self.tokens = 0.0
        self.last = time.monotonic()
        self.etags = {}

    def set(self, conf):
        for k, v in conf.items():
            if k == 'port':
                continue
            if k not in FIELDS:
                raise ValueError('unknown field %s' % k)
            if k == 'answer' and v not in ANSWERS:
                raise ValueError('unknown answer %s' % v)
            self.mode[k] = v

    def rate_now(self):
        r = self.mode['rate']
        if isinstance(r, list):
            i = now_ms() // 1000
            return r[i] if i < len(r) else r[-1]
        return r

    def stalled_now(self):
        t = now_ms()
        return any(a <= t < b for a, b in self.mode['stall'])

    def take(self, want):
        """the token bucket shared by this host's answers: blocks until `want` bytes (or fewer) may go"""
        while True:
            with LOCK:
                rate = self.rate_now()
                if self.stalled_now():
                    rate = -1
                elif rate <= 0:
                    return want
                nowt = time.monotonic()
                self.tokens = min(float(max(rate // 10, CHUNK)), self.tokens + (nowt - self.last) * rate)
                self.last = nowt
                if self.tokens >= 1:
                    n = int(min(want, self.tokens))
                    self.tokens -= n
                    return n
            time.sleep(0.01 if rate != -1 else 0.05)

    def path_for(self, url_path):
        p = url_path.split('?', 1)[0]
        if self.strip and p.startswith(self.strip):
            p = p[len(self.strip):]
        p = p.lstrip('/')
        if '..' in p.split('/'):
            return None
        full = os.path.abspath(os.path.join(self.root, p))
        if not full.startswith(self.root) or not os.path.isfile(full):
            return None
        return full

    def etag(self, full):
        style = self.mode['etag']
        if style == 'none':
            return None
        key = (full, style)
        if key not in self.etags:
            h = hashlib.sha256() if style == 'sha256' else hashlib.md5()
            with open(full, 'rb') as f:
                for b in iter(lambda: f.read(1 << 20), b''):
                    h.update(b)
            self.etags[key] = '"%s"' % h.hexdigest()
        return self.etags[key]


HOSTS = {}


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    server_version = 'qlab-standin'

    def log_message(self, *a):
        pass

    @property
    def host(self):
        return HOSTS[self.server.host_name]

    def _cors(self):
        self.send_header('Access-Control-Allow-Origin', '*')
        self.send_header('Access-Control-Expose-Headers', 'content-length, content-range, etag, last-modified, accept-ranges')
        self.send_header('Timing-Allow-Origin', '*')

    def _json(self, code, obj, extra=()):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        for k, v in extra:
            self.send_header(k, v)
        self._cors()
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def do_OPTIONS(self):
        self.send_response(204)
        self._cors()
        self.send_header('Access-Control-Allow-Methods', 'GET, HEAD, OPTIONS')
        self.send_header('Access-Control-Allow-Headers', 'x-qlab-key, authorization, range, if-range, if-none-match, x-qlab-site')
        self.send_header('Access-Control-Max-Age', '86400')
        self.send_header('Content-Length', '0')
        self.end_headers()

    def do_POST(self):
        if self.path != '/_ctl':
            return self._json(404, {'error': 'not_found'})
        n = int(self.headers.get('Content-Length') or 0)
        try:
            body = json.loads(self.rfile.read(n) or b'{}')
            if body.get('time_zero'):
                T0[0] = time.monotonic()
            if body.get('reset_log'):
                for h in HOSTS.values():
                    h.log = []
            if 'host' in body:
                HOSTS[body['host']].set({k: v for k, v in body.items() if k != 'host'})
        except (ValueError, KeyError) as e:
            return self._json(400, {'error': 'bad_ctl', 'message': str(e)})
        return self._json(200, {'ok': True, 'modes': {k: h.mode for k, h in HOSTS.items()}})

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        if self.path == '/_health':
            return self._json(200, {'ok': True, 'host': self.server.host_name})
        if self.path == '/_log':
            return self._json(200, {'host': self.server.host_name, 'log': self.host.log})
        h = self.host
        t_start = now_ms()
        rng = self.headers.get('Range')
        entry = {'t_ms': t_start, 'method': self.command, 'path': self.path, 'range': rng, 'if_range': self.headers.get('If-Range'),
                 'status': None, 'sent': 0, 'ms': None, 'ended': None}
        h.log.append(entry)
        full = h.path_for(self.path)
        answer = h.mode['answer']
        for suffix, a in (h.mode.get('answer_paths') or {}).items():
            if self.path.split('?', 1)[0].endswith(suffix):
                answer = a
        if h.mode['ttfb_ms']:
            time.sleep(h.mode['ttfb_ms'] / 1000)
        try:
            if answer == 'reset':
                entry['ended'] = 'reset'
                self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                           struct.pack('hh' if os.name == 'nt' else 'ii', 1, 0))
                self.close_connection = True
                return
            if answer in ('429', '503'):
                entry['status'] = int(answer)
                return self._json(int(answer), {'error': 'rate_limited' if answer == '429' else 'service_unavailable',
                                                'message': 'retry later'}, [('Retry-After', str(h.mode['retry_after']))])
            if answer == 'refusal':
                entry['status'] = 403
                return self._json(403, {'error': 'app_blocked', 'reason': 'app_blocked', 'message': 'stand-in refusal'})
            if answer == '404' or full is None:
                entry['status'] = 404
                return self._json(404, {'error': 'not_found'}) if answer == '404' else self._plain404()
            size = os.path.getsize(full)
            lo, end, partial = 0, size, False
            if rng and answer != 'ignore_range':
                m = re.fullmatch(r'bytes=(\d+)-(\d*)', rng.strip())
                if not m:
                    entry['status'] = 416
                    return self._range416(size)
                lo = int(m.group(1))
                end = min(size, int(m.group(2)) + 1) if m.group(2) else size
                if lo >= size or lo >= end:
                    entry['status'] = 416
                    return self._range416(size)
                partial = True
            status = 206 if partial else 200
            entry['status'] = status
            self.send_response(status)
            self.send_header('Content-Type', 'application/octet-stream')
            self.send_header('Content-Length', str(end - lo))
            self.send_header('Accept-Ranges', 'bytes')
            if partial:
                self.send_header('Content-Range', 'bytes %d-%d/%d' % (lo, end - 1, size))
            et = h.etag(full)
            if et:
                self.send_header('ETag', et)
            self.send_header('Cache-Control', 'public, max-age=31536000, immutable')
            self._cors()
            self.end_headers()
            if self.command == 'HEAD':
                entry['ended'] = 'done'
                return
            self._body(h, full, lo, end, entry)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, ssl.SSLError, OSError):
            entry['ended'] = entry['ended'] or 'cut'
            self.close_connection = True
        finally:
            entry['ms'] = now_ms() - t_start

    def _plain404(self):
        self.send_response(404)
        self.send_header('Content-Length', '0')
        self._cors()
        self.end_headers()

    def _range416(self, size):
        self.send_response(416)
        self.send_header('Content-Range', 'bytes */%d' % size)
        self.send_header('Content-Length', '0')
        self._cors()
        self.end_headers()

    def _body(self, h, full, lo, end, entry):
        corrupt = [(a, b) for a, b in h.mode['corrupt'] if a < end and b > lo]
        after = h.mode['stall_after']
        with open(full, 'rb') as f:
            f.seek(lo)
            pos = lo
            while pos < end:
                if after is not None and entry['sent'] >= after:
                    ms = h.mode['stall_ms']
                    if ms is None:
                        # stalled until the control lifts it (stall_after back to null, or stall_ms set)
                        while h.mode['stall_after'] is not None and h.mode['stall_ms'] is None:
                            time.sleep(0.2)
                        ms = h.mode['stall_ms'] or 0
                    time.sleep(ms / 1000)
                    after = None
                want = min(CHUNK, end - pos)
                if after is not None:
                    want = min(want, max(1, after - entry['sent']))
                n = h.take(want)
                buf = bytearray(f.read(n))
                for a, b in corrupt:
                    for i in range(max(a, pos), min(b, pos + len(buf))):
                        buf[i - pos] ^= 0xFF
                self.wfile.write(buf)
                pos += len(buf)
                entry['sent'] += len(buf)
        entry['ended'] = 'done'


def parse_host(spec):
    name, rest = spec.split('=', 1)
    port, _, opts = rest.partition(':')
    conf = {'port': int(port)}
    for kv in filter(None, opts.split(',')):
        k, v = kv.split('=', 1)
        conf[k] = v if k in ('answer', 'etag') else json.loads(v)
    return name, conf


def serve(conf, staging=False):
    bind = conf.get('bind', '127.0.0.1')
    if bind not in ('127.0.0.1', '::1', 'localhost') and not staging:
        raise SystemExit('binding %s needs --staging (this server is for loopback and staging machines only)' % bind)
    servers = []
    for name, hc in conf['hosts'].items():
        HOSTS[name] = Host(name, hc, conf['root'], conf.get('strip', ''))
        srv = ThreadingHTTPServer((bind, hc['port']), Handler)
        srv.daemon_threads = True
        srv.host_name = name
        if conf.get('cert'):
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(conf['cert'], conf.get('key'))
            srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        servers.append(srv)
        print('host %s on %s:%d %s' % (name, bind, hc['port'], json.dumps(HOSTS[name].mode)), flush=True)
    return servers


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--config')
    ap.add_argument('--root')
    ap.add_argument('--strip', default='')
    ap.add_argument('--bind', default='127.0.0.1')
    ap.add_argument('--host', action='append', default=[])
    ap.add_argument('--cert')
    ap.add_argument('--key')
    ap.add_argument('--staging', action='store_true')
    a = ap.parse_args()
    if a.config:
        with open(a.config, encoding='utf-8') as f:
            conf = json.load(f)
    else:
        conf = {'root': a.root, 'strip': a.strip, 'bind': a.bind, 'cert': a.cert, 'key': a.key,
                'hosts': dict(parse_host(s) for s in a.host)}
    if not conf.get('root') or not conf.get('hosts'):
        raise SystemExit('give --config, or --root and at least one --host')
    serve(conf, a.staging)
    print('ready', flush=True)
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        return 0


if __name__ == '__main__':
    sys.exit(main())
