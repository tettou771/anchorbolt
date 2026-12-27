import contextlib
import io
import os
from pathlib import Path
import re
import stat
import sys
import tempfile

tokens = re.compile(rb'(?:(?<![A-Za-z0-9_-])|(?<=%[0-9a-fA-F]{2})|\x1b\[[0-?]*[ -/]*[@-~])(?P<token>(?P<kind>op|os|sh|tc|oa|or|ac)-[0-9a-fA-F]{12,}|eyJ[A-Za-z0-9_-]*\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]*)')
masked = rb'[A-Za-z_][A-Za-z0-9_-]*-<masked(?: [0-9]+ characters)?>'
value = (rb'"(?P<double>(?:\\[^\r\n]|[^"\\\r\n])*)"'
         rb"|'(?P<single>(?:\\[^\r\n]|[^'\\\r\n])*)'"
         rb'|(?P<bare>' + masked + rb'|[^\s\x22\x27&;,{}\[\]<>\\]+)')
fields = re.compile(
    rb'''(?<![\w-])(?P<quote>["']?)(?P<key>access_token|refresh_token|id_token|client_secret|code_verifier|mcp_token|code|(?:__Host-)?abtoken|(?:__Host-)?abshare)(?P=quote)[ \t]*(?P<sep>[:=])[ \t]*(?:'''
    + value + rb')')
bearer = re.compile(rb'''(?i:\bauthorization)["']?[ \t]*[:=][ \t]*["']?(?i:Bearer)[ \t]+(?:''' + value + rb')')


def replacement(kind, size):
    return kind + b'-<masked ' + str(size).encode() + b' characters>'


def mask_line(data):
    matches = []
    for pattern in (fields, bearer):
        for match in pattern.finditer(data):
            group = next(g for g in ('double', 'single', 'bare') if match[g] is not None)
            secret = match[group]
            if not secret or re.fullmatch(masked, secret):
                continue
            kind = match['key'] if pattern is fields else b'bearer'
            if kind == b'code':
                if group == 'bare' and match['sep'] != b'=':
                    continue
                if not re.fullmatch(rb'[0-9]{6}', secret) and (len(secret) < 20 or not re.search(rb'[0-9]', secret)):
                    continue
            elif not tokens.search(secret):
                if not re.fullmatch(rb'[A-Za-z0-9._~+/=-]{16,}', secret) or not re.search(rb'[0-9]', secret):
                    continue
            matches.append((*match.span(group), kind))
    for match in tokens.finditer(data):
        matches.append((*match.span('token'), match['kind'] or b'jwt'))
    parts, found, end = [], [], 0
    # Prefer a whole credential value to a token embedded in that value.
    for start, stop, kind in sorted(matches, key=lambda m: (m[0], -m[1])):
        if start < end:
            continue
        parts.extend((data[end:start], replacement(kind, stop - start)))
        found.append(kind)
        end = stop
    parts.append(data[end:])
    return b''.join(parts), found


class Reporter:
    def __init__(self):
        self.count = 0

    def report(self, name, line, kinds):
        for kind in kinds:
            if self.count < 20:
                print(f'{name}:{line}: {kind.decode("ascii")}', file=sys.stderr)
            self.count += 1


def filter_stream(source, target, reporter, name='stdin'):
    found = False
    for line, data in enumerate(source, 1):
        output, kinds = mask_line(data)
        target.write(output)
        target.flush()
        reporter.report(name, line, kinds)
        found = found or bool(kinds)
    return 3 if found else 0


def selected(path):
    return path.suffix in ('.log', '.out', '.err') or path.name == 'smoke-output.txt'


def replace_file(path, data, mode):
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, prefix='.' + path.name + '.', delete=False) as target:
            temporary = Path(target.name)
            target.write(data)
        os.chmod(temporary, stat.S_IMODE(mode))
        path.lstat()
        os.replace(temporary, path)
    finally:
        if temporary is not None and temporary.exists():
            temporary.unlink()


