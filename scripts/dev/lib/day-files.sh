#!/usr/bin/env bash
# Fabricated daily files for a server data dir, in the shape serve writes, so
# a smoke can have days from long ago: write them into <data>/apps/<app>/
# while serve is not running (its startup pass drops what is past the
# --keep-*-days and compresses the rest).

# fab_hb <file> <day> <rows> <first seq>: a day of heartbeats every 86400/rows s
# shaped like a real venue's (fps, rssBytes, uptimeSec, frameCount, cpuPercent,
# cpuThreadMaxPercent vary).
fab_hb() {
    python3 - "$@" <<'EOF'
import json, random, sys
path, day, n, seq = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
rnd = random.Random(day)
step = 86400 / n
rss, frames = 412_000_000, 0
with open(path, "w") as f:
    for i in range(n):
        s = int(i * step)
        at = "%sT%02d:%02d:%02d" % (day, s // 3600, s // 60 % 60, s % 60)
        fps = round(60 - abs(rnd.gauss(0, 0.6)), 2)
        frames += int(fps * step)
        rss += rnd.randint(-40000, 48000)
        h = {"app": {"fps": fps, "frameCount": frames, "uptimeSec": round(s + 812.4 + rnd.random(), 1),
                     "rssBytes": rss, "privateBytes": rss - 61_000_000 + rnd.randint(0, 9000),
                     "cpuSeconds": round(s * 1.31 + 1060.5, 3),
                     "pid": 48213, "version": "1.4.2"},
             "venue": {"cpuPercent": round(rnd.uniform(118, 145), 1),
                       "cpuThreadMaxPercent": round(rnd.uniform(70, 99), 1),
                       "git": "3f9c2a1d7e8b6c5a4f3e2d1c0b9a8f7e6d5c4b3a",
                       "machine": {"memTotalBytes": 34_359_738_368,
                                   "memAvailBytes": 21_000_000_000 + rnd.randint(-80_000_000, 80_000_000)},
                       "caps": {"control": True, "update": True, "reboot": True,
                                "screenshots": True, "mcp": "ReadOnly"}}}
        f.write(json.dumps({"at": at, "seq": seq + i, "health": h}, separators=(",", ":")) + "\n")
EOF
}
fab_log() {  # <file> <day> <rows> <tag>
    python3 - "$@" <<'EOF'
import json, sys
path, day, n, tag = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
with open(path, "w") as f:
    for i in range(n):
        s = i * 86400 // n
        at = "%02d:%02d:%02d" % (s // 3600, s // 60 % 60, s % 60)
        f.write(json.dumps({"at": at, "src": "app",
                            "text": "%s line %d: scene %d loaded" % (tag, i, i % 7)}) + "\n")
EOF
}
fab_alert() {  # <file> <day> <tag>
    python3 - "$@" <<'EOF'
import json, sys
path, day, tag = sys.argv[1], sys.argv[2], sys.argv[3]
with open(path, "w") as f:
    for i, ev in enumerate(["down", "restart", "up"]):
        f.write(json.dumps({"at": "%sT0%d:00:00" % (day, i + 1), "seq": 70000 + i,
                            "event": ev, "text": "%s %s" % (tag, ev)}) + "\n")
EOF
}
