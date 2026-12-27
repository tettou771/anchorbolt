#!/usr/bin/env bash
set -euo pipefail

# Check two bash 3.2 hazards: brace expansion in nested double quotes, and
# here-documents in command substitutions. Put brace text in a variable;
# move unsafe here-documents to their own file or use read/a temporary file.
# The brace check skips strings spanning lines without a trailing backslash.
# This is no parser: the macOS job parses all scripts with the real /bin/bash.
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


def balanced(body):
    # Replay the body without here-document or comment recognition.
    i, quote, depth = 0, None, 0
    while i < len(body):
        c = body[i]
        if quote == "'":
            if c == quote:
                quote = None
        elif c == "\\":
            i += 2
            continue
        elif quote:
            if c == quote:
                quote = None
        elif c in "'\"":
            quote = c
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth < 0:
                return False
        i += 1
    return quote is None and depth == 0


def unsafe_heredocs(text):
    pending, found = [], []

    def delimiter(i):
        while i < len(text):
            if text[i] in " \t":
                i += 1
            elif text.startswith("\\\n", i):
                i += 2
            else:
                break
        start, word, quote = i, "", None
        while i < len(text):
            c = text[i]
            if quote == "'":
                if c == quote:
                    quote = None
                else:
                    word += c
            elif c == "\\" and i + 1 < len(text):
                following = text[i + 1]
                if not quote or following in '$`"\\\n':
                    if following != "\n":
                        word += following
                    i += 2
                    continue
                word += c
            elif quote:
                if c == quote:
                    quote = None
                else:
                    word += c
            elif c in "'\"":
                quote = c
            elif c in " \t\n;&|()<>":
                break
            else:
                word += c
            i += 1
        return i, word if i > start else None

    def bodies(i):
        # Redirections on one command line consume bodies in source order.
        for marker, tabs, number, substitution, double in pending:
            body = []
            while i < len(text):
                end = text.find("\n", i)
                end = len(text) if end < 0 else end + 1
                line = text[i:end]
                i = end
                if (line.lstrip("\t") if tabs else line).rstrip("\n") == marker:
                    break
                body.append(line)
            if substitution and (double or not balanced("".join(body))):
                found.append(number)
        pending.clear()
        return i

    def scan(i, stop=None, substitution=False, double=False, arithmetic=False):
        quote = None
        while i < len(text):
            c = text[i]
            if quote == "'":
                if c == quote:
                    quote = None
            elif c == "\\":
                i += 2
                continue
            elif c == "\n" and not quote:
                i = bodies(i + 1)
                continue
            elif c == "`":
                if stop == "`":
                    return i + 1
                i = scan(i + 1, "`", True, double or quote == '"')
                continue
            elif text.startswith("$((", i):
                i = scan(i + 2, ")", substitution, double, True)
                continue
            elif text.startswith("$(", i):
                i = scan(i + 2, ")", True, double or quote == '"')
                continue
            elif quote:
                if c == quote:
                    quote = None
            elif c in "'\"":
                quote = c
            elif c == "#" and (i == 0 or text[i - 1] in " \t\n;&|()"):
                end = text.find("\n", i)
                i = len(text) if end < 0 else end
                continue
            elif text.startswith("<<<", i):
                i += 3
                continue
            elif text.startswith("<<", i) and not arithmetic:
                number = text.count("\n", 0, i) + 1
                tabs = text.startswith("<<-", i)
                i, marker = delimiter(i + (3 if tabs else 2))
                if marker is not None:
                    pending.append((marker, tabs, number, substitution, double))
                continue
            elif c == stop:
                return i + 1
            elif c == "(":
                i = scan(i + 1, ")", substitution, double, arithmetic or text.startswith("((", i))
                continue
            i += 1
        return i

    scan(0)
    return found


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


def heredoc(body, double=False, marker="'PY'", closing="PY", operator="<<", backquote=False):
    start, end = ("`", "`") if backquote else ("$(", ")")
    value = start + "cat " + operator + marker + "\n" + body + "\n" + closing + "\n" + end
    return "value=" + (dq + value + dq if double else value) + "\n"