def scan(paths):
    status = 0
    seen = set()
    reporter = Reporter()

    def cannot_read(error):
        nonlocal status
        print('check-no-tokens: cannot read input', file=sys.stderr)
        status = 2

    def walk_error(error):
        if isinstance(error, FileNotFoundError) and error.filename is not None and not os.path.lexists(error.filename):
            return
        cannot_read(error)

    for argument in paths:
        root = Path(argument)
        try:
            mode = root.stat().st_mode
        except OSError:
            cannot_read(None)
            continue
        files = (Path(base) / name for base, _, names in os.walk(root, onerror=walk_error) for name in sorted(names)) if stat.S_ISDIR(mode) else [root]
        for path in files:
            if not selected(path) or path in seen:
                continue
            seen.add(path)
            try:
                mode = path.lstat().st_mode
                if stat.S_ISLNK(mode):
                    raise OSError('symlink')
                if not stat.S_ISREG(mode):
                    continue
                data = path.read_bytes()
                # A file name can itself contain a token.
                name = mask_line(os.fsencode(path))[0].decode('utf-8', 'backslashreplace')
                name = name.replace('\r', r'\r').replace('\n', r'\n')
                output = io.BytesIO()
                if filter_stream(io.BytesIO(data), output, reporter, name):
                    replace_file(path, output.getvalue(), mode)
                    if status == 0:
                        status = 3
            except OSError as error:
                if isinstance(error, FileNotFoundError) and not os.path.lexists(path):
                    continue
                print('check-no-tokens: a log file could not be masked', file=sys.stderr)
                status = 2
    return status


