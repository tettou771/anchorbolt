#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd -- "$repo_root"
export LC_ALL=C

python3 - <<'PY'
import pathlib
import re
import sys

# Preserve offsets and line numbers while ignoring comments and string literals.
literals = re.compile(r'//[^\n]*|/\*.*?\*/|R"([^ ()\\\t\r\n]{0,16})\(.*?\)\1"|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.S)
parsers = re.compile(r'\b(?:Json|json)\s*::\s*parse\s*\(|\bsax_parse\s*\(')
count = 0
for root in ('common', 'server/src', 'venue/src'):
    for path in sorted(pathlib.Path(root).rglob('*')):
        if path.suffix not in ('.cpp', '.h') or path.name.endswith('Selftest.cpp') or str(path) == 'common/JsonSafe.h':
            continue
        text = path.read_text()
        code = literals.sub(lambda m: re.sub(r'[^\n]', ' ', m.group()), text)
        matches = list(parsers.finditer(code))
        names = set(re.findall(r'\b(?:Json|json)\s*[&*]?\s*([A-Za-z_]\w*)', code))
        names.update(re.findall(r'\bauto\s*[&*]?\s*(\w+)\s*=\s*(?:tc::|nlohmann::)?(?:Json|json)\b', code))
        for match in re.finditer(r'>>\s*(?:\(\s*)?(?:\*\s*)?(\w+)', code):
            if match[1] in names:
                matches.append(match)
        for line in sorted({code.count('\n', 0, m.start()) + 1 for m in matches}):
            print(f'{path}:{line}: {text.splitlines()[line - 1]}')
            count += 1
if count:
    print(f'JSON parse check: {count} disallowed use(s); parse JSON with common/JsonSafe.h')
    sys.exit(1)
print('JSON parse check: ok')
PY
