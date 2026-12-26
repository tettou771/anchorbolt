#!/usr/bin/env python3
"""Wire checks for proto-range-smoke.sh: agent text, a raised floor, log caps.

MODE URL APP TOKEN DATA SERVER_LOG MIN MAX
Uses the smoke's open dashboard; only venue requests carry the app token.
"""
import http.client
import json
import pathlib
import sys
import time
import urllib.parse

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from abwire import frame, proto_fields


def main():
    mode, url, app, token, data, logfile, lo, hi = sys.argv[1:]
    parsed = urllib.parse.urlsplit(url)
    conn = http.client.HTTPConnection(parsed.hostname, parsed.port, timeout=10)

    def request(path, body=None, credential=False, framed=False):
        headers = {}
        if credential:
            headers['Authorization'] = 'Bearer ' + token
        if body is not None:
            headers['Content-Type'] = 'application/vnd.anchorbolt.frames' if framed else 'application/json'
            if not framed:
                body = json.dumps(body).encode()
        for attempt in range(2):
            try:
                conn.request('GET' if body is None else 'POST', path, body, headers)
                reply = conn.getresponse()
                raw = reply.read()
                result = json.loads(raw) if reply.getheader('Content-Type', '').startswith('application/json') else raw
                return reply.status, result
            except (http.client.RemoteDisconnected, BrokenPipeError, ConnectionResetError):
                conn.close()
                if attempt:
                    raise
        raise AssertionError('request did not complete')

    def apps():
        status, body = request('/api/apps')
        assert status == 200, (status, body)
        return next((row for row in body if row['id'] == app), {})

    def control(fields):
        return request('/api/v/' + app + '/control',
                       dict(fields, run='range-wire', uptime=1, ack=[], results=[]), True)

    def rows(kind):
        root = pathlib.Path(data) / 'apps' / app
        return [json.loads(line) for path in root.glob(kind + '-*.jsonl')
                for line in path.read_text().splitlines()]

    try:
        if mode == 'agent':
            version = 'é\n\t\x7f' + 'v' * 96
            assert len(version) == 100
            status, body = control(dict(proto_fields(), version=version))
            assert status == 200, (status, body)
            expected = ''.join(chr(b) if 0x20 <= b <= 0x7e else '?' for b in version.encode()[:32])
            agent = apps().get('agent')
            assert agent == expected and len(agent) == 32 and all(0x20 <= ord(c) <= 0x7e for c in agent), agent
            print('100-character version stored as 32 printable ASCII bytes')
        elif mode == 'floor':
            floor = '0.%d' % (int(lo[2:]) + 1)
            base = dict(protoMin=lo, protoMax=hi, version='floor-wire')
            advice = ('This server refuses protocols older than %s (--proto-min): '
                      'upgrade AnchorBolt on the venue, or lower --proto-min.') % floor
            jpg = b'\xff\xd8floor-wire\xff\xd9'
            for number in (lo, floor):
                fields = dict(base, proto=number)
                now = time.time_ns() // 1000000
                for endpoint in ('records', 'log', 'control', 'live'):
                    if endpoint == 'records':
                        body = frame([(dict(fields, spool='floor-wire', **{'from': 1}, sentAt=now), b''),
                                      ({'seq': 1, 'at': now, 'kind': 'heartbeat'},
                                       b'{"app":{"marker":"floor-wire"}}')])
                    elif endpoint == 'live':
                        body = frame([(dict(fields, run='range-wire', uptime=1, ack=[]), b''),
                                      ({'frame': 1, 'at': now, 'step': 0}, jpg)])
                    elif endpoint == 'log':
                        body = dict(fields, src='app', file='app-floor-wire.log', end=1,
                                    prev=None, reset=True, lines=['floor-wire'])
                    else:
                        body = dict(fields, run='range-wire', uptime=1, ack=[], results=[])
                    status, reply = request('/api/v/' + app + '/' + endpoint, body, True,
                                            endpoint in ('records', 'live'))
                    assert status == (400 if number == lo else 200), (endpoint, status, reply)
                    assert (reply.get('proto'), reply.get('protoMin'), reply.get('protoMax')) == (hi, floor, hi), reply
                    if number == lo:
                        assert reply.get('error') == 'version_mismatch' and reply.get('ok') is False, reply
                        assert 'wrote this request in protocol ' + lo in reply.get('message', ''), reply
                        assert reply['message'].endswith(advice), reply
                    print(endpoint + ': request ' + number + ' -> ' + str(status), flush=True)
                if number == lo:
                    assert not rows('heartbeat') and not rows('log'), 'refused uploads stored'
                    state = apps()
                    assert not state.get('reported') and not state.get('live') and not state.get('agent'), state
                    assert request('/api/live/' + app)[0] == 404, 'refused live frame stored'
                else:
                    heartbeats, logs = rows('heartbeat'), rows('log')
                    assert len(heartbeats) == 1 and heartbeats[0]['health']['app']['marker'] == 'floor-wire', heartbeats
                    assert len(logs) == 1 and logs[0]['text'] == 'floor-wire', logs
                    assert apps().get('agent') == 'floor-wire', 'accepted control version missing'
                    assert request('/api/live/' + app) == (200, jpg), 'accepted live frame missing'
        elif mode == 'refusal-log':
            number = '0.%d' % (int(hi[2:]) + 1)
            fields = dict(proto=number, protoMin=number, protoMax=number)
            # Protocol refusals precede code redemption and do not count as
            # failed codes. A guard already tripped would also block pair.
            for i in range(4200):
                status, body = request('/api/v/whoami', dict(fields, version='whoami-%d' % i))
                assert status == 400 and body.get('error') == 'version_mismatch', (i, status, body)
                if i % 2 == 0:
                    status, body = request('/api/v/pair', dict(fields, version='pair-%d' % i))
                    assert status == 400 and body.get('error') == 'version_mismatch', (i, status, body)
            status, body = control(dict(fields, version='real-app-after-bootstrap'))
            assert status == 400 and body.get('error') == 'version_mismatch', (status, body)
            deadline = time.monotonic() + 5
            while True:
                lines = pathlib.Path(logfile).read_text(errors='replace').splitlines()
                app_lines = [line for line in lines if "'%s' sent /api/v/%s/control:" % (app, app) in line
                             and 'AnchorBolt version mismatch:' in line]
                if app_lines or time.monotonic() >= deadline:
                    break
                time.sleep(0.02)
            bootstrap = [line for line in lines if "'(whoami)' sent /api/v/whoami:" in line or
                         "'(pairing)' sent /api/v/pair:" in line]
            notices = [line for line in lines if 'pairing / whoami / protocol reports logged;' in line
                       and 'but not logged until serve restarts' in line]
            assert len(bootstrap) == 256 and len(notices) == 1 and len(app_lines) == 1, (
                len(bootstrap), len(notices), len(app_lines))
            assert any("'(whoami)'" in line for line in bootstrap) and any("'(pairing)'" in line for line in bootstrap)
            print('4200 whoami and 2100 pair refusals: 256 reports, one notice; app refusal still logged')
        else:
            raise ValueError('unknown mode: ' + mode)
    finally:
        conn.close()


if __name__ == '__main__':
    main()
