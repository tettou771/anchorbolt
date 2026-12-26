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
literals = re.compile(r'//[^\n]*|/\*.*?\*/|R"([^ ()\\\t\r\n]{0,16})\(.*?\)\1"|"(?:\\.|[^"\\])*"|(?<![\w\'])(?:u8|[uUL])?\'(?:\\.|[^\'\\\n])*\'', re.S)
parsers = re.compile(r'\b(?:Json|json)\s*::\s*parse\s*\(|\b(?:sax_parse|loadJson|parseJson|from_cbor|from_msgpack|from_bson|from_ubjson|from_bjdata)\s*\(|(?:\.|->)\s*json\s*\(')


def reported_lines(text):
    code = literals.sub(lambda m: re.sub(r'[^\n]', ' ', m.group()), text)
    matches = list(parsers.finditer(code))
    names = set(re.findall(r'\b(?:Json|json)\s*[&*]?\s*([A-Za-z_]\w*)', code))
    names.update(re.findall(r'\bauto\s*[&*]?\s*(\w+)\s*=\s*(?:tc::|nlohmann::)?(?:Json|json)\b', code))
    for match in re.finditer(r'>>\s*(?:\(\s*)?(?:\*\s*)?(\w+)((?:\s*(?:\.|->)\s*\w+)*)', code):
        name = re.findall(r'\w+', match[2])[-1] if match[2] else match[1]
        if name in names:
            matches.append(match)
    return sorted({code.count('\n', 0, m.start()) + 1 for m in matches})


for sample in (
    "auto n = 1'024; auto j = Json::parse(body); char c = '\\n';",
    "auto n = 0x1'abc; auto j = json::parse(body); char c = 'x';",
    'tc::loadJson(path);', 'auto j = response.json();', 'auto j = response->json();',
    'json::sax_parse(body, handler);', 'Json j; input >> j;',
    'auto j = tc::Json(); input >> j;',
    'auto j = tc::parseJson(body);',
    'Json::from_cbor(body);', 'tc::Json::from_msgpack (body);',
    'nlohmann::json::from_bson(body);', 'json::from_ubjson(body);', 'Json::from_bjdata(body);',
    'struct State { Json member; }; input >> object.member;',
    'struct State { Json member; }; input >> object->member;',
):
    assert reported_lines(sample) == [1], f'JSON parse self-check missed: {sample}'
for sample in (
    "auto n = 1'024; char c = '\\n';", "char c = '\\''; char d = L'x';",
    '// Json::parse(body);', '/* loadJson(path); */',
    'auto s = "response.json()";', 'auto s = R"tag(Json::parse(body))tag";',
    '// Json::from_cbor(body);', '/* tc::Json::from_msgpack(body); */',
    'auto s = "nlohmann::json::from_bson(body)";', 'auto s = R"tag(Json::from_ubjson(body))tag";',
    'my_from_cbor(body);', 'from_cbor_size(body);',
    'auto j = jsafe::parse(body);', 'int n; input >> n;',
    'struct State { int member; }; input >> object.member;',
    'struct State { int member; }; input >> object->member;',
):
    assert reported_lines(sample) == [], f'JSON parse self-check reported: {sample}'
assert reported_lines("auto n = 1'024;\nJson::parse(body);\nchar c = '\\n';") == [2]

count = 0
for root in ('common', 'server/src', 'venue/src'):
    for path in sorted(pathlib.Path(root).rglob('*')):
        if path.suffix not in ('.cpp', '.h') or path.name.endswith('Selftest.cpp') or str(path) == 'common/JsonSafe.h':
            continue
        text = path.read_text()
        for line in reported_lines(text):
            print(f'{path}:{line}: {text.splitlines()[line - 1]}')
            count += 1
if count:
    print(f'JSON parse check: {count} disallowed use(s); parse JSON with common/JsonSafe.h')
    sys.exit(1)
print('JSON parse check: ok')
PY
