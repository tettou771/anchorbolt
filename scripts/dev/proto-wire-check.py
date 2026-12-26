#!/usr/bin/env python3
"""Range/error contract shared by records i and log-resend f.

proto-wire-check.py URL APP TOKEN SERVER_VERSION SERVER_LOG
Only the supplied app's log count is examined; use an otherwise unused app.
"""
import json
import pathlib
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from abwire import frame, proto_fields


def main():
    url, app, token, version, logfile = sys.argv[1:]
    protocol = proto_fields()
    lo, hi = protocol['protoMin'], protocol['protoMax']
    low, high = int(lo[2:]), int(hi[2:])
    endpoints = ('records', 'log', 'control', 'live', 'whoami', 'pair')
    failures = []
    last_reply = []

    def check(ok, label):
        print('  %s %s' % ('ok  ' if ok else 'FAIL', label), flush=True)
        if not ok:
            failures.append(label)
            if last_reply:
                print("    last reply: " + json.dumps(last_reply, ensure_ascii=False)[:1000], flush=True)

    def request(endpoint, fields):
        now = time.time_ns() // 1000000
        body = dict(fields)
        if endpoint == 'records':
            body.update(spool='proto-wire', **{'from': 1}, sentAt=now)
            wire = frame([(body, b'')])
        elif endpoint == 'live':
            body.update(run='proto-wire', uptime=1, ack=[])
            wire = frame([(body, b''), ({'frame': 1, 'at': now, 'step': 0}, b'\xff\xd8wire\xff\xd9')])
        else:
            if endpoint == 'log':
                body.update(src='app', file='app-proto-wire.log', end=1,
                            prev=None, reset=True, lines=['proto-wire'])
            elif endpoint == 'control':
                body.update(run='proto-wire', uptime=1, ack=[], results=[])
            elif endpoint == 'pair':
                body.update(code='not-a-valid-code')
            wire = json.dumps(body).encode()
        path = endpoint if endpoint in ('pair', 'whoami') else app + '/' + endpoint
        ctype = 'application/vnd.anchorbolt.frames' if endpoint in ('records', 'live') else 'application/json'
        with tempfile.TemporaryDirectory(prefix='ab-proto-wire-') as scratch:
            output = pathlib.Path(scratch) / 'reply'
            code = subprocess.check_output(
                ['curl', '-sS', '--max-time', '10', '-o', str(output), '-w', '%{http_code}',
                 '-H', 'Authorization: Bearer ' + token, '-H', 'Content-Type: ' + ctype,
                 '--data-binary', '@-', url + '/api/v/' + path], input=wire)
            result = int(code), json.loads(output.read_text())
            last_reply[:] = result
            return result

    def reply_fields(body, expected=hi):
        return all(body.get(k) == v for k, v in
                   (('proto', expected), ('protoMin', lo), ('protoMax', hi)))

    def endpoint_reply(endpoint, body):
        if endpoint == 'pair':
            return (body.get('ok') is False and body.get('error') == 'unauthorized'
                    and body.get('version') == version)
        if endpoint in ('control', 'live'):
            return set(body) == {'cmds', 'live', 'pollMs', 'want', 'proto', 'protoMin', 'protoMax'}
        return body.get('ok') is True

    def log_count():
        return sum("'%s' sent /api/v/%s/" % (app, app) in line and
                   'AnchorBolt version mismatch:' in line
                   for line in pathlib.Path(logfile).read_text(errors='replace').splitlines())

    old = {'proto': 0, 'version': '0.0.1'}
    cases = [('integer development protocol', old, 'speaks the development protocol 0', 'venue'),
             ('no fields', {}, 'sent no valid protocol range', 'venue'),
             ('same integer protocol, another version', dict(old, version='0.0.2'),
              'speaks the development protocol 0', 'venue')]
    for key in ('proto', 'protoMin', 'protoMax'):
        missing = dict(protocol)
        del missing[key]
        cases.append(('missing ' + key, missing, 'sent no valid protocol range', 'venue'))
        for value in ('0.015', '15', '0.15.1', 15):
            # Integer proto values predate ranges. Assert zero's precise
            # legacy wording below; any other integer must still be refused
            # with both identities and the venue-upgrade advice.
            diagnostic = '' if key == 'proto' and isinstance(value, int) else 'sent no valid protocol range'
            cases.append(('%s=%r' % (key, value), dict(protocol, **{key: value}),
                          diagnostic, 'venue'))
        for kind, value in (('array', ['contents-not-shown']), ('object', {'contents-not-shown': 1})):
            cases.append((key + ' ' + kind, dict(protocol, **{key: value}), '(' + kind + ')', 'venue'))
    for kind, value in (('array', ['contents-not-shown']), ('object', {'contents-not-shown': 1})):
        cases.append(('refused protocol with version ' + kind, dict(protocol, proto=0, version=value),
                      'an unknown AnchorBolt version', 'venue'))
    # A numeric zero with otherwise valid bounds is still an old protocol.
    cases.append(('numeric proto zero with bounds', dict(protocol, proto=0),
                  'speaks the development protocol 0', 'venue'))
    cases += [
        ('minimum above maximum', {'proto': hi, 'protoMin': '0.%d' % (high + 1), 'protoMax': hi},
         'sent no valid protocol range', 'venue'),
        ('proto below own range', dict(protocol, proto='0.%d' % (low - 1)),
         'sent no valid protocol range', 'venue'),
        ('proto above own range', dict(protocol, proto='0.%d' % (high + 1)),
         'sent no valid protocol range', 'venue'),
    ]
    for minor, side in ((low - 1, 'venue'), (high + 1, 'fleet server')):
        number = '0.%d' % minor
        cases.append(('disjoint ' + side, dict(proto=number, protoMin=number, protoMax=number),
                      'speaks protocol ' + number, side))
    # Same proto/version, distinct well-formed ranges: the log key includes bounds.
    number = '0.%d' % (high + 1)
    cases.append(('different upper bound', dict(proto=number, protoMin=number, protoMax='0.%d' % (high + 2)),
                  'speaks protocol %s to 0.%d' % (number, high + 2), 'fleet server'))
    overlap = dict(proto=lo, protoMin='0.%d' % (low - 1), protoMax='0.%d' % (high + 1))
    for minor, side in ((low - 1, 'venue'), (high + 1, 'fleet server')):
        number = '0.%d' % minor
        cases.append(('overlap written outside server ' + number, dict(overlap, proto=number),
                      'wrote this request in protocol ' + number, side))
    before = log_count()
    for label, fields, text, side in cases:
        for endpoint in endpoints:
            status, body = request(endpoint, fields)
            message = body.get('message', '')
            check(status == 400 and body.get('ok') is False and body.get('error') == 'version_mismatch'
                  and reply_fields(body) and body.get('version') == version
                  and 'contents-not-shown' not in message
                  and text in message and message.endswith('Upgrade AnchorBolt on the %s.' % side)
                  and 'this venue (`anchorbolt start`,' in message
                  and 'this fleet server (`anchorbolt-server serve`, AnchorBolt %s)' % version in message
                  and ('version' in fields or 'an unknown AnchorBolt version' in message),
                  '%s: %s' % (endpoint, label))
    # Repeat through another path too: warnings deduplicate by app and what was
    # said, not endpoint. Do this before accepted traffic can reset any state.
    for _, fields, _, _ in cases:
        request('control', fields)
    check(log_count() - before == len(cases),
          'server log: %d distinct refused versions/protos/ranges, once each (got %d)' %
          (len(cases), log_count() - before))
    for label, version_fields in (('another version', {'version': '99.0.0-wire'}), ('no version', {}),
                                  ('array version', {'version': ['contents-not-shown']}),
                                  ('object version', {'version': {'contents-not-shown': 1}})):
        for endpoint in endpoints:
            status, body = request(endpoint, dict(protocol, **version_fields))
            expected = 401 if endpoint == 'pair' else 200
            check(status == expected and reply_fields(body) and
                  endpoint_reply(endpoint, body),
                  '%s: %s accepted%s' % (endpoint, label,
                                         ' (invalid code gives unauthorized)' if endpoint == 'pair' else ''))
    for endpoint in endpoints:
        status, body = request(endpoint, overlap)
        check(status == (401 if endpoint == 'pair' else 200) and reply_fields(body, hi)
              and endpoint_reply(endpoint, body),
              endpoint + ': unequal overlapping range selects upper overlap, including errors')
    status, body = request('whoami', protocol)
    check(status == 200 and body == dict(app=app, ok=True, proto=hi, protoMin=lo, protoMax=hi),
          'whoami has exactly app, ok and the three protocol fields')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
