"""Fixtures and disk assertions for log-folders-smoke.sh (python3 -I)."""
import collections
import datetime
import fcntl
import hashlib
import http.server
import json
import os
from pathlib import Path
import re
import signal
import stat
import subprocess
import sys
import threading
import time
import urllib.parse


def read(path):
    return json.loads(Path(path).read_text())


def write(path, value):
    path = Path(path)
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(value) + '\n')
    temporary.replace(path)


def rows(paths):
    result = []
    for path in sorted(paths):
        for line in path.read_bytes().splitlines(keepends=True):
            if line.endswith(b'\n'):
                result.append(json.loads(line))
    return result


def lines(paths):
    result = []
    for path in sorted(paths):
        result.extend(line.decode().rstrip('\r\n') for line in path.read_bytes().splitlines(keepends=True)
                      if line.endswith(b'\n'))
    return result


def require(value, message):
    if not value:
        raise AssertionError(message)


def shared_clock():
    # For a time that another process compares with its own. Not time.monotonic():
    # on macOS with Python 3.9 it starts near 0 in every process. This clock is
    # one for the whole system on Linux and macOS.
    return time.clock_gettime(time.CLOCK_MONOTONIC)


def check_shared_clock():
    # Age this process first: a clock that starts at 0 in every process then
    # reads less in the new child than it did here before.
    shared_clock()
    time.sleep(0.5)
    before = shared_clock()
    child = float(subprocess.check_output([sys.executable, '-I', __file__, 'clock'], text=True))
    require(before <= child <= shared_clock(), 'the clock differs between two processes')


