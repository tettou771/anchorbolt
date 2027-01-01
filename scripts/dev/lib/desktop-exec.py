"""Run a Desktop Entry Exec value without adding a shell.

Decode the string before splitting arguments; single quotes are not quotes in
this format. Only the literal-percent field code is needed by these entries.
"""
import os
import sys


def arguments(value):
    escapes = {'s': ' ', 'n': '\n', 't': '\t', 'r': '\r', '\\': '\\'}
    decoded = ''
    i = 0
    while i < len(value):
        c = value[i]
        if c == '\\':
            i += 1
            if i == len(value) or value[i] not in escapes:
                raise ValueError('bad string escape')
            c = escapes[value[i]]
        decoded += c
        i += 1
    words, word = [], ''
    quoted = started = False
    i = 0
    while i < len(decoded):
        c = decoded[i]
        if c == '"':
            quoted = not quoted
            started = True
        elif c == '\\':
            i += 1
            if not quoted or i == len(decoded) or decoded[i] not in '"`$\\':
                raise ValueError('bad argument escape')
            word += decoded[i]
            started = True
        elif c == '%':
            i += 1
            if i == len(decoded) or decoded[i] != '%':
                raise ValueError('unexpected field code')
            word += '%'
            started = True
        elif not quoted and c in ' \t\n\r':
            if started:
                words.append(word)
                word, started = '', False
        else:
            if (not quoted and c in "'`><~|&;$*?#()") or (quoted and c in '`$'):
                raise ValueError('unescaped reserved character')
            word += c
            started = True
        i += 1
    if quoted:
        raise ValueError('unclosed quote')
    if started:
        words.append(word)
    if not words or not words[0]:
        raise ValueError('empty command')
    return words


if __name__ == '__main__':
    with open(sys.argv[1], encoding='utf-8') as entry:
        lines = [line.rstrip('\n')[5:] for line in entry if line.startswith('Exec=')]
    if len(lines) != 1:
        raise ValueError('expected one Exec line')
    words = arguments(lines[0])
    os.execvp(words[0], words)
