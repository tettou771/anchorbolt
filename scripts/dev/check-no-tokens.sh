#!/usr/bin/env bash
set +x
set -euo pipefail

# New smokes write tokens to *.token files and do not print them.
# Mask values, never diagnostics: this filter is the safety net.
# Exit 0: clean; 3: found and masked; any other status: incomplete.
python=python3
command -v "$python" >/dev/null 2>&1 || python=python
exec "$python" -I "$(dirname "$0")/check-no-tokens.py" "$@"