def app():
    directory = Path(os.environ['LF_RUN_DIR'])
    pid = os.getpid()
    with open(os.environ['AB_CHILDREN'], 'a') as f:
        stamp = subprocess.check_output(['ps', '-o', 'lstart=', '-p', str(pid)],
                                        env=dict(os.environ, LC_ALL='C'), text=True).strip()
        f.write('%d %s\n' % (pid, stamp))
    owner, run = os.environ['LF_APP'], directory.name + '-%07d' % pid
    output = os.environ.get('TRUSSC_LOG_FILE')
    write(directory / 'current.json', dict(pid=pid, run=run, file=output or ''))
    start = time.monotonic()

    def logger():
        n = 0
        expected = []
        first_at = None
        while True:
            target = int((directory / 'target').read_text())
            while n < target:
                n += 1
                line = 'app=%s run=%s line=%06d %s' % (owner, run, n, 'x' * 64)
                if output:
                    with open(output, 'a') as f:
                        f.write(line + '\n')
                else:
                    print(line, flush=True)
                if first_at is None:
                    first_at = shared_clock()
                expected.append(line)
            write(directory / ('emitted-%d.json' % pid), dict(owner=owner, pid=pid, run=run, lines=expected, firstAt=first_at))
            time.sleep(0.05)

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            if request.get('method') == 'tools/list':
                result = {'tools': [{'name': 'tc_get_health'}, {'name': 'tc_get_alerts'}]}
            else:
                name = request.get('params', {}).get('name')
                value = {'alerts': []} if name == 'tc_get_alerts' else dict(
                    pid=pid, fps=60, uptimeSec=time.monotonic() - start, folderApp=owner, folderRun=run)
                result = {'content': [{'type': 'text', 'text': json.dumps(value)}]}
            body = json.dumps({'jsonrpc': '2.0', 'id': request.get('id'), 'result': result}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    server = http.server.ThreadingHTTPServer(('127.0.0.1', int(os.environ['TRUSSC_MCP_PORT'])), Handler)
    threading.Thread(target=logger, daemon=True).start()
    server.serve_forever()


def server_rows(case, owner):
    root = case / 'data/apps' / owner
    return dict(log=rows(root.glob('log-*.jsonl')),
                records=rows(root.glob('heartbeat-*.jsonl')) + rows(root.glob('alert-*.jsonl')))


def webhook(port, output):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header('Content-Length', '0')
            self.end_headers()

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            with output.open('a') as f:
                f.write(json.dumps(body) + '\n')
            self.do_GET()

    http.server.HTTPServer(('127.0.0.1', port), Handler).serve_forever()


def verify_webhooks(case, max_copies=1):
    events = ('restart', 'up', 'stop')
    expected = collections.Counter(
        (r['owner'], r['data']['event'], r['data']['text'])
        for r in expected_records(case).values()
        if r['kind'] == 'event' and r['data']['event'] in events)
    runs = list((case / 'runs').iterdir())
    restarts = sum(len(list(p.glob('emitted-*.json'))) - 1 for p in runs)
    for event, count in (('restart', restarts), ('up', restarts), ('stop', sum(not (run / 'crashed.json').exists() for run in runs))):
        require(sum(n for (_, kind, _), n in expected.items() if kind == event) == count,
                event + ': spooled event count does not match runs')
    # The default Sink body calls the spool's text field "msg".
    actual = collections.Counter((r['app'], r['event'], r['msg'])
                                 for r in rows([case / 'notify.jsonl']) if r['event'] in events)
    require(expected and actual.keys() == expected.keys() and
            all(n <= actual[key] <= n * max_copies for key, n in expected.items()),
            'restart/up/stop webhook calls missing, excessive or foreign')
    print('restart, up and stop webhook calls match venue spools within delivery bounds')


def tag(spool):
    h = 2166136261
    for byte in spool.encode():
        h = ((h ^ byte) * 16777619) & 0xffffffff
    return '%08x' % h


def register(case, folder, owner):
    path = case / 'folders.json'
    folders = read(path) if path.exists() else {}
    require(str(folder) not in folders or folders[str(folder)] == owner, 'folder shared by two owners')
    folders[str(folder)] = owner
    write(path, folders)


def record_key(spool, seq):
    return spool + ':' + str(seq)


def canonical(key, aliases):
    seen = set()
    while key in aliases:
        require(key not in seen, 'cyclic takeover provenance')
        seen.add(key)
        key = aliases[key]
    return key


def record_content(row):
    return json.dumps(('heartbeat', row['health']) if 'health' in row else
                      ('event', row.get('event'), row.get('text'), row.get('origin')), sort_keys=True)


def registered_spools(case):
    result = {}
    for directory, owner in read(case / 'folders.json').items():
        folder = Path(directory)
        meta = read(folder / 'spool/spool.json')
        mark = read(folder / 'mark.json') if (folder / 'mark.json').exists() else {}
        result[tag(meta['id'])] = dict(owner=owner, taken=meta.get('taken') is True or mark.get('joined') is True)
    return result


def resolved_records(actual_rows, expected, aliases, spools, owner):
    key_of = lambda row: canonical(record_key(row.get('sp', ''), row.get('seq')), aliases)
    known = collections.Counter(key_of(r) for r in actual_rows if 'sp' in r and key_of(r) in expected)
    candidates = collections.defaultdict(list)
    for key, value in sorted(expected.items(), key=lambda item: (int(item[0].rsplit(':', 1)[1]), item[0])):
        spool = spools.get(key.rsplit(':', 1)[0], {})
        if value['owner'] == owner and spool.get('owner') == owner and spool.get('taken'):
            data = {'health': value['data']} if value['kind'] == 'heartbeat' else value['data']
            candidates[record_content(data)].append(key)
    resolved = {}
    for row in actual_rows:
        key = key_of(row)
        if key in expected or 'sp' not in row or spools.get(row['sp'], {}).get('owner') != owner:
            continue
        if key not in resolved:
            matches = [k for k in candidates[record_content(row)] if k.rsplit(':', 1)[0] != row['sp']]
            if not matches:
                continue
            # Reserve known copies first; keep repeats of one server key together.
            resolved[key] = next((k for k in matches if not known[k]), matches[0])
        known[resolved[key]] += 1
    return lambda row: resolved.get(key_of(row), key_of(row))


def expected_records(case):
    # Capture before each restart/stop too: an acknowledged segment may be pruned.
    path = case / 'records.json'
    saved = read(path) if path.exists() else {}
    alias_file = case / 'record-aliases.json'
    aliases = read(alias_file) if alias_file.exists() else {}
    for directory, owner in read(case / 'folders.json').items():
        spool = Path(directory) / 'spool'
        meta = read(spool / 'spool.json')
        sp = tag(meta['id'])
        for row in rows(spool.glob('rec-*.jsonl')):
            if row['kind'] not in ('event', 'heartbeat'):
                continue
            key = record_key(sp, row['seq'])
            if 'takenFrom' in row:
                source, seq = row['takenFrom']
                original = record_key(tag(source), seq)
                require(key not in aliases or aliases[key] == original, 'takeover identity reused')
                aliases[key] = original
            value = dict(owner=owner, kind=row['kind'], data=row['data'])
            require(key not in saved or saved[key] == value, 'record identity reused')
            saved[key] = value
    merged = {}
    for key, value in saved.items():
        key = canonical(key, aliases)
        require(key not in merged or merged[key] == value, 'taken record changed')
        merged[key] = value
    write(alias_file, aliases)
    write(path, merged)
    return merged


def verify(case, exact, max_copies=1, only_owner=None):
    folders = read(case / 'folders.json')
    expected = expected_records(case)
    aliases = read(case / 'record-aliases.json')
    spools = registered_spools(case)
    manifests = [dict(read(p), directory=p.parent) for p in case.glob('runs/*/emitted-*.json')]
    baseline = read(case / 'baseline.json') if (case / 'baseline.json').exists() else {}
    owners = set(folders.values()) | {m['owner'] for m in manifests}
    require(owners and manifests and expected, 'missing fixture logs or records')
    for owner in owners:
        if only_owner and owner != only_owner:
            continue
        actual = server_rows(case, owner)
        key_of = resolved_records(actual['records'], expected, aliases, spools, owner)
        old = baseline.get(owner, dict(log=[], records=[]))
        app_expected = collections.Counter(l for m in manifests if m['owner'] == owner for l in m['lines'])
        app_expected.update(r['text'] for r in old['log'] if r['src'] == 'app')
        app_actual = collections.Counter(r['text'] for r in actual['log'] if r['src'] == 'app')
        missing = app_expected - app_actual
        foreign = {line: n for line, n in app_actual.items() if line not in app_expected}
        require(app_expected and not missing and not foreign,
                owner + ': app lines missing or foreign: missing %d [%s]; foreign %d [%s]' %
                (sum(missing.values()), ', '.join(repr(line[:80]) for line in list(missing)[:3]),
                 sum(foreign.values()), ', '.join(repr(line[:80]) for line in list(foreign)[:3])))
        if max_copies == 1:
            require(app_actual == app_expected, owner + ': duplicate app lines')
        sup_expected = collections.Counter(r['text'] for r in old['log'] if r['src'] == 'sup')
        for directory, app_id in folders.items():
            if app_id != owner:
                continue
            paths = list(Path(directory).glob('anchorbolt-*.log'))
            require(paths, owner + ': missing supervisor file')
            content = lines(paths)
            # finish() writes this one line after the sender has joined. A later
            # start sends it; only the current terminal line is outside the drain.
            if content and 'stop path finished in ' in content[-1]:
                cursor = read(Path(directory) / 'push-cursor.json')['sup']
                tail = (content[-1] + '\n').encode()
                last = sorted(paths)[-1]
                require(cursor['file'] == last.name and cursor['offset'] in (last.stat().st_size, last.stat().st_size - len(tail)),
                        owner + ': terminal supervisor tail is not exactly the unsent stop-path line')
                if cursor['offset'] < last.stat().st_size:
                    content.pop()
            sup_expected.update(content)
        sup_actual = collections.Counter(r['text'] for r in actual['log'] if r['src'] == 'sup')
        require(sup_expected and not (sup_expected - sup_actual), owner + ': supervisor lines missing')
        # Memory fallback has no local supervisor file; its console/notes are
        # checked separately. All disk-only cases compare the whole multiset.
        if exact and max_copies == 1 and not (case / 'memory').exists():
            require(sup_actual == sup_expected, owner + ': duplicated or foreign supervisor lines')
        elif exact and (case / 'memory').exists():
            extra = sup_actual - sup_expected
            console = (case / 'runs/memory/console.log').read_text()
            require(extra and all(n == 1 for n in extra.values()), 'duplicate memory supervisor lines')
            require(all(text.split('] ', 1)[-1] in console for text in extra), 'foreign memory supervisor line')
            pid = read(case / 'runs/memory/current.json')['pid']
            require(any('app launched (pid %d)' % pid in text for text in extra), 'memory launch line missing')
            require(any('anchorbolt stopped' in text for text in extra), 'memory stop line missing')
        own_records = {k: v for k, v in expected.items() if v['owner'] == owner}
        counts = collections.Counter(key_of(r) for r in actual['records'] if 'sp' in r)
        require(counts and all(n <= max_copies for n in counts.values()), owner + ': excessive record copies')
        for key, value in own_records.items():
            require(counts[key] >= 1, owner + ': missing record ' + key)
            stored = next(r for r in actual['records'] if key_of(r) == key)
            if value['kind'] == 'event':
                require(all(stored.get(k) == value['data'].get(k) for k in ('event', 'text')), owner + ': event changed')
            else:
                require(stored['health'] == value['data'], owner + ': heartbeat changed')
        foreign = {k for k, v in expected.items() if v['owner'] != owner}
        require(not foreign.intersection(counts), owner + ': foreign records')
        if exact and not (case / 'memory').exists():
            old_keys = {key_of(r) for r in old['records'] if 'sp' in r}
            unknown = set(counts) - set(own_records) - old_keys
            if aliases or any(s['owner'] == owner and s['taken'] for s in spools.values()):
                # Taking over closes the current segment: a heartbeat the server took just
                # before can leave the disk between two captures. It names its app and run.
                runs = {m['run'] for m in manifests if m['owner'] == owner}
                beats = [r['health'] for r in actual['records'] if 'sp' in r and 'health' in r]
                require(all(beats.count(b) == 1 for b in beats), owner + ': heartbeat stored twice')
                apps = {key_of(r): r['health'].get('app', {}) for r in actual['records'] if 'health' in r}
                unknown = {k for k in unknown if apps.get(k, {}).get('folderApp') != owner or
                           apps[k].get('folderRun') not in runs}
            require(not unknown and set(counts) >= set(own_records) | old_keys, owner + ': unexpected records')
        for manifest in manifests:
            if manifest['owner'] == owner:
                # The short power-cut run may end before its first health poll.
                # Every heartbeat actually spooled still participates in exact counts.
                run = manifest['directory']
                cut = read(run / 'crashed.json') if (run / 'crashed.json').exists() else {}
                if cut.get('beforeHealth'):
                    continue
                require(any(r.get('health', {}).get('app', {}).get('pid') == manifest['pid']
                            for r in actual['records']), owner + ': heartbeat missing for app pid')
            else:
                require(not any(r.get('health', {}).get('app', {}).get('pid') == manifest['pid']
                                for r in actual['records']), owner + ': another app pid in heartbeat')
    print('app lines, supervisor lines, events and heartbeat identities match')


def evidence(case):
    def emit(path):
        item = dict(file=os.path.relpath(path, case))
        if path.name.startswith('last-log-folder-'):
            item['file'] = str(Path(item['file']).with_name('last-log-folder-....json'))
        try:
            content = ([json.loads(line) for line in path.read_text().splitlines()]
                       if path.suffix == '.jsonl' else read(path))
            if path.name == 'mark.json':
                content = {k: v for k, v in content.items() if k not in ('token', 'server')}
            item['content'] = content
        except (OSError, ValueError, AttributeError) as error:
            item['error'] = str(error)
            if path.name.startswith('last-log-folder-'):
                item['error'] = item['error'].replace(path.name, 'last-log-folder-....json')
        print(json.dumps(item, sort_keys=True))
        return item.get('content')

    def matching(root, pattern):
        try:
            paths = sorted(root.glob(pattern))
        except OSError as error:
            print(json.dumps(dict(file=os.path.relpath(root / pattern, case), error=str(error))))
            return
        for path in paths or [root / pattern]:
            emit(path)

    folders = emit(case / 'folders.json')
    emit(case / 'records.json')
    emit(case / 'record-aliases.json')
    for directory in folders if isinstance(folders, dict) else {}:
        folder = Path(directory)
        for name in ('mark.json', 'spool/spool.json', 'push-cursor.json'):
            emit(folder / name)
        for pattern in ('rec-*.jsonl', 'take-*.json'):
            matching(folder / 'spool', pattern)
    state = case / ('home/Library/Logs/anchorbolt' if sys.platform == 'darwin' else 'state/anchorbolt')
    matching(state, 'last-log-folder-*.json')
    for pattern in ('apps/*/heartbeat-*.jsonl', 'apps/*/alert-*.jsonl',
                    'apps/*/log-*.jsonl', 'apps/*/recpos.json', 'apps/*/logpos.json'):
        matching(case / 'data', pattern)


def concurrent_notices(case):
    text = ('another start sends for this app with the same token: the fleet server follows only one of them at a time, '
            'so some of what they send can be stored twice or be missing there. Give every app a token of its own')
    for name in ('a-together', 'b-same-time'):
        console = (case / 'runs' / name / 'console.log').read_text()
        require(console.count(text) == 1, name + ': console note missing or repeated')
        require(console.count('sending again from') <= 2, name + ': spool repeatedly resent')
    for directory, owner in read(case / 'folders.json').items():
        folder = Path(directory)
        require(sum(text in line for line in lines(folder.glob('anchorbolt-*.log'))) == 1,
                'supervisor note missing or repeated')
        sp = tag(read(folder / 'spool/spool.json')['id'])
        notes = [r for r in server_rows(case, owner)['records']
                 if r.get('sp') == sp and r.get('event') == 'note' and r.get('text') == text]
        require(len(notes) == 1, 'server note missing or repeated')
    notes = [r for r in expected_records(case).values()
             if r['kind'] == 'event' and r['data'].get('event') == 'note' and r['data'].get('text') == text]
    require(len(notes) == 2, 'expected exactly one spooled note for each concurrent start')


def equal_line_lengths(runs):
    lengths = set()
    for run in runs:
        manifests = [read(p) for p in run.glob('emitted-*.json')]
        require(len(manifests) == 1 and manifests[0]['lines'], run.name + ': expected one start with emitted lines')
        lengths.update(len(line.encode()) for line in manifests[0]['lines'])
    require(len(lengths) == 1, 'app lines have unequal byte lengths: ' + str(sorted(lengths)))


def verify_suffix(case, owner, first, runs):
    actual = collections.Counter(r['text'] for r in server_rows(case, owner)['log'] if r['src'] == 'app')
    problems = []
    for run in runs:
        manifests = [read(p) for p in run.glob('emitted-*.json')]
        require(len(manifests) == 1, run.name + ': expected one start')
        emitted = manifests[0]['lines']
        require(1 <= first <= len(emitted), run.name + ': no lines in the required suffix')
        missing, repeated = [], []
        for number, line in enumerate(emitted[first - 1:], first):
            if actual[line] == 0:
                missing.append(number)
            elif actual[line] != 1:
                repeated.append(number)
        if missing or repeated:
            problems.append('%s: missing line numbers %s; repeated line numbers %s' % (run.name, missing, repeated))
    require(not problems, '; '.join(problems))
    print('each start has every line from %d on exactly once' % first)


def inventory(root, excluded):
    result = {}
    for p in sorted(root.rglob('*')):
        if excluded == p or excluded in p.parents:
            continue
        relative = str(p.relative_to(root))
        s = p.lstat()
        result[relative] = [stat.S_IMODE(s.st_mode), 'dir' if p.is_dir() else hashlib.sha256(p.read_bytes()).hexdigest()]
    require(result, 'old layout inventory is empty')
    return result


def main(args):
    mode, *args = args
    if mode == 'app':
        app()
    elif mode == 'clock':
        print(repr(shared_clock()))
    elif mode == 'clock-check':
        check_shared_clock()
    elif mode == 'exec':
        os.setsid()
        os.umask(0o022)
        os.execv(args[0], args)
    elif mode == 'kill-group':
        pid = int(args[0])
        require(os.getpgid(pid) == pid, 'venue is not the process group leader')
        if len(args) > 1:
            run = Path(args[1])
            child = read(run / 'current.json')['pid']
            elapsed = shared_clock() - read(run / ('emitted-%d.json' % child))['firstAt']
            require(1 <= elapsed <= 2, 'power cut missed the 1 to 2 second window')
            write(run / 'crashed.json', dict(beforeHealth=True, elapsed=elapsed))
        os.killpg(pid, signal.SIGKILL)
    elif mode == 'ready':
        root, count = Path(args[0]), int(args[1])
        current = read(root / 'current.json')
        require(len(read(root / ('emitted-%d.json' % current['pid']))['lines']) >= count, 'app has not written the target')
        if len(args) > 2:
            require(current['pid'] != int(args[2]), 'app has not restarted')
    elif mode == 'register':
        register(Path(args[0]), Path(args[1]), args[2])
    elif mode == 'capture':
        expected_records(Path(args[0]))
    elif mode == 'evidence':
        evidence(Path(args[0]))
    elif mode == 'verify':
        verify(Path(args[0]), args[1] in ('exact', 'concurrent'), 3 if args[1] == 'concurrent' else 1,
               args[2] if len(args) > 2 else None)
    elif mode == 'webhook':
        webhook(int(args[0]), Path(args[1]))
    elif mode == 'verify-webhooks':
        verify_webhooks(Path(args[0]), 3 if args[1:] == ['concurrent'] else 1)
    elif mode == 'concurrent-notices':
        concurrent_notices(Path(args[0]))
    elif mode == 'several-senders':
        paths = list(Path(args[0]).glob('last-log-folder-*.json'))
        require(len(paths) == 1, 'expected one last log folder file')
        require(read(paths[0]) == dict(logs='several', records='several'), 'last log folder still names a start')
    elif mode == 'equal-line-lengths':
        equal_line_lengths(list(map(Path, args)))
    elif mode == 'verify-suffix':
        verify_suffix(Path(args[0]), args[1], int(args[2]), list(map(Path, args[3:])))
    elif mode == 'shared-folders':
        case, owner = Path(args[0]), args[1]
        wanted = {str(Path(p)): owner for p in args[2:]}
        require(len(wanted) == 2 and read(case / 'folders.json') == wanted,
                'two binaries must retain their own registered folders for one app id')
    elif mode == 'restarted-events':
        case, run = Path(args[0]), Path(args[1])
        pid = read(run / 'current.json')['pid']
        events = [r['data'] for r in expected_records(case).values() if r['kind'] == 'event']
        require(any(r['event'] == 'up' and 'pid %d,' % pid in r['text'] for r in events),
                'replacement up event not spooled')
        restarts = sum(len(list(p.glob('emitted-*.json'))) - 1 for p in (case / 'runs').iterdir())
        require(restarts > 0 and sum(r['event'] == 'restart' for r in events) == restarts,
                'restart events do not match child restarts')
    elif mode == 'heartbeat':
        case, owner, run = Path(args[0]), args[1], Path(args[2])
        pid = read(run / 'current.json')['pid']
        require(any(r.get('health', {}).get('app', {}).get('pid') == pid
                    for r in server_rows(case, owner)['records']), 'heartbeat not stored')
    elif mode in ('spooled-heartbeat', 'capture-heartbeat'):
        if mode == 'capture-heartbeat':
            expected_records(Path(args[0]))
            args = args[1:]
        folder, run = Path(args[0]), Path(args[1])
        pid = read(run / 'current.json')['pid']
        require(any(r['kind'] == 'heartbeat' and r['data'].get('app', {}).get('pid') == pid
                    for r in rows((folder / 'spool').glob('rec-*.jsonl'))), 'heartbeat not spooled')
    elif mode == 'restart-event':
        require(any(r.get('event') == 'restart' for r in server_rows(Path(args[0]), args[1])['records']), 'restart event missing')
    elif mode == 'folders':
        parent, wanted = Path(args[0]), args[1:]
        require(sorted(p.name for p in parent.iterdir() if p.name.startswith('logs')) == sorted(wanted), 'unexpected log folders')
    elif mode == 'locks':
        for folder in map(Path, args):
            with (folder / 'in-use.lock').open('r+') as f:
                try:
                    fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    continue
                raise AssertionError('log folder lock is not held')
    elif mode == 'fds':
        supervisor, child, folder = args
        lock = str(Path(folder) / 'in-use.lock')
        for pid, wanted in ((supervisor, True), (child, False)):
            directory = Path('/proc') / pid / 'fd'
            require(directory.is_dir(), 'process fd directory missing')
            targets = []
            for p in directory.iterdir():
                try:
                    targets.append(os.readlink(p))
                except FileNotFoundError:
                    pass
            require((lock in targets) == wanted, 'unexpected lock descriptor inheritance')
    elif mode == 'reset':
        cursor = read(Path(args[0]) / 'push-cursor.json')
        require(all(cursor[s].get('reset', False) == (args[1] == 'pending') for s in ('app', 'sup')), 'reset wish not persisted')
    elif mode == 'position':
        folder, data, owner, relation = args
        files = list(Path(folder).glob('app-*.log'))
        require(len(files) == 1, 'requires a single day file')
        pos = read(Path(data) / 'apps' / owner / 'logpos.json')['app']
        require(files[0].name == pos['file'], 'day changed during smoke')
        size = files[0].stat().st_size
        require(size < pos['end'] if relation == 'shorter' else size > pos['end'], 'file size did not cross server position')
    elif mode == 'seed':
        directory, app_path, url, token_file, owner = args
        directory = Path(directory)
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)
        write(directory / 'anchorbolt.token.json', dict(id=owner, path=app_path, server=url,
                                                       token=Path(token_file).read_text().strip()))
        (directory / 'anchorbolt.token.json').chmod(0o600)
    elif mode == 'absent':
        files = list(Path(args[0]).rglob('*.jsonl'))
        require(files, 'no server rows to inspect')
        require(not any(needle.encode() in p.read_bytes() for p in files for needle in args[1:]), 'foreign content found')
    elif mode == 'run-stored':
        case, owner, run = Path(args[0]), args[1], Path(args[2])
        manifests = [read(p) for p in run.glob('emitted-*.json')]
        wanted = collections.Counter(line for m in manifests for line in m['lines'])
        actual = collections.Counter(r['text'] for r in server_rows(case, owner)['log'] if r['src'] == 'app')
        require(wanted and all(actual[line] == count for line, count in wanted.items()), 'run not stored exactly once')
    elif mode == 'baseline':
        case = Path(args[0])
        write(case / 'baseline.json', {args[1]: server_rows(case, args[1])})
    elif mode == 'inventory':
        root, excluded, output = map(Path, args)
        write(output, inventory(root, excluded))
    elif mode == 'unchanged':
        root, excluded, before = map(Path, args)
        require(inventory(root, excluded) == read(before), 'legacy files changed')
    elif mode == 'legacy':
        root = Path(args[0])
        (root / 'spool').mkdir(parents=True)
        day = datetime.date.today().isoformat()
        for src in ('app', 'anchorbolt'):
            (root / (src + '-' + day + '.log')).write_text('OLD-UNSENT-' + src + '\n')
        write(root / 'push-cursor.json', {'app': {'file': 'app-' + day + '.log', 'offset': 0}})
        write(root / 'spool/spool.json', {'id': 'legacy', 'acked': 0, 'reserved': 2})
        (root / 'spool/rec-0000000000000001.jsonl').write_text(json.dumps(
            dict(seq=1, at=int(time.time() * 1000), kind='event', data=dict(event='note', text='OLD-UNSENT-event'))) + '\n')
    elif mode == 'no-legacy':
        root = Path(args[0]) / 'data/apps'
        files = list(root.rglob('*.jsonl'))
        require(files and not any(b'OLD-UNSENT' in p.read_bytes() for p in files), 'legacy content sent or no new data')
    elif mode == 'fallback':
        case, owner, console, folder, kind = Path(args[0]), args[1], Path(args[2]), args[3], args[4]
        text = console.read_text()
        phrase = 'Logs and records are kept ' + ('in memory for this run' if kind == 'memory' else 'in the state log folder for this run')
        # Console logging and [event] echoes must not duplicate the warning.
        require(text.count(phrase) == 1 and (kind == 'memory' or folder in text), 'fallback console notice missing/duplicated')
        notes = [r for r in server_rows(case, owner)['records'] if r.get('event') == 'note' and phrase in r.get('text', '')]
        require(len(notes) == 1, 'fallback note missing/duplicated')
        require(str(case) not in notes[0]['text'] and folder not in notes[0]['text'], 'path leaked into note')
    elif mode == 'modes':
        state, public = map(Path, args)
        for p in (state.parent.parent, state.parent, state):
            require(stat.S_IMODE(p.stat().st_mode) == 0o700, 'state folder mode: ' + str(p))
        for p in (public.parent.parent, public.parent, public):
            require(stat.S_IMODE(p.stat().st_mode) == 0o755, 'public folder mode: ' + str(p))
        for folder in (state, public):
            require(stat.S_IMODE((folder / 'spool').stat().st_mode) == 0o700, 'spool mode')
            for name in ('mark.json', 'push-cursor.json', 'in-use.lock'):
                require(stat.S_IMODE((folder / name).stat().st_mode) == 0o600, name + ' mode')
        files = list(public.glob('app-*.log'))
        require(files and all(stat.S_IMODE(p.stat().st_mode) == 0o644 for p in files), 'app day file umask')
    elif mode == 'marks':
        case, url = Path(args[0]), args[1]
        secrets = [p.read_bytes().strip() for p in case.rglob('*.token')] + [url.encode(), urllib.parse.urlsplit(url).netloc.encode()]
        marks = list(case.rglob('mark.json'))
        require(marks, 'no marks found')
        for p in marks:
            raw = p.read_bytes()
            require(not any(s and s in raw for s in secrets), 'token or URL in mark')
            value = json.loads(raw)
            if value.get('local'):
                require(value == {'local': True}, 'invalid local mark')
            else:
                require({'server', 'token'} <= set(value) <= {'server', 'token', 'id', 'joined'}, 'unexpected mark fields')
                require('joined' not in value or value['joined'] is True, 'invalid joined mark')
                require(all(re.fullmatch('[0-9a-f]{64}', value[k]) for k in ('server', 'token')), 'invalid hashes')
    elif mode == 'token-config':
        write(Path(args[0]), dict(tokenFile=str(Path(args[1]).resolve())) if len(args) > 1 else {})
    elif mode == 'cut-ready':
        run = Path(args[0])
        pid = read(run / 'current.json')['pid']
        elapsed = shared_clock() - read(run / ('emitted-%d.json' % pid))['firstAt']
        require(elapsed >= 1.2, 'waiting for power-cut window')
    elif mode == 'crashed':
        write(Path(args[0]) / 'crashed.json', dict(beforeHealth=False))
    elif mode == 'joined':
        folder = Path(args[0])
        require(read(folder / 'mark.json').get('joined') is True, 'older folder not joined')
        require(not list((folder / 'spool').glob('rec-*.jsonl')), 'older spool still has segments')
    elif mode == 'takeover':
        case, owner, old_run, new_run = Path(args[0]), args[1], Path(args[2]), Path(args[3])
        actual = [r['text'] for r in server_rows(case, owner)['log'] if r['src'] == 'app']
        emitted = lambda run: [line for p in run.glob('emitted-*.json') for line in read(p)['lines']]
        old, new = emitted(old_run), emitted(new_run)
        require(old and new and all(actual.count(line) == 1 for line in old + new), 'takeover app lines missing or repeated')
        require(max(actual.index(line) for line in old) < min(actual.index(line) for line in new), 'new app lines precede older ones')
        require(not any(b'takenFrom' in p.read_bytes() for p in (case / 'data').rglob('*') if p.is_file()),
                'takeover provenance below server data')
    elif mode == 'takeover-notices':
        case, folder = Path(args[0]), args[1]
        consoles = [(p, p.read_text()) for p in case.glob('runs/*/console.log')]
        require(sum(text.count('[records] took over ') for _, text in consoles) == 1, 'takeover notice missing or repeated')
        phrase = '[log] the older log lines in ' + folder + ' are sent'
        require(sum(text.count(phrase) for _, text in consoles) == 1, 'older logs sent notice missing or repeated')
    elif mode == 'isolation':
        case, owner, foreign = Path(args[0]), args[1], args[2]
        actual = server_rows(case, owner)
        expected = expected_records(case)
        aliases = read(case / 'record-aliases.json')
        key_of = resolved_records(actual['records'], expected, aliases, registered_spools(case), owner)
        keys = {key_of(r) for r in actual['records'] if 'sp' in r}
        require(not keys.intersection(k for k, v in expected.items() if v['owner'] == foreign), 'foreign record below app data')
        foreign_beats = {record_content({'health': v['data']}) for v in expected.values()
                         if v['owner'] == foreign and v['kind'] == 'heartbeat'}
        require(not any(record_content(r) in foreign_beats for r in actual['records'] if 'health' in r),
                'foreign heartbeat below app data')
        manifests = [read(p) for p in case.glob('runs/*/emitted-*.json') if read(p)['owner'] == foreign]
        require(manifests, 'no foreign fixture')
        content = b'\n'.join(p.read_bytes() for p in (case / 'data/apps' / owner).rglob('*') if p.is_file())
        require(all(line.encode() not in content for m in manifests for line in m['lines']), 'foreign app line below app data')
        for directory, app_id in read(case / 'folders.json').items():
            if app_id == foreign:
                require(not set(lines(Path(directory).glob('anchorbolt-*.log'))).intersection(r['text'] for r in actual['log']),
                        'foreign supervisor line below app data')
        for m in manifests:
            require(not any(r.get('health', {}).get('app', {}).get('pid') == m['pid'] for r in actual['records']),
                    'foreign heartbeat below app data')
    elif mode == 'stayed':
        console, folder, owner = Path(args[0]), Path(args[1]), args[2]
        phrase = ('for another app or server (' + owner + ') stay in ' if owner != 'unconfirmed' else
                  'for which the server never confirmed an app id, stay in ') + str(folder)
        require(console.read_text().count(phrase) == 1, 'stay notice missing or repeated')
        require(read(folder / 'mark.json').get('joined') is not True, 'rejected folder joined')
        if owner == 'unconfirmed':
            require('id' not in read(folder / 'mark.json'), 'refused token gained an app id')
    elif mode == 'where':
        output, folder, owner = Path(args[0]), args[1], args[2]
        require(sum(line.strip() == folder + ' (app id: ' + owner + ')' for line in output.read_text().splitlines()) == 1,
                'where does not list the folder with its app id once')
    else:
        raise ValueError('unknown mode')


if __name__ == '__main__':
    try:
        main(sys.argv[1:])
    except (AssertionError, OSError, ValueError, KeyError) as error:
        # Never dump parsed identities, request arguments or token files.
        print('log-folders: ' + str(error), file=sys.stderr)
        sys.exit(1)
