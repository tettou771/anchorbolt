"""Log folder fixtures; run with python3 -I (also used by the Windows smoke)."""
import hashlib
import json
import os
from pathlib import Path
import sys


def folder(base, app, number="1"):
    # resolveApp makes a file path absolute, without resolving symlinks.
    app = os.fspath(app)
    if not os.path.isabs(app):
        app = os.path.join(os.getcwd(), app)
    name = Path(app).stem
    key = "".join(chr(c) if c in b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_."
                  else "-" for c in os.fsencode(name))
    h = 1469598103934665603
    for c in os.fsencode(app):
        h = ((h ^ c) * 1099511628211) & ((1 << 64) - 1)
    if number == "local":
        leaf = "logs-local"
    elif number.isdecimal() and 1 <= int(number) <= 999999999:
        leaf = "logs" if int(number) == 1 else "logs-" + str(int(number))
    else:
        raise ValueError("expected local or a positive folder number")
    return Path(base) / (key + "-%016x" % h) / leaf


def display_url(url):
    # Match StartUtil.cpp, including userinfo and query/fragment redaction.
    prefix = url[:8].lower()
    authority = 2 if url.startswith("//") else 8 if prefix.startswith("https://") else 7 if prefix.startswith("http://") else 0
    end = min((i for i in range(authority, len(url)) if url[i] in "/?#"), default=len(url))
    at = url.rfind("@")
    if at > end:
        return url[:authority] + "..."
    shown = url[:min((i for i, c in enumerate(url) if c in "?#"), default=len(url))]
    return shown[:authority] + shown[at + 1:] if at >= authority else shown


def mark(directory, url, token):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    for made in (directory.parent, directory):   # start uses only folders others cannot write
        made.chmod(0o700)
    digest = lambda s: hashlib.sha256(s.encode()).hexdigest()
    value = {"server": digest(display_url(url)), "token": digest(token)} if url else {"local": True}
    fd = os.open(directory / "mark.json", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        os.fchmod(f.fileno(), 0o600)
        json.dump(value, f)
        f.write("\n")


if __name__ == "__main__":
    if sys.argv[1] == "folder":
        print(folder(*sys.argv[2:]))
    elif sys.argv[1] == "mark":
        mark(*sys.argv[2:])
    else:
        sys.exit("expected folder or mark")
