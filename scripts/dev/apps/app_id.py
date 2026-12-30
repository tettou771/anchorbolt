"""Proxy and identity assertions for app-id-smoke.sh (python3 -I)."""
import collections
import http.client
import http.server
import os
from pathlib import Path
import runpy
import socket
import subprocess
import sys
import threading
import time
import urllib.parse

# Load the shared fixture without creating __pycache__ beside the checkout.
lf = runpy.run_path(str(Path(__file__).with_name('log_folders.py')))
read, write, require = (lf[name] for name in ('read', 'write', 'require'))


def proxy(port, upstream, directory):
    counts = collections.Counter()
    lock = threading.Lock()
    hop = {'connection', 'keep-alive', 'proxy-authenticate', 'proxy-authorization',
           'te', 'trailer', 'transfer-encoding', 'upgrade', 'host', 'content-length'}

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass  # Neither headers nor bodies (which can contain tokens) are logged.

        def forward(self):
            endpoint = urllib.parse.urlsplit(self.path).path
            with lock:
                counts[endpoint] += 1
                write(directory / 'counts.json', counts)
            mode = (directory / 'mode').read_text().strip()
            self.close_connection = True
            if mode == 'down':
                self.connection.shutdown(socket.SHUT_RDWR)
                return
            body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
            if endpoint == '/api/v/whoami' and mode in ('whoami500', 'whoami404'):
                self.send_response(int(mode[-3:]))
                self.send_header('Content-Length', '0')
                self.end_headers()
                return
            headers = {k: v for k, v in self.headers.items() if k.lower() not in hop}
            # The fixed loopback destination also handles control's held polls.
            connection = http.client.HTTPConnection('127.0.0.1', upstream, timeout=40)
            try:
                connection.request(self.command, self.path, body, headers)
                response = connection.getresponse()
                payload = response.read()
                self.send_response(response.status)
                for key, value in response.getheaders():
                    if key.lower() not in hop:
                        self.send_header(key, value)
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
            finally:
                connection.close()

        do_GET = do_POST = do_HEAD = forward

    class Server(http.server.ThreadingHTTPServer):
        def handle_error(self, request, address):
            pass  # A dropped connection is expected in these scenarios.

    server = Server(('127.0.0.1', port), Handler)
    write(directory / 'counts.json', counts)
    (directory / 'ready').touch()
    server.serve_forever()


def main(args):
    mode, *args = args
    if mode == 'proxy':
        proxy(int(args[0]), int(args[1]), Path(args[2]))
    elif mode == 'identity':
        identity = read(args[0])
        require(identity.get('id') == args[1] and
                identity.get('token') == Path(args[2]).read_text().strip() and
                identity.get('server') == args[3], 'saved identity does not match')
    elif mode == 'once':
        require(Path(args[0]).read_text().count(args[1]) == 1, 'console reason missing or repeated')
    elif mode == 'no-401-after-id':
        text = Path(args[0]).read_text()
        marker = " as '" + args[1] + "'"
        require(marker in text, 'identity announcement missing')
        require('HTTP 401' not in text.split(marker, 1)[1], '401 after identity announcement')
    elif mode == 'no-refusal':
        text = Path(args[0]).read_text()
        require('HTTP 401' not in text and 'server refused' not in text and 'going on as' not in text,
                'unexpected identity refusal')
    elif mode == 'one-child':
        require(len(list(Path(args[0]).glob('emitted-*.json'))) == 1, 'app restarted during identity change')
    elif mode == 'alive-window':
        # A duration assertion, not a readiness sleep: observe both processes throughout.
        until = time.monotonic() + float(args[2])
        while True:
            for pid in args[:2]:
                os.kill(int(pid), 0)
            states = subprocess.check_output(['ps', '-o', 'stat=', '-p', ','.join(args[:2])],
                                             text=True).split()
            require(len(states) == 2 and all('Z' not in state for state in states),
                    'supervisor or app exited during observation')
            if time.monotonic() >= until:
                break
            time.sleep(0.1)
    elif mode == 'only-whoami':
        counts = read(args[0])
        require(counts.get('/api/v/whoami', 0) >= 3, 'fewer than three whoami attempts')
        require(set(counts) == {'/api/v/whoami'}, 'request sent before identity arrived')
    elif mode == 'sending':
        counts = read(args[0])
        for endpoint in ('records', 'log', 'control'):
            require(any(n and path.startswith('/api/v/') and path.endswith('/' + endpoint)
                        for path, n in counts.items()),
                    endpoint + ' requests have not started')
    elif mode == 'empty-app':
        actual = lf['server_rows'](Path(args[0]), args[1])
        require(not actual['log'] and not actual['records'], 'data stored under an unrelated app')
    elif mode == 'unsent':
        folder = Path(args[0])
        meta = read(folder / 'spool/spool.json')
        rows = lf['rows']((folder / 'spool').glob('rec-*.jsonl'))
        require(meta['acked'] == 0 and any(r['kind'] == 'event' for r in rows) and
                any(r['kind'] == 'heartbeat' for r in rows), 'records not retained unacknowledged')
    elif mode == 'hook':
        rows = lf['rows']([Path(args[0])])
        owner, event = args[1:3]
        # A replacement's PID makes the before/after notifications unambiguous.
        wanted = 'pid ' + args[3] + ','
        matches = [r for r in rows if r.get('event') == event and wanted in r.get('msg', '')]
        require(len(matches) == 1 and matches[0].get('app') == owner,
                'webhook app identity missing, duplicated or incorrect')
    else:
        raise ValueError('unknown mode')


if __name__ == '__main__':
    try:
        main(sys.argv[1:])
    except (AssertionError, OSError, ValueError, KeyError, subprocess.SubprocessError):
        # Do not include parsed files or request arguments in diagnostics.
        print('app-id: assertion or fixture failed (' + sys.argv[1] + ')', file=sys.stderr)
        sys.exit(1)
