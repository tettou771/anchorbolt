#!/usr/bin/env python3
"""Snapshot refused heartbeats/log lines and verify their eventual delivery.

snapshot VLOG OUT [BASELINE] captures complete rows only (writers stay live).
verify APPDIR SNAPSHOT requires every captured (spool, seq)/line exactly once.
absent APPDIR SNAPSHOT requires that no captured record/line was delivered.
The optional baseline excludes records made before a legacy venue was refused.
"""
import collections
import json
import pathlib
import sys


def rows(paths):
    for path in paths:
        for line in path.read_bytes().splitlines(keepends=True):
            if line.endswith(b'\n'):
                yield json.loads(line)


def main():
    mode, directory, filename = sys.argv[1:4]
    root, target = pathlib.Path(directory), pathlib.Path(filename)
    if mode == 'snapshot':
        before = json.loads(pathlib.Path(sys.argv[4]).read_text()) if len(sys.argv) > 4 else {'seqs': [], 'lines': []}
        seqs = [r['seq'] for r in rows(sorted((root / 'spool').glob('rec-*.jsonl')))
                if r.get('kind') == 'heartbeat' and r['seq'] not in before['seqs']]
        lines = []
        for path in sorted(root.glob('app-*.log')):
            for raw in path.read_text().splitlines(keepends=True):
                if not raw.endswith('\n'):
                    continue
                line = raw.rstrip('\r\n')
                if line.startswith('proto-line ') and line not in before['lines']:
                    lines.append(line)
        spool = json.loads((root / 'spool/spool.json').read_text())['id']
        h = 2166136261
        for byte in spool.encode():
            h = ((h ^ byte) * 16777619) & 0xffffffff
        target.write_text(json.dumps({'seqs': seqs, 'lines': lines, 'sp': '%08x' % h}))
        print('%d spooled heartbeat seqs, %d app log lines' % (len(seqs), len(lines)))
        return not (seqs and lines and len(set(seqs)) == len(seqs))
    if mode in ('verify', 'absent'):
        wanted = json.loads(target.read_text())
        seqs = collections.Counter(r['seq'] for r in rows(sorted(root.glob('heartbeat-*.jsonl'))) if 'seq' in r and r.get('sp') == wanted['sp'])
        lines = collections.Counter(r.get('text') for r in rows(sorted(root.glob('log-*.jsonl'))) if r.get('src') == 'app')
        if mode == 'absent':
            assert list(root.glob('log-*.jsonl')) and list(root.glob('heartbeat-*.jsonl')), 'no new stored content'
            return bool(not wanted['seqs'] or not wanted['lines'] or
                        any(seqs[s] for s in wanted['seqs']) or any(lines[s] for s in wanted['lines']))
        missing = [s for s in wanted['seqs'] if seqs[s] != 1]
        bad_lines = [s for s in wanted['lines'] if lines[s] != 1]
        duplicates = [s for s, n in seqs.items() if n != 1]
        print('heartbeat seqs missing/duplicated: %s; duplicate stored seqs: %s; log lines missing/duplicated: %d' %
              (missing[:10], duplicates[:10], len(bad_lines)))
        return bool(missing or duplicates or bad_lines or not wanted['seqs'] or not wanted['lines'])
    raise ValueError('unknown mode: ' + mode)


if __name__ == '__main__':
    sys.exit(main())
