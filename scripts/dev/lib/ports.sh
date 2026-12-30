#!/usr/bin/env bash
# Shared smoke ports. SMOKE_PORT_MIN / SMOKE_PORT_MAX bound the inclusive
# range (defaults 18000 / 29999); give concurrent runs disjoint ranges.
# A range that overlaps the kernel's ephemeral ports (Linux:
# /proc/sys/net/ipv4/ip_local_port_range) is refused; an override in it
# is only warned about.
# No script port variable is named PORT_MIN or PORT_MAX; those names are
# reserved so SMOKE_PORT_MIN / SMOKE_PORT_MAX cannot be port overrides.
# Call pick_port PORT MCP_PORT ... in the current shell, not with $(...).
# It always assigns each name, ignoring plain PORT etc. from the environment.
# Non-empty SMOKE_<NAME> overrides are checked: decimal 1-65535, free, and
# not already handed out in this run; failures name the override and exit 2.
# Empty overrides mean unset. Pass all names at once so automatic choices
# also avoid overrides for ports needed later in the run.
# A probe checks both loopback addresses: listeners or recent connections
# mean not free. It cannot reserve a port until the smoke starts its listener.
# Unrelated programs can still race it.

if [ "${_SMOKE_PORTS_LOADED:-}" = 1 ]; then return 0; fi
_SMOKE_PORTS_LOADED=1
_SMOKE_PORTS_USED=()

pick_port() {
    local _smoke_name _smoke_port _smoke_override _smoke_mode
    # Assign checked overrides first, then pick the remaining ports.
    for _smoke_mode in override automatic; do
        for _smoke_name in "$@"; do
            _smoke_override=SMOKE_$_smoke_name
            if [ -n "${!_smoke_override:-}" ]; then
                [ "$_smoke_mode" = override ] || continue
            else
                [ "$_smoke_mode" = automatic ] || continue
            fi
            _smoke_port=$(python3 -I - "${SMOKE_PORT_MIN-18000}" "${SMOKE_PORT_MAX-29999}" \
                "$_smoke_override" "${!_smoke_override:-}" \
                "${_SMOKE_PORTS_USED[@]+${_SMOKE_PORTS_USED[@]}}" <<'PY'
import errno
import random
import socket
import sys

name, value = sys.argv[3:5]
used = {int(port) for port in sys.argv[5:]}

# The kernel hands out source ports of outgoing connections from this range
# (Linux; skipped where /proc lacks it). A port picked there can be taken by
# some connection before the server under test binds it.
def ephemeral():
    try:
        with open("/proc/sys/net/ipv4/ip_local_port_range") as f:
            lo, hi = (int(v) for v in f.read().split())
        return lo, hi
    except (OSError, ValueError):
        return None

def free(port):
    for family, address in ((socket.AF_INET, "127.0.0.1"), (socket.AF_INET6, "::1")):
        try:
            with socket.socket(family, socket.SOCK_STREAM) as sock:
                # Plain bind rejects listeners and TIME_WAIT regardless of reuse options.
                sock.bind((address, port))
        except OSError as error:
            if family == socket.AF_INET6 and error.errno in (
                errno.EAFNOSUPPORT, errno.EPROTONOSUPPORT, errno.EADDRNOTAVAIL
            ):
                continue  # IPv6 loopback is not available on this host.
            return False
    return True

if value:
    def invalid(reason):
        print(f"pick_port: {name}={value!r}: {reason}", file=sys.stderr)
        sys.exit(2)

    digits = value.lstrip("0")
    if not value.isascii() or not value.isdecimal() or len(digits) > 5:
        invalid("need a decimal port number 1-65535")
    port = int(digits or "0")
    if not 1 <= port <= 65535:
        invalid("need a decimal port number 1-65535")
    if port in used:
        invalid("port already handed out in this run")
    if not free(port):
        invalid("port is not free (in use, or closed within the last minute or so)")
    eph = ephemeral()
    if eph and eph[0] <= port <= eph[1]:
        print(f"pick_port: warning: {name}={port} is in the ephemeral port range "
              f"{eph[0]}-{eph[1]}; an outgoing connection may take it first", file=sys.stderr)
    print(port)
    sys.exit(0)

try:
    low, high = (int(v) if v.isascii() and v.isdecimal() else 0 for v in sys.argv[1:3])
    if not 1 <= low <= high <= 65535:
        raise ValueError
except ValueError:
    sys.exit("pick_port: need 1 <= SMOKE_PORT_MIN <= SMOKE_PORT_MAX <= 65535")
eph = ephemeral()
if eph and low <= eph[1] and eph[0] <= high:
    sys.exit(f"pick_port: SMOKE_PORT_MIN-SMOKE_PORT_MAX ({low}-{high}) overlaps the ephemeral "
             f"port range {eph[0]}-{eph[1]} (/proc/sys/net/ipv4/ip_local_port_range): "
             f"pick a range outside it")

# Visit each candidate at most once: bounded even for a full or tiny range.
size = high - low + 1
start = random.randrange(size)
for offset in range(size):
    port = low + (start + offset) % size
    if port not in used and free(port):
        print(port)
        break
else:
    sys.exit(f"pick_port: no free port in {low}-{high} after {size} candidates "
             "(already used, in use, or recently closed)")
PY
            ) || exit $?
            printf -v "$_smoke_name" '%s' "$_smoke_port"
            _SMOKE_PORTS_USED+=("$_smoke_port")
        done
    done
}
