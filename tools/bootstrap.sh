#!/bin/sh
# Fetch exactly the pinned compiler for this repository. Never touch shell startup files.
set -eu
cd "$(dirname "$0")/.."
version=0.5.11
case "$(uname -s):$(uname -m)" in
    Linux:x86_64|Linux:amd64) package=ftlc-x64-linux ;;
    Linux:arm64|Linux:aarch64) package=ftlc-a64-linux ;;
    Darwin:arm64) package=ftlc-a64-macos ;;
    *) echo "This helper supports Linux x86-64/arm64 and native Apple Silicon macOS." >&2; exit 2 ;;
esac
expected=$(awk -v p="$package" '$2==p {print $1}' "tools/ftlc-$version.sha256")
[ "${#expected}" = 64 ] || { echo "Missing compiler digest" >&2; exit 1; }
verify() {
    if command -v sha256sum >/dev/null 2>&1; then
        actual=$(sha256sum < "$1")
    else
        actual=$(shasum -a 256 < "$1")
    fi
    [ "${actual%% *}" = "$expected" ]
}
dir=".tools/ftlc-$version/bin"
exe="$dir/ftlc"
mkdir -p "$dir"
if [ -e "$exe" ] || [ -L "$exe" ]; then
    if [ ! -f "$exe" ] || ! verify "$exe"; then
        echo "Existing compiler differs from the pinned digest. Left $exe unchanged." >&2
        exit 1
    fi
else
    temp=$(mktemp "$dir/.ftlc.XXXXXX")
    trap 'rm -f "$temp"' EXIT
    curl -q -fsSL --proto '=https' --proto-redir '=https' --max-redirs 5 \
        --connect-timeout 12 --max-time 240 --retry 2 \
        "https://github.com/rysana-os/ftlc/releases/download/$version/$package" -o "$temp"
    verify "$temp" || { echo "FTLC checksum mismatch" >&2; exit 1; }
    chmod 755 "$temp"
    mv "$temp" "$exe"
fi
"$exe" --version
