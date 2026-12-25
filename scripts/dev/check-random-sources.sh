#!/usr/bin/env bash
set -euo pipefail

# Files that may call the operating system's generators directly (second
# pattern): the helper itself, and the E2E core's PSA generator.
os_allow_list=(common/OsRandom.cpp common/E2E.cpp common/E2E.h)

repo_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
cd -- "$repo_root"
export LC_ALL=C

# Generators that are never used: the standard library's engines and the C
# functions, also when qualified (std::rand, ::random).
pattern='random_device|mt19937|minstd_rand|default_random_engine|ranlux|knuth_b|arc4random|(^|[^A-Za-z0-9_.>:])((std)?::)?(s?rand|random|s?random48|[dlm]rand48|rand_r)[[:space:]]*\('
# The operating system's generators: only through common/OsRandom.
os_pattern='getrandom|getentropy|BCryptGenRandom|RtlGenRandom|SystemFunction036|rand_s[[:space:]]*\(|/dev/u?random|SecRandomCopyBytes|CCRandomGenerateBytes|psa_generate_random'
count=0
while IFS= read -r -d '' file; do
    file_pattern="$pattern|$os_pattern"
    for entry in "${os_allow_list[@]}"; do
        if [[ "$file" == "$entry" ]]; then file_pattern=$pattern; break; fi
    done
    if matches=$(grep -nE -- "$file_pattern" "$file"); then
        while IFS= read -r match; do
            printf '%s:%s: %s\n' "$file" "${match%%:*}" "${match#*:}"
            count=$((count + 1))
        done <<< "$matches"
    else
        status=$?
        if [[ $status -ne 1 ]]; then exit "$status"; fi
    fi
done < <(find common server venue \
    -type d \( -name 'build*' -o -name bin -o -name third_party -o -name _deps \) -prune -o \
    -type f \( -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name '*.cc' -o -name '*.cpp' -o -name '*.mm' \) -print0)

if [[ $count -ne 0 ]]; then
    printf 'random source check: %s disallowed use(s); generate random values with common/OsRandom.h\n' "$count"
    exit 1
fi
echo 'random source check: ok'
