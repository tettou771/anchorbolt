"""Print name=value of one cookie in a curl cookie jar; run with python3 -I.

http.cookiejar skips curl's #HttpOnly_ lines before Python 3.10.
"""
import sys

if len(sys.argv) != 3:
    sys.exit("usage: cookie-jar.py <jar file> <cookie name>")

cookies = []
try:
    with open(sys.argv[1], encoding="utf-8") as jar:
        for line in jar:
            line = line.rstrip("\r\n")
            if line.startswith("#HttpOnly_"):
                line = line[len("#HttpOnly_"):]
            if not line or line.startswith("#"):
                continue
            fields = line.split("\t")
            if len(fields) == 7 and fields[5] == sys.argv[2]:
                cookies.append(fields[6])
except (OSError, UnicodeError):
    sys.exit("cookie-jar: cannot read jar")

if not cookies:
    sys.exit("cookie-jar: cookie not found")
if len(cookies) != 1:
    sys.exit("cookie-jar: multiple matching cookies")
if not cookies[0]:
    sys.exit("cookie-jar: empty cookie")
print(sys.argv[2] + "=" + cookies[0], end="")
