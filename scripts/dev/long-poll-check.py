#!/usr/bin/env python3
"""HTTP fixtures and bounded checks for long-poll-smoke.sh; standard library only."""
import http.client
import json
import math
import os
import pathlib
import re
import select
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from abwire import frame, proto_fields

HOST = '127.0.0.1'
PROMPT = 2.0
HERE = pathlib.Path(__file__).resolve().parent
PRINT_LOCK = threading.Lock()
TASKS = []
CONNECTIONS = []
RESOURCE_LOCK = threading.Lock()
FAILURES = []
CANCEL = threading.Event()
MISSING = object()
# Requests on a thread of their own go out this much later than the checks are
# told: nothing here may rely on the server having read them by then.
SEND_DELAY = int(os.environ.get('SMOKE_SEND_DELAY_MS') or 0) / 1000


def require(ok, text):
    if not ok:
        raise AssertionError(text)


def report(kind, text):
    with PRINT_LOCK:
        if kind == 'FAIL':
            FAILURES.append(text)
        print(kind + ' ' + text, flush=True)


def until(predicate, seconds, text):
    """Wait for a condition, with bounded intervals between observations."""
    end = time.monotonic() + seconds
    while not CANCEL.is_set():
        value = predicate()
        if value:
            require(time.monotonic() <= end, text)
            return value
        left = end - time.monotonic()
        require(left > 0, text)
        CANCEL.wait(min(0.025, left))
    raise AssertionError('checks cancelled')


class Task:
    def __init__(self, fn):
        self.done = threading.Event()
        self.value = self.error = None
        self.thread = threading.Thread(target=self.work, args=(fn,), daemon=True)
        with RESOURCE_LOCK:
            TASKS.append(self)
        self.thread.start()

    def work(self, fn):
        try:
            self.value = fn()
        except Exception as error:
            self.error = error
        finally:
            self.done.set()

    def get(self, seconds=3):
        require(self.done.wait(max(0, seconds)), 'worker exceeded its deadline')
        self.thread.join(timeout=0.1)
        if self.error:
            raise self.error
        return self.value


class Reply:
    def __init__(self, response, raw, started):
        self.status = response.status
        self.headers = dict((k.lower(), v) for k, v in response.getheaders())
        self.ended = time.monotonic()
        self.elapsed = self.ended - started
        try:
            self.body = json.loads(raw)
        except (ValueError, UnicodeError):
            self.body = None

    def ok(self):
        require(self.status == 200, 'expected HTTP 200, got %s' % self.status)
        return self.body


class Client:
    def __init__(self, port, timeout=3):
        self.conn = http.client.HTTPConnection(HOST, port, timeout=timeout)
        with RESOURCE_LOCK:
            CONNECTIONS.append(self)

    def close(self):
        # shutdown also interrupts a reader which has a socket makefile open.
        sock = self.conn.sock
        if sock:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.conn.close()

    def request(self, path, body=MISSING, token=None, sent=None, content_type='application/json', headers=None):
        headers = dict(headers or {})
        if token:
            headers['Authorization'] = 'Bearer ' + token
        if body is not MISSING:
            headers['Content-Type'] = content_type
            body = body if isinstance(body, bytes) else json.dumps(body).encode()
        if self.conn.sock is None:
            require(self.conn.auto_open, 'keep-alive connection was closed')
            self.conn.connect()
        started = time.monotonic()
        if sent:
            sent.started = started
            sent.socket = self.conn.sock
            if SEND_DELAY:
                sent.sent.set()
                CANCEL.wait(SEND_DELAY)
        self.conn.request('GET' if body is MISSING else 'POST', path,
                          None if body is MISSING else body, headers)
        if sent:
            sent.sent.set()
        response = self.conn.getresponse()
        raw = response.read()
        return Reply(response, raw, started)


class Exchange:
    """A request sent on its own thread, retaining the actual send timestamp."""
    def __init__(self, client, path, body, token=None):
        self.client = client
        self.started = None
        self.socket = None
        self.sent = threading.Event()
        self.task = Task(lambda: client.request(path, body, token, self))
        until(lambda: self.sent.is_set() or self.task.done.is_set(), 3, 'request was not sent')
        if not self.sent.is_set():
            self.task.get(0)

    def get(self, seconds=3):
        return self.task.get(seconds)