old_body = "fields = re.compile(rb'''(?P<quote>[\"']?)''')"
heredoc_samples = [
    ("lucky bytes literal", heredoc("a = (b'(', 1)"), []),
    ("quoted bytes literal", heredoc("a = (b'(', 1)", double=True), [1]),
    ("quoted silent corruption", heredoc('say "it\'s" )', double=True), [1]),
    ("old token guard body", heredoc(old_body), [1]),
    ("old token guard form", "exec python3 -I -c " + heredoc(old_body, double=True)[6:], [1]),
    ("balanced body", heredoc('print("ok", (1 + 2))'), []),
    ("quoted balanced body", heredoc('print("ok")', double=True), [1]),
    ("unquoted delimiter", heredoc("(", marker="PY"), [1]),
    ("double-quoted delimiter", heredoc("'", marker='"PY"'), [1]),
    ("escaped delimiter", heredoc('"', marker=r"\PY"), [1]),
    ("mixed delimiter", heredoc(")", marker="P'Y'"), [1]),
    ("here-string", 'value="$(cat <<< "text")"\n', []),
    ("arithmetic shift", 'value="$(echo $((1 << 2)))"\n' + heredoc("("), [2]),
    ("arithmetic command", 'value="$( ((n = 1 << 2)); echo "$n")"\n' + heredoc("("), [2]),
    ("comment", "# " + heredoc("(", double=True), []),
    ("inline comment", "echo ok # " + heredoc("(", double=True), []),
    ("after comment", "# ignored\n" + heredoc("("), [2]),
    ("single-quoted text", "echo '" + heredoc("(", marker="PY", double=True) + "'\n", []),
    ("tab-stripped", heredoc("\t(", operator="<<-", closing="\tPY"), [1]),
    ("balanced tab-stripped", heredoc("\t()", operator="<<-", closing="\tPY"), []),
    ("two redirections", "value=$(cat <<A <<'B'\n()\nA\n(\nB\n)\n", [1]),
    ("two commands", "value=$(cat <<A\n()\nA\ncat <<B\n'\nB\n)\n", [4]),
    ("two unsafe bodies", "value=$(cat <<A <<B\n(\nA\n)\nB\n)\n", [1, 1]),
    ("early close", heredoc(")("), [1]),
    ("body hash is literal", heredoc("# '"), [1]),
    ("escaped quotes and parens", heredoc(r'''\' \" \( \)'''), []),
    ("single quote keeps backslash", heredoc("'\\'()"), []),
    ("backquotes", heredoc("(", backquote=True), [1]),
    ("balanced backquotes", heredoc("()", backquote=True), []),
    ("quoted backquotes", heredoc("()", backquote=True, double=True), [1]),
    ("multiline substitution", "value=$(\ncat <<PY\n(\nPY\n)\n", [2]),
    ("continued delimiter", "value=$(cat <<\\\n  'PY'\n(\nPY\n)\n", [1]),
    ("nested substitution", 'value="$(echo ' + heredoc("()")[6:].rstrip() + ')"\n', [1]),
    ("plain here-document", "cat <<PY\n" + heredoc("(", double=True) + "PY\n", []),
]
for name, sample, expected in heredoc_samples:
    if unsafe_heredocs(sample) != expected:
        sys.exit("bash 3.2 check: self-test failed: " + name)

count = 0
paths = []
for root, dirs, files in os.walk("scripts/dev", followlinks=False):
    dirs[:] = sorted(d for d in dirs if not d.startswith("build") and d != "bin")
    paths.extend(Path(root) / f for f in files if f.endswith(".sh"))
for path in sorted(paths):
    if path.is_symlink():
        continue
    text = path.read_text(encoding="utf-8")
    for number, line in logical_lines(text):
        if unsafe(line):
            print(f"{path}:{number}: {line}")
            count += 1
    for number in unsafe_heredocs(text):
        print(f"{path}:{number}: bash 3.2 unsafe here-document in command substitution; "
              "move it to its own file, or use read/a temporary file")
        count += 1
if count:
    sys.exit(1)
print("bash 3.2 check: ok")
PY
