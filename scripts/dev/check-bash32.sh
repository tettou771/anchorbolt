#!/usr/bin/env bash
set -euo pipefail

# The smokes also run on macOS, whose /bin/bash is 3.2. That version
# brace-expands {a,b} in a double-quoted argument of a command substitution
# that is itself in double quotes, so the command gets a broken argument
# (JSON, mostly). Put such text in a variable first. Strings that span
# lines (without a trailing backslash) are not checked.
repo_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd -- "$repo_root"
export LC_ALL=C

python3 -I - <<'PY'
import functools
import os
from pathlib import Path
import sys


def unsafe(line):
    commands = {}  # opening quote -> spans of the $(...) in its string
    # Parse real quoting first, including fresh quoting inside $(...).
    @functools.lru_cache(None)
    def quoted(start):
        i, sub = start + 1, []
        while i < len(line):
            if line[i] == "\\":
                i += 2
            elif line.startswith("$(", i):
                first = i + 2
                i = command(first)
                if i is None:
                    return None
                sub.append((first, i - 1))
            elif line[i] == '"':
                commands[start] = sub
                return i
            else:
                i += 1
        return None

    @functools.lru_cache(None)
    def command(i):
        while i < len(line):
            c = line[i]
            if c == "\\":
                i += 2
            elif c == "'":
                end = line.find("'", i + 1)
                if end < 0:
                    return None
                i = end + 1
            elif c == '"':
                end = quoted(i)
                if end is None:
                    return None
                i = end + 1
            elif line.startswith("$(", i) or c == "(":
                i = command(i + (2 if c == "$" else 1))
                if i is None:
                    return None
            elif c == ")":
                return i + 1
            else:
                i += 1
        return None

    def replay(start, end):
        # Bash 3.2 toggles at nested double quotes without tracking commands.
        i, quoted_state, braces = start + 1, True, []
        while i < end:
            c = line[i]
            if c == "\\":
                i += 2
                continue
            if c == '"':
                quoted_state = not quoted_state
            elif not quoted_state:
                if c == "'":
                    stop = line.find("'", i + 1, end)
                    if stop < 0:
                        return False
                    i = stop + 1
                    continue
                if c == "{":
                    braces.append([line[i - 1] != "$", False])
                elif c == "}" and braces:
                    eligible, separator = braces.pop()
                    if eligible and separator:
                        return True
                elif braces and (c == "," or line.startswith("..", i)):
                    braces[-1][1] = True
            i += 1
        return False

    i = 0
    while i < len(line):
        if line[i] == "\\":
            i += 2
            continue
        end = None
        if line[i] == "'":
            # The text may be a command for eval.
            end = line.find("'", i + 1)
            if end > i and unsafe(line[i + 1:end]):
                return True
        elif line[i] == '"':
            end = quoted(i)
            if end is not None and commands[i]:
                # The shell reads each nested command again when it runs it.
                if replay(i, end) or any(unsafe(line[a:b]) for a, b in commands[i]):
                    return True
        i = end + 1 if end is not None and end > i else i + 1
    return False


def logical_lines(text):
    pending, first = "", None
    for number, line in enumerate(text.splitlines(), 1):
        if first is None:
            first = number
        slashes = len(line) - len(line.rstrip("\\"))
        pending += line[:-1] if slashes % 2 else line
        if slashes % 2:
            continue
        if not pending.lstrip().startswith("#"):
            yield first, pending
        pending, first = "", None
    if pending and not pending.lstrip().startswith("#"):
        yield first, pending


# Assemble the unsafe samples so the check does not flag its own fixtures.
dq = chr(34)
click = r'{\"tool\":\"tc_mouse_click\",\"args\":{\"x\":$i,\"y\":20,\"button\":0}}'
focus = r'{\"v\":\"s2\",\"w\":1920}'
bad_click = dq + '$i $(input ' + dq + click + dq + ')' + dq
bad_focus = "eval '[ " + dq + '$(view ' + dq + focus + dq + ')' + dq + " = 200 ]'"
samples = [
    ("click JSON", bad_click, True),
    ("eval JSON", bad_focus, True),
    ("single-quoted JSON", '''"$(f '{"a":1,"b":2}')"''', False),
    ("unquoted assignment", 'X=$(f ' + dq + focus + dq + ')', False),
    ("jq object", '''"$(jq -n --arg r "$X" '{a:$r, b:[1]}')"''', False),
    ("braces outside the string", '''"$(cat "$T/x")" {a,b}''', False),
    ("parameter default", '''"${X:-{a,b}}"''', False),
    ("unquoted command after JSON", "for b in '{\"tool\":\"press\"}' $(echo " + dq + click + dq + "); do", False),
    ("nested command", dq + '$(f $(g ' + dq + focus + dq + '))' + dq, True),
    ("nested strings", dq + '$(f ' + dq + '$(g ' + dq + focus + dq + ')' + dq + ')' + dq, True),
    ("after a quoted quote", "printf '" + dq + "'; echo " + bad_click, True),
    ("range", dq + '$(f ' + dq + '{1..3}' + dq + ')' + dq, True),
    ("incomplete string", bad_click[:-1], False),
]
for name, sample, expected in samples:
    if unsafe(sample) != expected:
        sys.exit("bash 3.2 check: self-test failed: " + name)

count = 0
paths = []
for root, dirs, files in os.walk("scripts/dev", followlinks=False):
    dirs[:] = sorted(d for d in dirs if not d.startswith("build") and d != "bin")
    paths.extend(Path(root) / f for f in files if f.endswith(".sh"))
for path in sorted(paths):
    if path.is_symlink():
        continue
    for number, line in logical_lines(path.read_text(encoding="utf-8")):
        if unsafe(line):
            print(f"{path}:{number}: {line}")
            count += 1
if count:
    sys.exit(1)
print("bash 3.2 check: ok")
PY