def selftest():
    cases = []

    def case(prefix, secret, suffix, kind):
        cases.append((prefix + secret + suffix,
                      prefix + replacement(kind, len(secret)) + suffix))

    for kind in (b'op', b'os', b'sh', b'tc', b'oa', b'or', b'ac'):
        case(b'', kind + b'-' + b'aB09' * 3, b'', kind)
    for secret in (b'eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiJ0ZXN0In0.c2lnbmF0dXJl',
                   b'eyJhbGciOiJub25lIn0.e30.'):
        case(b'', secret, b'', b'jwt')
    for source, expected in list(cases):
        for prefix in (b'a', b'Z', b'0', b'9', b'_', b'-'):
            assert mask_line(prefix + source) == (prefix + source, [])
        for prefix in (b' ', b'/', b'=', b'"', b'(', b'.', b'%3D', b'%20', b'x%ff',
                       b'\x1b[31m', b'x\x1b[2K', b'\x1b[?25l', b'\x1b[1 q'):
            cases.append((prefix + source, prefix + expected))
    for prefix in (b'%25' * 100000, b'\x1b[31m' * 100000):
        case(prefix, b'op-123456789abc', b'', b'op')
        case(prefix, b'eyJhbGci.e30.sig', b'', b'jwt')
        assert mask_line(prefix) == (prefix, [])
    long_word = (b'eyJ' * ((1024 * 1024 + 2) // 3))[:1024 * 1024]
    assert mask_line(long_word) == (long_word, [])
    for kind in (b'access_token', b'refresh_token', b'id_token', b'client_secret',
                 b'code_verifier', b'mcp_token'):
        case(b'{"' + kind + b'":"', b'op-' + b'a' * 12 + b'\\"with escape', b'"}', kind)
        case(b"{'" + kind + b"': '", b"op-" + b'a' * 12 + b"\\'with escape", b"'}", kind)
        case(b'?' + kind + b'=', b'opaque0123456789', b'&other=kept', kind)
        case(kind + b': ', b'opaque0123456789', b'\r\n', kind)
        case(b'{"' + kind + b'":"', b'op-' + b'a' * 20 + b' tail', b'"}', kind)
    for prefix, suffix in ((b'Authorization: Bearer ', b'\r\n'),
                           (b'{"Authorization": "Bearer ', b'"}'),
                           (b"{'authorization': 'bearer ", b"'}")):
        case(prefix, b'opaque0123456789', suffix, b'bearer')
    for kind in (b'abtoken', b'abshare', b'__Host-abtoken', b'__Host-abshare'):
        case(b'Set-Cookie: ' + kind + b'=', b'cookie0123456789', b'; Secure; Path=/', kind)
        case(b'Cookie: other=kept; ' + kind + b'="', b'cookie0123456789', b'"; next=kept', kind)
        case(b"{'Cookie': '" + kind + b'=', b'cookie0123456789', b"; other=kept'}", kind)
    for kind in (b'access_token', b'refresh_token', b'id_token', b'client_secret',
                 b'code_verifier', b'mcp_token', b'abtoken', b'abshare',
                 b'__Host-abtoken', b'__Host-abshare', b'bearer'):
        prefix = b'Authorization: Bearer ' if kind == b'bearer' else kind + b'='
        for quote in (b'', b'"', b"'"):
            case(prefix + quote, b'opaque0._~+/=-xy', quote, kind)
            case(prefix + quote, b'op-' + b'a' * 12, quote, kind)
            for secret in (b'garbage', b'...', b'opaque012345678', b'ordinary-long-word',
                           b'opaque%0123456789', b'opaque:0123456789'):
                source = prefix + quote + secret + quote
                assert mask_line(source) == (source, [])
    for secret in (b'123456', b'x' * 19 + b'1', b'1' + b'x' * 20):
        case(b'{"code":"', secret, b'"}', b'code')
        case(b"{'code': '", secret, b"'}", b'code')
        case(b'code=', secret, b'&state=kept', b'code')
    for secret in (b'x' * 20, b'x' * 21, b'unsupported_response_type'):
        for prefix, suffix in ((b'{"code":"', b'"}'), (b"{'code': '", b"'}"), (b'code=', b'&state=kept')):
            source = prefix + secret + suffix
            assert mask_line(source) == (source, [])
    clean = (b'{"code":7,"other_code":"123456","error":"unauthorized"}\r\n'
             b'{"code":123456,"code":"unauthorized","code":"12345","code":"1234567"}\n'
             b'{"code":"1234567890123456789"}\n'
             b'sha256: ' + b'0123456789abcdef' * 4 + b'\n'
             b'git: ' + b'0123456789abcdef' * 2 + b'01234567\n'
             b'uuid: 12345678-1234-5678-9012-123456789abc\n'
             b'/tmp/auth-test/server.log tc-123456789ab op-fixture\n'
             b'photoshop-123456789abc\n'
             b'100%op-tional\n'
             b'Traceback (most recent call last):\nValueError: unauthorized\n'
             b'i5 a bad request without a login is not sent to a website (abshare=nope)\n'
             b'abshare=... abtoken=garbage client_secret: missing Authorization: Bearer <token>\n'
             b'plain\r\n\xff\x00\xfe\n')
    assert mask_line(clean) == (clean, [])
    for source, expected in cases:
        assert mask_line(source)[0] == expected
        assert mask_line(expected) == (expected, [])
    # One long line, many finds on the same line, invalid UTF-8, and no final LF.
    data = clean + b'x' * 200000 + b'\xff ' + b' '.join(a for a, _ in cases) + b'\nlast '
    expected = clean + b'x' * 200000 + b'\xff ' + b' '.join(b for _, b in cases) + b'\nlast '

    class Flushed(io.BytesIO):
        def __init__(self):
            super().__init__()
            self.flushes = 0

        def flush(self):
            self.flushes += 1

    output, report = Flushed(), io.StringIO()
    with contextlib.redirect_stderr(report):
        reporter = Reporter()
        assert filter_stream(io.BytesIO(data), output, reporter) == 3
    assert output.getvalue() == expected
    assert output.flushes == data.count(b'\n') + 1
    assert reporter.count == len(cases)
    assert len(report.getvalue().splitlines()) == 20
    report = io.StringIO()
    with contextlib.redirect_stderr(report):
        assert filter_stream(io.BytesIO(b'clean\r\n\xff\naccess_token=opaque0123456789\nlast'),
                             io.BytesIO(), Reporter()) == 3
    assert report.getvalue() == 'stdin:3: access_token\n'
    with contextlib.redirect_stderr(io.StringIO()):
        assert filter_stream(io.BytesIO(expected), io.BytesIO(), Reporter()) == 0

    with tempfile.TemporaryDirectory(prefix='check-no-tokens-') as directory:
        root = Path(directory)
        nested = root / 'nested space'
        nested.mkdir()
        paths = [nested / ('test' + suffix) for suffix in ('.log', '.out', '.err')]
        paths.append(root / 'smoke-output.txt')
        for path in paths:
            path.write_bytes(data)
            path.chmod(0o640)
        paths[0].chmod(0o440)
        original = paths[0].open('rb')
        private = root / 'kept.token'
        private.write_bytes(data)
        ignored = root / 'kept.secret'
        ignored.write_bytes(data)
        clean_path = root / 'clean.log'
        clean_path.write_bytes(clean)
        if hasattr(os, 'mkfifo'):
            fifo = root / 'pipe.log'
            os.mkfifo(fifo)
        report = io.StringIO()
        with contextlib.redirect_stderr(report):
            assert scan([paths[0], root]) == 3
            assert scan([root, private]) == 0
            if hasattr(os, 'mkfifo'):
                assert scan([fifo]) == 0
        assert len(report.getvalue().splitlines()) == 20
        assert all(path.read_bytes() == output.getvalue() for path in paths)
        assert private.read_bytes() == ignored.read_bytes() == data
        assert clean_path.read_bytes() == clean
        with original:
            assert original.read() == data
        assert stat.S_IMODE(paths[0].stat().st_mode) == 0o440
        assert all(stat.S_IMODE(path.stat().st_mode) == 0o640 for path in paths[1:])

        from unittest.mock import patch

        broken = root / 'broken.log'
        broken.write_bytes(data)
        before = set(root.iterdir())
        report = io.StringIO()
        with patch('os.replace', side_effect=OSError('rename failed')), contextlib.redirect_stderr(report):
            assert scan([broken, clean_path]) == 2
        assert 'could not be masked' in report.getvalue()
        assert broken.read_bytes() == data
        assert set(root.iterdir()) == before
        replace = os.replace

        def disappearing_temporary(source, target):
            Path(source).unlink()
            return replace(source, target)

        report = io.StringIO()
        with patch('os.replace', disappearing_temporary), contextlib.redirect_stderr(report):
            assert scan([broken, clean_path]) == 2
        assert 'could not be masked' in report.getvalue()
        assert broken.read_bytes() == data
        assert set(root.iterdir()) == before
        report = io.StringIO()
        with patch('os.scandir', side_effect=FileNotFoundError(2, 'directory unavailable', str(nested))), contextlib.redirect_stderr(report):
            assert scan([nested]) == 2
        assert 'cannot read input' in report.getvalue()
        assert nested.is_dir()
        report = io.StringIO()
        with contextlib.redirect_stderr(report):
            assert scan([root / 'missing', broken]) == 2
        assert broken.read_bytes() == expected
        for stage in ('stat', 'open', 'replace', 'directory'):
            for other_files in (False, True):
                tree = root / ('race-' + stage + str(other_files))
                tree.mkdir()
                gone_dir = tree / 'gone'
                gone_dir.mkdir()
                gone = gone_dir / 'gone.log'
                gone.write_bytes(b'op-123456789abc')
                kept = tree / 'kept.log'
                if other_files:
                    kept.write_bytes(b'op-123456789abc')
                lstat, read, walk = Path.lstat, Path.read_bytes, os.walk
                stats = 0

                def disappearing_stat(path, *args, **kwargs):
                    nonlocal stats
                    if path == gone:
                        stats += 1
                        if stage == 'stat' or stats == 2:
                            path.unlink()
                    return lstat(path, *args, **kwargs)

                def disappearing_open(path):
                    if path == gone:
                        path.unlink()
                    return read(path)

                def disappearing_directory(*args, **kwargs):
                    for item in walk(*args, **kwargs):
                        if Path(item[0]) == tree:
                            gone.unlink()
                            gone_dir.rmdir()
                        yield item

                hook, function = {'stat': ('pathlib.Path.lstat', disappearing_stat),
                                  'open': ('pathlib.Path.read_bytes', disappearing_open),
                                  'replace': ('pathlib.Path.lstat', disappearing_stat),
                                  'directory': ('os.walk', disappearing_directory)}[stage]
                with patch(hook, function), contextlib.redirect_stderr(io.StringIO()):
                    assert scan([tree]) == (3 if other_files else 0)
                assert not gone.exists()
                if stage == 'directory':
                    assert not gone_dir.exists()
                else:
                    assert list(gone_dir.iterdir()) == []
                if other_files:
                    assert kept.read_bytes() == replacement(b'op', 15)
        broken.write_bytes(data)
        with contextlib.redirect_stderr(report):
            assert scan([broken, root / 'missing']) == 2
        assert broken.read_bytes() == expected
        if hasattr(os, 'geteuid') and os.geteuid() != 0:
            locked = root / 'locked'
            locked.mkdir()
            path = locked / 'test.log'
            path.write_bytes(data)
            locked.chmod(0o500)
            report = io.StringIO()
            try:
                with contextlib.redirect_stderr(report):
                    assert scan([locked]) == 2
                assert 'could not be masked' in report.getvalue()
                assert path.read_bytes() == data
                assert list(locked.iterdir()) == [path]
            finally:
                locked.chmod(0o700)
        else:
            print('check-no-tokens: skipping unwritable directory test (requires non-root POSIX user)')
    print('check-no-tokens: selftest passed')


if sys.argv[1:] == ['--selftest']:
    selftest()
elif sys.argv[1:] == ['--filter']:
    try:
        sys.exit(filter_stream(sys.stdin.buffer, sys.stdout.buffer, Reporter()))
    except BrokenPipeError:
        # Avoid another flush error during interpreter shutdown.
        with open(os.devnull, 'wb') as sink:
            os.dup2(sink.fileno(), sys.stdout.fileno())
        sys.exit(1)
elif not sys.argv[1:] or any(a.startswith('--') for a in sys.argv[1:]):
    sys.exit('usage: check-no-tokens.sh <directory or file>... | --filter | --selftest\n'
             'exit: 0 = clean, 3 = found and masked, all other codes = incomplete')
else:
    sys.exit(scan(sys.argv[1:]))