class Server:
    def __init__(self, name, port, pid, root, binary, version, data, in_memory):
        self.name, self.port, self.pid = name, port, pid
        self.directory = root / name
        self.data = data / name
        self.in_memory = in_memory
        self.log = self.directory / 'serve.log'
        self.binary, self.version = binary, version
        self.mint_lock = threading.Lock()

    def request(self, path, body=MISSING, token=None, timeout=3, content_type='application/json', headers=None):
        client = Client(self.port, timeout)
        try:
            return client.request(path, body, token, content_type=content_type, headers=headers)
        finally:
            client.close()

    def ready(self):
        def available():
            try:
                return self.request('/', timeout=0.5).status == 200
            except (OSError, http.client.HTTPException):
                return False
        until(available, 15, self.name + ' server did not become ready')

    def cli(self, *args):
        # Captured output can contain a token; never include it in a diagnostic.
        with self.mint_lock:
            p = subprocess.run([self.binary, 'token', 'agent', *args, '--data', str(self.data)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5)
        require(p.returncode == 0, 'token agent CLI failed')
        return p.stdout.decode()

    def venue(self, app):
        output = self.cli('new', app)
        found = re.search(r'\btc-[0-9a-f]+\b', output)
        require(found is not None, 'token agent new did not return a token')
        venue = Venue(self, app, found.group())
        venue.records()   # /api/apps lists an app minted beside serve after its first record
        return venue

    def apps(self):
        body = self.request('/api/apps').ok()
        require(isinstance(body, list), '/api/apps is not an array')
        return {a['id']: a for a in body}

    def state(self, app):
        return self.apps().get(app, {})

    def threads(self):
        try:
            p = subprocess.run(['bash', '-c', 'source "$1"; ab_threads "$2"',
                                'threads', str(HERE / 'lib/portable.sh'), str(self.pid)],
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=2)
            return int(p.stdout) if p.returncode == 0 else None
        except (OSError, ValueError, subprocess.TimeoutExpired):
            return None


class Venue:
    def __init__(self, server, app, token, run='run-one'):
        self.server, self.app, self.token, self.run = server, app, token, run
        self.seq = 0

    def body(self, wait=MISSING, **fields):
        body = dict(proto_fields(), version=self.server.version, run=self.run,
                    uptime=100, ack=[], results=[])
        if wait is not MISSING:
            body['waitSec'] = wait
        body.update(fields)
        return body

    def poll(self, wait=MISSING, client=None, **fields):
        own = client is None
        client = client or Client(self.server.port, 28)
        try:
            return client.request('/api/v/' + self.app + '/control', self.body(wait, **fields), self.token)
        finally:
            if own:
                client.close()

    def start(self, wait=25, client=None, **fields):
        return Exchange(client or Client(self.server.port, 28), '/api/v/' + self.app + '/control',
                        self.body(wait, **fields), self.token)

    def held(self, exchange, seconds=3):
        # The request was sent, not necessarily read: until the server has seen
        # it, an app that has not polled lately is not live yet.
        seen = [False]

        def check():
            require(not exchange.task.done.is_set(), 'poll completed before it was held')
            state = self.server.state(self.app)
            seen[0] = seen[0] or state.get('live') is True
            require(state.get('live') is True or not seen[0], 'held app is not live')
            return state.get('control') == 'held'
        until(check, seconds, self.app + ' poll was not held')
        return exchange

    def held_when_free(self, text, seconds=3):
        # While every slot is in use (a connection that has just closed may
        # still count) the poll is answered at once: ask again.
        end = time.monotonic() + seconds
        while True:
            exchange = self.start()
            until(lambda: exchange.task.done.is_set() or
                  self.server.state(self.app).get('control') == 'held',
                  max(0, end - time.monotonic()), text)
            if not exchange.task.done.is_set():
                return exchange
            empty(exchange.get(0), 0)
            exchange.client.close()
            CANCEL.wait(0.01)

    def command(self):
        return Exchange(Client(self.server.port, 24), '/api/command/' + self.app,
                        {'action': 'call', 'tool': 'smoke_echo', 'args': {'marker': self.app}})

    def answer(self, reply, run=None):
        body = reply.ok()
        commands = body.get('cmds', [])
        require(len(commands) == 1 and commands[0].get('action') == 'call',
                'expected one call command, got %d' % len(commands))
        require(commands[0].get('tool') == 'smoke_echo' and
                commands[0].get('args') == {'marker': self.app}, 'command payload changed')
        ident = commands[0]['id']
        result = {'id': ident, 'ok': True, 'result': {'marker': self.app}}
        self.poll(ack=[ident], results=[result], run=run or self.run).ok()
        return ident

    def command_reply(self, caller, seconds=3):
        reply = caller.get(seconds)
        body = reply.ok()
        require(body.get('ok') is True and body.get('result') == {'marker': self.app},
                'command caller did not receive its result')
        caller.client.close()

    def records(self):
        self.seq += 1
        now = int(time.time() * 1000)
        payload = frame([(dict(proto_fields(), version=self.server.version, spool=self.app,
                               sentAt=now, **{'from': 1}), b''),
                         ({'seq': self.seq, 'at': now, 'kind': 'heartbeat', 'responding': True},
                          json.dumps({'app': {'status': 'ok', 'pid': 1}}).encode())])
        reply = self.server.request('/api/v/' + self.app + '/records', payload, self.token,
                                    content_type='application/vnd.anchorbolt.frames')
        body = reply.ok()
        require(body.get('ok') is True and body.get('seq') == self.seq, 'heartbeat was not acknowledged')
        return reply


def held_closed(reply):
    require(reply.headers.get('connection', '').lower() == 'close', 'held reply did not say close')


def empty(reply, grant=None):
    body = reply.ok()
    if body.get('waitSec', 0) > 0:
        held_closed(reply)
    require(body.get('cmds') == [], 'reply unexpectedly contains commands')
    if grant is not None:
        require(body.get('waitSec') == grant, 'incorrect granted waitSec')
    return body


def refused(reply, status):
    require(reply.status == status, 'expected HTTP %d, got %d' % (status, reply.status))
    require(isinstance(reply.body, dict) and not reply.body.get('cmds'), 'refusal carried commands')
    if status == 500:
        require(reply.body.get('error') == 'server_error', 'missing server_error')


def caller_failed(caller):
    # A completed server error is required: a local socket timeout is not proof
    # that the server rejected a command. These callers run beside other checks.
    reply = caller.get(24)
    require(isinstance(reply.body, dict) and reply.body.get('ok') is False
            and bool(reply.body.get('error')), 'command caller did not receive an error')
    caller.client.close()


def wake_command(venue, poll, grant=25):
    caller = venue.command()
    reply = poll.get(PROMPT)
    require(reply.ended - caller.started < PROMPT, 'command wake took at least %g s' % PROMPT)
    require(reply.ok().get('waitSec') == grant, 'incorrect command wake grant')
    held_closed(reply)
    require(poll.client.conn.sock is None, 'woken poll retained its connection')
    venue.answer(reply)
    venue.command_reply(caller)
    poll.client.close()
    return reply.ended - caller.started


def basic(server):
    venue = server.venue('basic')
    keys = {'cmds', 'live', 'pollMs', 'want', 'proto', 'protoMin', 'protoMax'}
    for wait in (MISSING, 0, '5', 2.5, -1, None):
        reply = venue.poll(wait)
        require(reply.elapsed < PROMPT, 'immediate control took at least %g s' % PROMPT)
        require(set(reply.ok()) == keys, 'immediate control keys changed')
        empty(reply)
    report('PASS', 'a. missing, zero and invalid waitSec: original keys, all replies < %g s' % PROMPT)

    latencies = []
    for _ in range(20):
        poll = venue.held(venue.start())
        latencies.append(wake_command(venue, poll))
    report('info', 'b. command wake median %.2f ms, maximum %.2f ms (20 rounds)' %
           (1000 * statistics.median(latencies), 1000 * max(latencies)))
    report('PASS', 'b. every command woke its held poll < %g s; ack/result reached every caller' % PROMPT)

    for mode in ('input', 'live', 'detail'):
        v = server.venue('wake-' + mode)
        poll = v.held(v.start())
        start = time.monotonic()
        if mode == 'input':
            response = server.request('/api/input/' + v.app, {'tool': 'tc_key_down', 'args': {'key': 'a'}})
            require(response.status == 202, 'input was not accepted')
        elif mode == 'live':
            server.request('/api/live/' + v.app + '/view', {}).ok()
        else:
            server.request('/api/log/' + v.app).ok()
        reply = poll.get(PROMPT)
        body = reply.ok()
        require(reply.ended - start < PROMPT and body.get('waitSec') == 25, mode + ' wake was late or not held')
        held_closed(reply)
        if mode == 'input':
            require(len(body.get('cmds', [])) == 1 and body['cmds'][0].get('tool') == 'tc_key_down',
                    'input did not reach the venue')
            v.poll(ack=[body['cmds'][0]['id']]).ok()
        elif mode == 'live':
            require(isinstance(body.get('live'), dict), 'first empty /view did not request live')
            immediate = v.poll(25)
            require(immediate.elapsed < PROMPT and immediate.ok().get('waitSec') == 0,
                    'available live object was held')
        else:
            require(body.get('pollMs') == 500, 'detail view did not request fast polls')
        poll.client.close()
        report('PASS', 'b. ' + mode + ' releases a held poll < %g s with the expected payload' % PROMPT)

    v = server.venue('expiry')
    client = Client(server.port, 4)
    poll = v.held(v.start(2, client))
    reply = poll.get(3)
    empty(reply, 2)
    require(2 <= reply.elapsed <= 3, 'two-second poll expired outside 2-3 s')
    require(client.conn.sock is None, 'expired poll retained its connection')
    client.close()
    next_poll = v.start(0)
    empty(next_poll.get(PROMPT))
    require(next_poll.socket is not poll.socket, 'next poll reused the expired connection')
    next_poll.client.close()
    report('PASS', 'c. waitSec 2 expires in 2-3 s with close; the next poll uses a new connection')
    wake_command(v, v.held(v.start(1000)))
    report('PASS', 'c. default server grants 25 for waitSec 1000, checked by an early wake')

    for other in (False, True):
        v = server.venue('supersede-' + ('other' if other else 'run'))
        first = v.held(v.start())
        run = 'run-two' if other else v.run
        second = v.start(run=run)
        old = first.get(PROMPT)
        body = empty(old, 25)
        require(body.get('superseded') == ('other' if other else 'run'), 'wrong supersession reason')
        require(old.ended - second.started < PROMPT, 'supersession took at least %g s' % PROMPT)
        v.held(second)
        caller = v.command()
        newest = second.get(PROMPT)
        held_closed(newest)
        require(newest.ended - caller.started < PROMPT, 'newer poll command wake was late')
        v.answer(newest, run)
        v.command_reply(caller)
        require(old.body['cmds'] == [], 'older run received the newer command')
        first.client.close(); second.client.close()
        report('PASS', 'd. superseded ' + ('other' if other else 'run') +
               ' reply is empty/close < %g s; only the newer held poll receives the command' % PROMPT)

    v = server.venue('supersede-live')
    first = v.held(v.start())
    payload = frame([(v.body(run='run-two'), b''),
                     ({'frame': 1, 'at': int(time.time() * 1000), 'step': 0}, b'')])
    live = server.request('/api/v/' + v.app + '/live', payload, v.token,
                          content_type='application/vnd.anchorbolt.frames')
    live.ok()
    old = first.get(PROMPT)
    require(empty(old, 25).get('superseded') == 'other', 'other run live frame did not supersede held poll')
    require(old.ended - (live.ended - live.elapsed) < PROMPT, 'live frame supersession was not prompt')
    first.client.close()
    v.run = 'run-two'
    wake_command(v, v.held(v.start()))
    report('PASS', 'd. another run live frame supersedes the holder with other; its slot is reusable')

    v = server.venue('result')
    first = v.held(v.start())
    caller = v.command()
    reply = first.get(PROMPT)
    held_closed(reply)
    body = reply.ok()
    require(len(body.get('cmds', [])) == 1, 'result fixture did not get a command')
    ident = body['cmds'][0]['id']
    held = v.held(v.start(ack=[ident]))
    reply = v.poll(results=[{'id': ident, 'ok': True, 'result': {'marker': v.app}}])
    require(reply.elapsed < PROMPT and 'waitSec' not in reply.ok(), 'result-bearing short poll was held')
    v.command_reply(caller)
    old = held.get(PROMPT)
    require(empty(old, 25).get('superseded') == 'run' and old.ended - (reply.ended - reply.elapsed) < PROMPT,
            'result-bearing short poll did not release held poll promptly')
    first.client.close(); held.client.close()
    report('PASS', 'd. result-bearing short poll settles the caller and supersedes the held poll at once')

    # Bodies over the retention limit must still be accepted as short polls.
    v = server.venue('large-body')
    reply = v.poll(25, padding='x' * (65 * 1024))
    require(reply.elapsed < PROMPT, 'large control body was held')
    empty(reply, 0)
    report('PASS', 'a. control body over 64 KiB is answered at once with waitSec 0')
    reply = server.request('/api/v/' + v.app + '/control', v.body(25, padding='x' * (60 * 1024)),
                           v.token, headers={'X-Held-Padding': 'x' * (6 * 1024)})
    require(reply.elapsed < PROMPT, 'control body and headers over 64 KiB were held')
    empty(reply, 0)
    report('PASS', 'a. combined body and headers over 64 KiB are answered promptly with waitSec 0')
    reply = v.poll(25, closing=True)
    require(reply.elapsed < PROMPT, 'closing control poll was held')
    empty(reply, 0)
    report('PASS', 'a. closing control poll is answered at once with waitSec 0')


def capacity(cap, zero):
    venues = [cap.venue('cap-%d' % i) for i in range(4)]
    held = [v.held(v.start()) for v in venues[:3]]
    for _ in range(3):
        reply = venues[3].poll(25)
        empty(reply, 0)
        require(reply.elapsed < PROMPT, 'over-capacity poll was not immediate')
    wake_command(venues[0], held[0])
    fourth = venues[3].held_when_free('a freed slot was not used again')
    wake_command(venues[3], fourth)
    for v, poll in zip(venues[1:3], held[1:]):
        wake_command(v, poll)
    lines = cap.log.read_text().splitlines()
    warnings = [line for line in lines if re.search(r'warn', line, re.I) and
                ('held' in line.lower() or '--max-held-polls' in line)]
    require(len(warnings) == 1, 'expected one held-poll capacity warning, got %d' % len(warnings))
    require('up to 3 held control polls' in '\n'.join(lines), 'capacity missing from startup line')
    report('PASS', 'e. three held slots, immediate fourth, slot reuse, one warning and startup capacity')
    v = zero.venue('zero')
    reply = v.poll(25)
    empty(reply, 0)
    require(reply.elapsed < PROMPT, 'zero-capacity server held a poll')
    require('held control polls' not in zero.log.read_text(), 'zero capacity advertised in the startup line')
    report('PASS', 'e. --max-held-polls 0 answers at once with waitSec 0')
    for value in ('-1', 'x', '999999'):
        p = subprocess.run([zero.binary, 'serve', '--data', str(zero.directory / ('bad-' + value)),
                            '--bind', HOST, '--port', str(zero.port), '--max-held-polls', value],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=3)
        require(p.returncode != 0 and b'--max-held-polls' in p.stdout,
                'bad held-poll option was not rejected by name')
    report('PASS', 'e. -1, x and 999999 exit nonzero naming --max-held-polls')


def revocation(server):
    v = server.venue('dashboard-revoke')
    poll = v.held(v.start())
    start = time.monotonic()
    server.request('/api/admin/agent/revoke', {'id': v.app}).ok()
    reply = poll.get(PROMPT)
    refused(reply, 401)
    held_closed(reply)
    require(reply.ended - start < PROMPT, 'dashboard revocation did not wake at once')
    poll.client.close()
    report('PASS', 'f. dashboard revoke wakes held poll with 401 and no commands < %g s' % PROMPT)
    v = server.venue('dashboard-revoke-missing')
    poll = v.held(v.start())
    server.cli('revoke', v.app)
    start = time.monotonic()
    reply = server.request('/api/admin/agent/revoke', {'id': v.app})
    require(reply.status == 404, 'already-revoked agent did not return 404')
    reply = poll.get(PROMPT)
    refused(reply, 401)
    held_closed(reply)
    require(reply.ended - start < PROMPT, 'already-revoked agent did not wake at once')
    poll.client.close()
    report('PASS', 'f. dashboard revoke after CLI revoke returns 404 and wakes held poll with 401 and no commands < %g s' % PROMPT)
    callers = []
    for operation in ('revoke', 'new'):
        v = server.venue('cli-' + operation)
        poll = v.held(v.start())
        server.cli(operation, v.app)
        caller = v.command()
        callers.append(caller)
        reply = poll.get(PROMPT)
        refused(reply, 401)
        held_closed(reply)
        require(reply.ended - caller.started < PROMPT, 'old token was not refused promptly on command wake')
        poll.client.close()
        report('PASS', 'f. CLI ' + operation + ': old held token gets 401 without commands')
    # Both callers have already been running while the other case was checked.
    for caller in callers:
        caller_failed(caller)
    report('PASS', 'f. CLI revoke/replacement command callers receive error/timeout replies')


def registry(server):
    early, late, recovered = [server.venue('roster-' + name) for name in ('early', 'late', 'recovered')]
    first = early.held(early.start())
    second = late.held(late.start())
    path = server.data / 'config/apps.json'
    original = path.read_bytes()
    backup = server.directory / 'apps.saved.json'
    backup.write_bytes(original)
    caller = None
    try:
        temporary = path.with_name('apps.smoke.json')
        temporary.write_text('{broken JSON\n')
        temporary.replace(path)
        start = time.monotonic()
        # A whoami access starts the unreadable-registry grace clock.
        server.request('/api/v/whoami', proto_fields(), early.token).ok()
        caller_early = early.command()
        reply = first.get(PROMPT)
        require(reply.ended - start < PROMPT, 'grace-period hand-over was not prompt')
        held_closed(reply)
        early.answer(reply)
        early.command_reply(caller_early)
        require(time.monotonic() - start < 4, 'grace-period result missed the four-second limit')
        first.client.close()
        report('PASS', 'g. held poll released within the unreadable-registry grace is served')

        def expired():
            probe = server.request('/api/v/whoami', proto_fields(), late.token)
            require(probe.status in (200, 500), 'registry probe returned an unexpected status')
            if probe.status == 500:
                refused(probe, 500)
                return True
            return False
        until(expired, max(0, start + 6 - time.monotonic()), 'registry four-second limit did not expire within six seconds')
        caller = late.command()
        reply = second.get(PROMPT)
        refused(reply, 500)
        held_closed(reply)
        second.client.close()
        report('PASS', 'g. held poll released after the registry limit gets 500 server_error without commands')
    finally:
        temporary = path.with_name('apps.smoke.json')
        temporary.write_bytes(original)
        temporary.replace(path)
    wake_command(recovered, recovered.held(recovered.start()))
    report('PASS', 'g. restoring apps.json permits held polls and command hand-over again')
    if caller:
        caller_failed(caller)
        report('PASS', 'g. command withheld during registry failure receives an error/timeout reply')


def contact(server):
    v = server.venue('contact')
    held = v.held(v.start())
    state = server.state(v.app)
    require(state.get('control') == 'held' and state.get('live') is True, 'held/live disagree')
    short = v.poll()
    short.ok()
    empty(held.get(PROMPT), 25)
    held.client.close()
    start = short.ended - short.elapsed
    state = server.state(v.app)
    require(state.get('control') == 'polling' and state.get('live') is True, 'short poll is not polling/live')

    def gone():
        state = server.state(v.app)
        kind = state.get('control')
        require(kind in ('polling', 'gone'), 'unexpected contact state after short poll')
        require(state.get('live') is (kind != 'gone'), 'control/live disagree')
        if kind == 'gone':
            require(time.monotonic() - start >= 10, 'app became gone before ten seconds')
            return True
        return False
    until(gone, 13 - (time.monotonic() - short.ended), 'app did not become gone within 13 s')
    reply = server.request('/api/command/' + v.app, {'action': 'list_tools'})
    require(reply.elapsed < PROMPT, 'command to gone app was not refused at once')
    body = reply.ok()
    require(body.get('ok') is False and bool(body.get('error')), 'command to gone app was accepted')
    report('PASS', 'h. held/polling/gone and live agree; gone in 10-13 s, command refused < %g s' % PROMPT)


def departed(server):
    v, next_venue = server.venue('departed'), server.venue('next-slot')
    poll = v.held(v.start())
    start = time.monotonic()
    poll.client.close()
    caller = v.command()  # Queue immediately after departure, before checking slot reclamation.
    replacement = next_venue.held_when_free('departed peer did not free its slot within 3 s')
    require(time.monotonic() - start < 3, 'slot reclamation took at least 3 s')

    def next_poll():   # the command is sent, not necessarily queued yet
        reply = v.poll(25)
        require(reply.elapsed < PROMPT and reply.ok().get('waitSec') == 0, 'queued command was held behind capacity')
        return reply if reply.body['cmds'] else None
    v.answer(until(next_poll, 3, 'queued command did not reach the next poll'))
    v.command_reply(caller)
    wake_command(next_venue, replacement)
    require(poll.task.done.wait(1), 'closed client reader did not finish')
    report('PASS', 'i. disconnected socket frees its slot < 3 s; the next poll of its run gets the queued command')

    v = server.venue('half-closed')
    poll = v.held_when_free('the only slot was not free again')
    start = time.monotonic()
    poll.socket.shutdown(socket.SHUT_WR)
    reply = poll.get(3)
    body = empty(reply, 25)
    require(time.monotonic() - start < 3, 'half-closed poll did not reply within three seconds')
    require({'cmds', 'live', 'pollMs', 'want', 'proto', 'protoMin', 'protoMax', 'waitSec'} <= set(body),
            'half-closed reply lost protocol fields')
    require(all(isinstance(body[k], str) for k in ('proto', 'protoMin', 'protoMax')),
            'half-closed reply has invalid protocol fields')
    poll.client.close()
    report('PASS', 'i. sending-side shutdown receives a complete 200 JSON reply with empty commands and close < 3 s')


class Relay:
    """One TCP connection; blackout retains both peers without forwarding data."""
    def __init__(self, port, target):
        self.listener = socket.socket()
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind((HOST, port))
        self.listener.listen(1)
        self.listener.settimeout(3)
        self.target = target
        self.blackout = threading.Event()
        self.stopped = threading.Event()
        self.lock = threading.Lock()
        self.task = Task(self.run)

    def run(self):
        with self.listener:
            client, _ = self.listener.accept()
        with client, socket.create_connection((HOST, self.target), timeout=2) as server:
            peers = (client, server)
            end = time.monotonic() + 30
            while not self.stopped.is_set() and time.monotonic() < end:
                if self.blackout.is_set():
                    self.stopped.wait(min(0.05, max(0, end - time.monotonic())))
                    continue
                ready, _, _ = select.select(peers, [], [], min(0.05, max(0, end - time.monotonic())))
                with self.lock:
                    if self.blackout.is_set():
                        continue
                    for source in ready:
                        data = source.recv(65536)
                        if not data:
                            return
                        (server if source is client else client).sendall(data)

    def cut(self):
        with self.lock:
            self.blackout.set()

    def close(self):
        self.stopped.set()
        self.task.get(3)


def blackhole(server, port):
    v = server.venue('blackhole')
    relay = Relay(port, server.port)
    poll = None
    try:
        poll = v.held(v.start(1000, Client(port, 28)))
        relay.cut()
        last_held = time.monotonic()
        end = poll.started + 7
        while True:
            state = server.state(v.app)
            if state.get('control') != 'held':
                break
            require(state.get('live') is True, 'blackholed held poll is not live')
            last_held = time.monotonic()
            require(last_held < end, 'blackholed poll outlived its granted wait')
            CANCEL.wait(0.025)
        elapsed = time.monotonic() - poll.started
        require(5 <= elapsed <= 7 and last_held - poll.started >= 4.8,
                'blackholed poll did not remain held until its five-second cap')
        require(state.get('control') == 'polling' and state.get('live') is True,
                'blackholed expiry did not become polling/live')
        released = time.monotonic()

        def gone():
            state = server.state(v.app)
            require(state.get('live') is (state.get('control') != 'gone'), 'relay control/live disagree')
            return state.get('control') == 'gone'
        until(gone, 13, 'blackholed app was not gone within 13 s of wait expiry')
        require(not poll.task.done.is_set(), 'relay unexpectedly forwarded the reply')
        report('info', 'i. silent relay: held %.2f s, gone %.2f s after expiry' %
               (elapsed, time.monotonic() - released))
        report('PASS', 'i. silent relay remains held until wait expiry, then becomes gone within 13 s')
    finally:
        relay.close()
        if poll:
            poll.client.close()
            require(poll.task.done.wait(2), 'relay client reader did not finish')


def offline(server):
    v = server.venue('records-only-offline')
    heartbeat = v.records()
    last_record_started = heartbeat.ended - heartbeat.elapsed
    stop = threading.Event()
    counts = []

    def renew():
        while not stop.is_set() and not CANCEL.is_set():
            client = Client(server.port, 7)
            try:
                reply = v.poll(1000, client)
                empty(reply, 5)
                counts.append(reply)
            finally:
                client.close()
    renewal = Task(renew)
    try:
        until(lambda: server.state(v.app).get('control') == 'held', 3, 'offline fixture was not held')
        start = time.monotonic()

        def is_offline():
            if renewal.done.is_set():
                renewal.get(0)
                raise AssertionError('offline renewal stopped early')
            state = server.state(v.app)
            require(state.get('control') in ('held', 'polling') and state.get('live') is True,
                    'renewing venue became unreachable')
            if state.get('offline') is True:
                require(time.monotonic() - last_record_started >= 15,
                        'records-only offline flag appeared before --offline-after 15')
            return state.get('offline') is True and state.get('control') == 'held'
        until(is_offline, 30, 'held polls kept the records-only offline flag false')
        require(len(counts) >= 2, 'offline fixture did not renew its held polls')
        report('info', 'i. records-only offline flag after %.2f s of held polls' % (time.monotonic() - start))
        report('PASS', 'i. one heartbeat then continuously renewed held polls becomes offline with --offline-after 15')
    finally:
        stop.set()
        renewal.get(7)


def short_cap(server):
    v = server.venue('short-cap')
    wake_command(v, v.held(v.start(1000)), 5)
    report('PASS', 'c. --offline-after 15 grants 5 for waitSec 1000, checked by an early wake')


def many_held(server, count, prefix):
    venues = [server.venue('%s-%03d' % (prefix, i)) for i in range(count)]
    polls = [v.start() for v in venues]

    def all_held():
        require(all(not p.task.done.is_set() for p in polls), 'a bulk poll completed before all were held')
        apps = server.apps()
        return all(apps.get(v.app, {}).get('control') == 'held' and
                   apps[v.app].get('live') is True for v in venues)
    until(all_held, 8, 'bulk polls were not all held')
    return venues, polls


def process_exited(pid):
    # The shell owns serve: a zombie is exited but awaits the shell's wait.
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return True
    p = subprocess.run(['ps', '-o', 'stat=', '-p', str(pid)], stdout=subprocess.PIPE,
                       stderr=subprocess.DEVNULL, timeout=1)
    return p.returncode == 0 and p.stdout.strip().startswith(b'Z')


def shutdown(server, count):
    _, polls = many_held(server, count, 'stop')
    require('up to %d held control polls' % count in server.log.read_text(), 'shutdown capacity missing at startup')
    start = time.monotonic()
    os.kill(server.pid, signal.SIGTERM)
    for poll in polls:
        reply = poll.get(max(0, start + 3 - time.monotonic()))
        empty(reply, 25)
        poll.client.close()
    until(lambda: process_exited(server.pid), max(0, start + 3 - time.monotonic()),
          'serve did not exit within three seconds')
    require(time.monotonic() - start < 3, 'shutdown exceeded three seconds')
    report('PASS', 'j. SIGTERM: %d complete HTTP 200 held replies and serve exit < 3 s' % count)


class Trickle:
    """Unfinished login JSON: send bytes until its first refusal, then drain it."""
    def __init__(self, port):
        self.sent = threading.Event()
        self.client = socket.create_connection((HOST, port), timeout=2)
        self.started = None
        self.task = Task(self.run)

    def run(self):
        with self.client as sock:
            self.started = time.monotonic()
            sock.sendall(('POST /api/login HTTP/1.1\r\nHost: %s\r\n'
                          'Content-Type: application/json\r\nContent-Length: 1000\r\n'
                          'Connection: close\r\n\r\n{' % HOST).encode())
            self.sent.set()
            deadline = self.started + 18
            next_byte = self.started + 0.25
            data = b''
            first_status_at = None
            closed = False
            while time.monotonic() < deadline:
                now = time.monotonic()
                ready, _, _ = select.select([sock], [], [], max(0, min(deadline, next_byte) - now))
                if ready:
                    try:
                        chunk = sock.recv(65536)
                    except ConnectionResetError:
                        chunk = b''
                    if not chunk:
                        closed = True
                        break
                    data += chunk
                    if first_status_at is None and b'\r\n' in data:
                        first_status_at = time.monotonic()
                        next_byte = deadline  # No more upload once refused.
                if time.monotonic() >= next_byte and first_status_at is None:
                    try:
                        sock.sendall(b' ')
                    except OSError:
                        pass  # A failed write is not proof of an HTTP refusal.
                    next_byte = time.monotonic() + 0.25
            require(closed, 'unfinished login connection was not cut within 18 s')
            require(data.startswith(b'HTTP/1.1 408 ') or data.startswith(b'HTTP/1.0 408 '),
                    'unfinished login did not receive 408 as its first status')
            require(first_status_at is not None and 8 <= first_status_at - self.started <= 17,
                    'unfinished login timeout outside 8-17 s')
            head, body = data.split(b'\r\n\r\n', 1)
            lengths = [int(line.split(b':', 1)[1]) for line in head.split(b'\r\n')[1:]
                       if line.lower().startswith(b'content-length:')]
            require(len(lengths) == 1 and len(body) == lengths[0], 'unfinished login refusal was incomplete')
            return first_status_at - self.started

    def close(self):
        try:
            self.client.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.client.close()


def latency(section, server, apps, records):
    # A records POST is answered once its rows are flushed: its limit is for
    # serve only while the data directory is in memory. Returns what was limited.
    for label, values in (('GET /api/apps', apps), ('records POST', records)):
        p99 = sorted(values)[math.ceil(0.99 * len(values)) - 1]
        report('info', '%s. %s: n=%d, p99 %.2f ms' % (section, label, len(values), p99 * 1000))
        if label == 'records POST' and not server.in_memory:
            report('SKIP', '%s. records POST p99 < 500 ms (%.2f ms; the data directory is on a disk)' %
                   (section, p99 * 1000))
            return 'GETs'
        require(p99 < 0.5, label + ' p99 reached 500 ms')
    return 'both'


def load(server):
    baseline = server.threads()
    record_venue = server.venue('load-records')
    venues, polls = many_held(server, 100, 'load')
    stop_sampling = threading.Event()
    samples = []
    missing_sample = []

    def sample():
        end = time.monotonic() + 50
        while not stop_sampling.is_set() and time.monotonic() < end:
            n = server.threads()
            if n is None:
                missing_sample.append(True)
            else:
                samples.append(n)
            stop_sampling.wait(0.1)
    sampler = Task(sample)
    tricklers = []
    try:
        tricklers = [Trickle(server.port) for _ in range(30)]
        for trickler in tricklers:
            require(trickler.sent.wait(3), 'login trickler did not send its prefix')
        apps_latency, records_latency = [], []
        deadline = time.monotonic() + 10
        for _ in range(50):
            if time.monotonic() >= deadline:
                break
            apps = server.request('/api/apps')
            apps.ok()
            apps_latency.append(apps.elapsed)
            records_latency.append(record_venue.records().elapsed)
        require(len(apps_latency) >= 10, 'fewer than ten latency rounds completed in ten seconds')
        timed = latency('k', server, apps_latency, records_latency)
        require(all(not p.task.done.is_set() for p in polls), 'held polls ended during traffic measurements')
        report('PASS', 'k. %d apps GETs and records POSTs are all 200, %s p99 < 500 ms under held polls and tricklers' %
               (len(apps_latency), timed))

        # Observe both continued service and held state until every body timeout.
        def cut():
            apps = server.apps()
            require(all(apps.get(v.app, {}).get('control') == 'held' for v in venues),
                    'a held poll ended while unfinished login bodies remained')
            return all(t.task.done.is_set() for t in tricklers)
        until(cut, max(0, tricklers[0].started + 18 - time.monotonic()),
              'unfinished login bodies exceeded their deadlines')
        times = [t.task.get(0) for t in tricklers]
        report('info', 'k. %d unfinished logins cut in %.2f-%.2f s' % (len(times), min(times), max(times)))
        report('PASS', 'k. unfinished logins receive complete 408 replies within normal limits; all 100 polls remain held')
        # Sixty unfinished headers fill the forty ordinary workers and their queue.
        blockers = []
        probe = None
        try:
            for _ in range(60):
                sock = socket.create_connection((HOST, server.port), timeout=2)
                blockers.append(sock)
                sock.sendall(('GET /api/apps HTTP/1.1\r\nHost: %s\r\n' % HOST).encode())
            probe = Exchange(Client(server.port, 5), '/api/apps', MISSING)
            require(not probe.task.done.wait(0.2), 'ordinary worker saturation did not queue /api/apps')
            cut_at = time.monotonic()
            for sock in blockers:
                sock.shutdown(socket.SHUT_RDWR)
                sock.close()
            blockers.clear()
            reply = probe.get(PROMPT)
            reply.ok()
            require(reply.ended - cut_at < PROMPT, '/api/apps did not recover promptly after cutting ordinary connections')
            apps = {a['id']: a for a in reply.body}
            require(all(apps.get(v.app, {}).get('control') == 'held' for v in venues) and
                    all(not p.task.done.is_set() for p in polls), 'ordinary worker saturation released held polls')
            report('PASS', 'k. 60 ordinary connections queue /api/apps; cutting them restores service with all 100 polls held')
        finally:
            for sock in blockers:
                sock.close()
            if probe:
                probe.client.close()

        for poll in polls:
            reply = poll.get(max(0, poll.started + 28 - time.monotonic()))
            empty(reply, 25)
            poll.client.close()
        ended = time.monotonic()
    finally:
        for trickler in tricklers:
            trickler.close()
        for poll in polls:
            poll.client.close()
        stop_sampling.set()
        sampler.get(3)
    if baseline is None or missing_sample or not samples:
        report('SKIP', 'k. thread bounds: ab_threads unavailable on this platform')
        return
    bound = 4 * 2 + 32 + 100 + 12
    report('info', 'k. threads: start %d, peak %d, allowed %d' % (baseline, max(samples), bound))
    require(max(samples) <= bound, 'thread peak exceeds base pool maximum + held + 12')
    final = [None]

    def settled():
        final[0] = server.threads()
        return final[0] is None or final[0] <= baseline + 2
    until(settled, max(0, ended + 45 - time.monotonic()), 'threads did not return near start within 45 s')
    if final[0] is None:
        report('SKIP', 'k. thread recovery: ab_threads became unavailable')
    else:
        report('PASS', 'k. threads peak %d <= %d; return to %d <= start %d + 2 within 45 s' %
               (max(samples), bound, final[0], baseline))


def closing(server):
    # All 32 slots in use. One app then sends a control request on a fresh
    # connection every 30 ms and leaves each socket open after its reply, with
    # 40 of the 48 ordinary workers busy: the closing connections count against
    # --max-held-polls and leave the rest of the ordinary workers alone.
    venues, polls = many_held(server, 31, 'closing')
    x, record_venue = server.venue('closing-x'), server.venue('closing-records')
    polls.append(x.held(x.start()))
    busy, sent = [], []
    stop = threading.Event()

    def flood():
        end = time.monotonic() + 5
        while not stop.is_set() and not CANCEL.is_set() and time.monotonic() < end:
            sock = socket.create_connection((HOST, server.port), timeout=5)
            sent.append(sock)
            body = json.dumps(x.body(25)).encode()
            sock.sendall(('POST /api/v/%s/control HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n'
                          'Content-Type: application/json\r\nContent-Length: %d\r\n\r\n'
                          % (x.app, HOST, x.token, len(body))).encode() + body)
            stop.wait(0.03)
    try:
        for _ in range(40):
            sock = socket.create_connection((HOST, server.port), timeout=2)
            busy.append(sock)
            sock.sendall(('GET /api/apps HTTP/1.1\r\nHost: %s\r\n' % HOST).encode())
        flooder = Task(flood)
        until(lambda: len(sent) >= 20, 3, 'control requests on fresh connections were not sent')
        apps_latency, records_latency = [], []
        end = time.monotonic() + 1.5
        while time.monotonic() < end:
            apps = server.request('/api/apps')
            state = {a['id']: a for a in apps.ok()}
            require(all(state.get(v.app, {}).get('control') == 'held' for v in venues),
                    'another app lost its held poll')
            apps_latency.append(apps.elapsed)
            records_latency.append(record_venue.records().elapsed)
        stop.set()
        flooder.get(3)
        # All but the one still held have an answer; the short poll releases it.
        until(lambda: len(select.select(sent, [], [], 0)[0]) >= len(sent) - 1, 5,
              'requests on fresh connections were not answered')
        x.poll().ok()
        timed = latency('l', server, apps_latency, records_latency)
        kinds = {'superseded': 0, 'not held': 0, 'other': 0}
        for sock in sent:
            sock.settimeout(PROMPT)
            response = http.client.HTTPResponse(sock)
            response.begin()
            body = json.loads(response.read())
            require(response.status == 200 and body.get('cmds') == [], 'unexpected reply on a fresh connection')
            kind = 'superseded' if body.get('superseded') == 'run' else 'not held' if body.get('waitSec') == 0 else 'other'
            kinds[kind] += 1
        report('info', 'l. %d requests: %d held and superseded, %d answered at once' %
               (len(sent), kinds['superseded'], kinds['not held']))
        require(kinds['other'] == 0 and kinds['superseded'] > 0 and kinds['not held'] > 0,
                'requests of one app were not split into held and answered at once')
        report('PASS', 'l. closing connections count as held polls: 31 other polls stay held, %s p99 < 500 ms' % timed)
    finally:
        stop.set()
        for sock in busy + sent:
            sock.close()
        for poll in polls:
            poll.client.close()


def run_section(label, fn):
    report('info', 'checking ' + label)
    try:
        fn()
    except Exception as error:
        # Assertion text is supplied here, never by a request/CLI payload.
        detail = str(error) if isinstance(error, AssertionError) else type(error).__name__
        report('FAIL', label + ': ' + detail)


def main():
    deadline = time.monotonic() + 75
    binary, scratch, version, count, relay_port, data, memory = sys.argv[1:]
    root = pathlib.Path(scratch)
    servers = {}
    for line in (root / 'servers.tsv').read_text().splitlines():
        name, port, pid = line.split('\t')
        servers[name] = Server(name, int(port), int(pid), root, binary, version,
                               pathlib.Path(data), bool(memory))
    ready = [Task(s.ready) for s in servers.values()]
    for task in ready:
        task.get(16)
    require('up to 256 held control polls' in servers['main'].log.read_text(),
            'default held-poll capacity missing from startup line')
    report('PASS', 'e. default startup line advertises up to 256 held control polls')
    sections = [
        ('a-d immediate, wakes, expiry and supersession', lambda: basic(servers['main'])),
        ('e capacity and option validation', lambda: capacity(servers['cap'], servers['zero'])),
        ('f token revocation/replacement', lambda: revocation(servers['main'])),
        ('g registry grace/refusal/recovery', lambda: registry(servers['roster'])),
        ('h contact states', lambda: contact(servers['main'])),
        ('i socket departure', lambda: departed(servers['peer'])),
        ('i silent relay', lambda: blackhole(servers['short'], int(relay_port))),
        ('i records-only offline', lambda: offline(servers['short'])),
        ('c offline-after wait cap', lambda: short_cap(servers['short'])),
        ('j shutdown', lambda: shutdown(servers['stop'], int(count))),
        ('k concurrent traffic and threads', lambda: load(servers['load'])),
        ('l connections closing after held polls', lambda: closing(servers['closing'])),
    ]
    jobs = [Task(lambda label=label, fn=fn: run_section(label, fn)) for label, fn in sections]
    for job in jobs:
        job.get(max(0, deadline - time.monotonic()))
    require(not FAILURES, 'one or more sections failed')


if __name__ == '__main__':
    try:
        main()
    except Exception as error:
        detail = str(error) if isinstance(error, AssertionError) else type(error).__name__
        report('FAIL', 'long-poll checks: ' + detail)
    finally:
        CANCEL.set()
        with RESOURCE_LOCK:
            connections = list(CONNECTIONS)
            tasks = list(TASKS)
        for client in connections:
            client.close()
        end = time.monotonic() + 2
        for task in tasks:
            task.thread.join(timeout=max(0, end - time.monotonic()))
    sys.exit(1 if FAILURES else 0)
