#!/bin/sh
# Builds Pipit and installs it for the current user. No root needed.
set -eu
cd "$(dirname "$0")"
make
make install
# Let KDE notice the icon and menu entry straight away.
if command -v kbuildsycoca6 >/dev/null 2>&1; then kbuildsycoca6 >/dev/null 2>&1 || true; fi
if ! command -v yt-dlp >/dev/null 2>&1; then
    dir="${XDG_DATA_HOME:-$HOME/.local/share}/pipit"
    mkdir -p "$dir"
    if [ ! -f "$dir/yt-dlp" ]; then
        echo "Downloading yt-dlp (3 MB)..."
        tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
        base=https://github.com/yt-dlp/yt-dlp/releases/latest/download
        curl -fsSL "$base/yt-dlp" -o "$tmp/yt-dlp"
        curl -fsSL "$base/SHA2-256SUMS" -o "$tmp/SUMS"
        (cd "$tmp" && grep ' yt-dlp$' SUMS | sha256sum -c -)
        mv "$tmp/yt-dlp" "$dir/yt-dlp"
    fi
fi
echo "Done. Start Pipit from your app menu, or run: $HOME/.local/bin/pipit"
