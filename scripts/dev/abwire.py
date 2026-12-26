#!/usr/bin/env python3
# Hand-made venue requests for the smoke tests (docs/PROTOCOL.md).
#
#   abwire.py frames OUT HEADER [HEADER BODY]...
#       Write a framed body (records, live) to OUT: HEADER is the first
#       item's JSON (no body), then pairs of an item's header JSON and its
#       body. BODY is "-" (empty), "@path" (a file's bytes), "json:<text>"
#       or "text:<text>" (UTF-8 bytes).
#   abwire.py raw OUT PIECE...
#       Write a body of raw pieces, for malformed frames: each piece is
#       "u32:<n>" (a big-endian length), "text:<text>" or "hex:<bytes>".
#
# Post OUT with curl --data-binary @OUT -H 'Content-Type: application/vnd.anchorbolt.frames'.
# Python callers can import frame() instead.
import json
import os
import pathlib
import subprocess
import struct
import sys


def proto_fields():
    """Use proto.sh's exported request fields (also works as a standalone helper)."""
    value = os.environ.get("AB_PROTO_JSON")
    if value is None:
        helper = pathlib.Path(__file__).resolve().parent / "lib/proto.sh"
        value = subprocess.check_output(
            ["bash", "-c", 'source "$1"; printf "%s" "$AB_PROTO_JSON"', "proto", str(helper)],
            universal_newlines=True)
    return json.loads("{" + value + "}")


def frame(items):
    """items: [(header_dict_or_str, body_bytes)] -> the framed body."""
    import json
    out = b""
    for h, b in items:
        hb = (h if isinstance(h, str) else json.dumps(h, separators=(",", ":"))).encode()
        out += struct.pack(">I", len(hb)) + hb + struct.pack(">I", len(b)) + b
    return out


def body_of(spec):
    if spec == "-":
        return b""
    if spec.startswith("@"):
        return open(spec[1:], "rb").read()
    if spec.startswith("json:"):
        return spec[5:].encode()
    if spec.startswith("text:"):
        return spec[5:].encode()
    raise SystemExit("bad body spec: " + spec)


def main(argv):
    if len(argv) >= 3 and argv[0] == "frames":
        out, rest = argv[1], argv[2:]
        items = [(rest[0], b"")]
        if (len(rest) - 1) % 2:
            raise SystemExit("frames: an item header without a body")
        for i in range(1, len(rest), 2):
            items.append((rest[i], body_of(rest[i + 1])))
        open(out, "wb").write(frame(items))
        return 0
    if len(argv) >= 2 and argv[0] == "raw":
        data = b""
        for p in argv[2:]:
            if p.startswith("u32:"):
                data += struct.pack(">I", int(p[4:]))
            elif p.startswith("text:"):
                data += p[5:].encode()
            elif p.startswith("hex:"):
                data += bytes.fromhex(p[4:])
            else:
                raise SystemExit("bad piece: " + p)
        open(argv[1], "wb").write(data)
        return 0
    sys.stderr.write("usage: abwire.py frames OUT HEADER [HEADER BODY]... | raw OUT PIECE...\n")
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
