#!/usr/bin/env bash
set -euo pipefail

# Ubuntu packages for the CI jobs, with the downloaded .deb files kept in <dir>
# between runs. apt decides what is installed; a cached file is used only when
# it is the one apt's index names, so an old cache cannot hide a missing package.
#   plan     what apt would download for all jobs, as the cache key
#   fetch    download what is not cached (the build job, which saves the cache)
#   install  install the named sets
export LC_ALL=C

build=(
    build-essential cmake libgl1-mesa-dev
    libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev
    libasound2-dev libgtk-3-dev libcurl4-openssl-dev
    libfontconfig-dev libjpeg-turbo8-dev pkg-config
    libavcodec-dev libavformat-dev libswscale-dev libavutil-dev
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
    gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly
)
smoke=(
    libgl1-mesa-dev libx11-dev libxrandr-dev
    libxinerama-dev libxcursor-dev libxi-dev libasound2-dev libgtk-3-dev
    libcurl4-openssl-dev libfontconfig-dev libjpeg-turbo8-dev
    libavcodec-dev libavformat-dev libswscale-dev libavutil-dev
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
    jq curl liblz4-1 inotify-tools iproute2 procps tzdata
)
real_app=(build-essential cmake pkg-config xvfb libgl1-mesa-dri mesa-utils)

usage() {
    echo 'Usage: ci-apt.sh plan <dir> | ci-apt.sh fetch <dir> | ci-apt.sh install <dir> <set>...' >&2
    echo 'Sets: build smoke real-app' >&2
    exit 2
}

[[ $# -ge 2 && -n $2 ]] || usage
command=$1
cache_dir=$2
shift 2
packages=()
case $command in
    plan|fetch)
        [[ $# -eq 0 ]] || usage
        packages=("${build[@]}" "${smoke[@]}" "${real_app[@]}")
        ;;
    install)
        [[ $# -gt 0 ]] || usage
        for set_name in "$@"; do
            case $set_name in
                build) packages+=("${build[@]}") ;;
                smoke) packages+=("${smoke[@]}") ;;
                real-app) packages+=("${real_app[@]}") ;;
                *) usage ;;
            esac
        done
        ;;
    *) usage ;;
esac

mkdir -p -- "$cache_dir"
cache_dir=$(cd -- "$cache_dir" && pwd -P)
list=$cache_dir.list

file_ok() {
    local digest
    [[ -f $cache_dir/$name && ! -L $cache_dir/$name ]] || return 1
    # Hash stdin so escaped filenames, including literal %3a, stay unchanged.
    digest=$(sha256sum < "$cache_dir/$name") || return 1
    [[ ${digest%% *} == "$hash" ]]
}

prepare_cache() {
    local hash size name path keep expected
    local names=()
    local usable=0 total=0 usable_bytes=0 total_bytes=0
    [[ -s $list ]] || { echo "Missing or empty apt list: $list" >&2; exit 1; }
    while read -r hash size name; do
        names+=("$name")
        total=$((total + 1))
        total_bytes=$((total_bytes + size))
        # apt trusts the size of cached files; check their contents first.
        if file_ok; then
            usable=$((usable + 1))
            usable_bytes=$((usable_bytes + size))
        else
            sudo rm -rf -- "$cache_dir/$name"
        fi
    done < "$list"
    shopt -s nullglob dotglob
    for path in "$cache_dir"/*; do
        keep=false
        for expected in "${names[@]}"; do
            if [[ ${path##*/} == "$expected" ]]; then keep=true; break; fi
        done
        if [[ $keep == false ]]; then sudo rm -rf -- "$path"; fi
    done
    shopt -u nullglob dotglob
    sudo mkdir -p -- "$cache_dir/partial"
    awk -v n="$usable" -v m="$total" -v x="$usable_bytes" -v y="$total_bytes" \
        'BEGIN { printf "apt cache: %d of %d files usable, %.1f MB of %.1f MB\n", n, m, x / 1000000, y / 1000000 }'
}

case $command in
    plan)
        work=$(mktemp -d)
        trap 'rm -rf -- "$work"' EXIT
        mkdir -p -- "$work/archives/partial"
        sudo apt-get update
        # An empty archive directory makes apt list even cached downloads.
        sudo apt-get install -y --print-uris -o Acquire::ForceHash=SHA256 \
            -o "Dir::Cache::archives=$work/archives" "${packages[@]}" > "$work/uris"
        # Mirrors vary between runners; only content belongs in the key.
        awk '
            /^[\047"]/ {
                if (NF != 4 || $1 !~ /^\047[^\047]+\047$/ ||
                    $2 !~ /^[^\/[:space:]]+\.deb$/ || $3 !~ /^[0-9]+$/ ||
                    $4 !~ /^SHA256:[0-9a-fA-F]+$/ || length($4) != 71) {
                    print "Invalid apt URI line: " $0 > "/dev/stderr"
                    exit 1
                }
                print tolower(substr($4, 8)), $3, $2
            }
        ' "$work/uris" | sort > "$work/list"
        [[ -s $work/list ]] || { echo 'Empty apt download list' >&2; exit 1; }
        mv -- "$work/list" "$list"
        digest=$(sha256sum < "$list")
        prefix=apt-${ImageOS:-linux}-
        key=$prefix${digest%% *}
        if [[ -n ${GITHUB_OUTPUT:-} ]]; then
            printf 'key=%s\nprefix=%s\n' "$key" "$prefix" >> "$GITHUB_OUTPUT"
        fi
        awk -v key="$key" '{ bytes += $2 } END {
            printf "apt plan: %d files, %.1f MB, %s\n", NR, bytes / 1000000, key
        }' "$list"
        ;;
    fetch)
        prepare_cache
        sudo apt-get install -y --download-only -o "Dir::Cache::archives=$cache_dir" "${packages[@]}"
        while read -r hash size name; do
            file_ok || { echo "Missing or invalid apt download: $name" >&2; exit 1; }
        done < "$list"
        sudo rm -rf -- "$cache_dir/partial" "$cache_dir/lock"
        # The cache action runs as the runner user, not root or _apt.
        sudo chown -R "$(id -u):$(id -g)" -- "$cache_dir"
        ;;
    install)
        prepare_cache
        sudo apt-get install -y -o "Dir::Cache::archives=$cache_dir" "${packages[@]}"
        ;;
esac
