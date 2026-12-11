#!/bin/sh
set -eu

[ "$#" -eq 2 ] || { echo '用法：make-ar-copy.sh 原厂AR_Creator 输出副本' >&2; exit 2; }
stock=$1
output=$2
hash() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum < "$1"
    else
        shasum -a 256 < "$1"
    fi
}

[ ! -e "$output" ] && [ ! -L "$output" ] || { echo '输出路径已存在。' >&2; exit 1; }
[ "$(hash "$stock" | cut -d ' ' -f 1)" = 2a746f28b9633eb87b1aa904277ae1c009f062ff8fde5f70783170f27cff83da ] ||
    { echo '原厂程序版本不匹配。' >&2; exit 1; }
temp=$(mktemp "${output}.XXXXXX")
trap 'rm -f "$temp"' EXIT
cp "$stock" "$temp"
printf '\037\040\003\325' | dd of="$temp" bs=1 seek=$((0xe01c8)) conv=notrunc 2>/dev/null
[ "$(hash "$temp" | cut -d ' ' -f 1)" = 513bc43fef9cd215c9e1b3c02eb9cf062532a735ffc21cfe1b829267bfa1a62d ]
chmod 0755 "$temp"
ln "$temp" "$output"
