#!/usr/bin/env bash
# Source this for hand-made venue requests. Read this checkout, not the binary
# or a test-hook range. First requests speak the lower end of their range;
# AB_PROTO names the upper end for tests that derive neighbouring ranges.
_ab_proto_header=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)/common/Proto.h
_ab_proto_values=$(python3 -I - "$_ab_proto_header" <<'PY'
import pathlib, re, sys
try:
    text = pathlib.Path(sys.argv[1]).read_text()
    text = re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S)
    values = []
    for name in ('kProtoMin', 'kProtoMax'):
        matches = re.findall(r'\b' + name + r'\s*=\s*"(0\.(?:0|[1-9][0-9]*))"\s*;', text)
        if len(matches) != 1:
            raise ValueError('cannot read exactly one valid ' + name)
        values.append(matches[0])
    if int(values[0][2:]) > int(values[1][2:]):
        raise ValueError('kProtoMin exceeds kProtoMax')
    print(' '.join(values))
except (OSError, ValueError) as error:
    print('proto.sh: ' + sys.argv[1] + ': ' + str(error), file=sys.stderr)
    sys.exit(2)
PY
) || { echo 'proto.sh: cannot load the checkout protocol range' >&2; exit 2; }
read -r AB_PROTO_MIN AB_PROTO_MAX <<< "$_ab_proto_values"
AB_PROTO=$AB_PROTO_MAX
AB_PROTO_JSON='"proto":"'"$AB_PROTO_MIN"'","protoMin":"'"$AB_PROTO_MIN"'","protoMax":"'"$AB_PROTO_MAX"'"'
export AB_PROTO_MIN AB_PROTO_MAX AB_PROTO AB_PROTO_JSON
unset _ab_proto_header _ab_proto_values

# Classify an older serve by its wire, not its release string. The body
# file is retained for diagnostics. Any unexpected response fails the smoke.
ab_old_proto_kind() {  # URL TOKEN BODY_FILE -> no-api|development|range
    local status
    status=$(curl -sS --max-time 5 -o "$3" -w '%{http_code}' \
        -H "Authorization: Bearer $2" -H 'Content-Type: application/json' \
        -d "{$AB_PROTO_JSON}" "$1/api/v/whoami") || return 1
    if [ "$status" = 404 ]; then
        echo no-api
    elif [ "$status" = 400 ] && jq -e '.error == "version_mismatch" and .proto == 0' "$3" >/dev/null; then
        echo development
    elif [ "$status" = 400 ] && jq -e '.error == "version_mismatch" and (.proto | type == "string")' "$3" >/dev/null; then
        echo range
    else
        echo "unexpected older serve response: HTTP $status (see $3)" >&2
        return 1
    fi
}
