#!/bin/sh
# Installs Pipit for the current user, building it first when run from the source code.
# No root needed. "./install.sh uninstall" removes it and keeps your library.
set -eu
cd "$(dirname "$0")"
bin="$HOME/.local/bin/pipit"
apps="$HOME/.local/share/applications/org.pipit.Player.desktop"
icon="$HOME/.local/share/icons/hicolor/scalable/apps/org.pipit.Player.svg"
if [ "${1:-}" = uninstall ]; then
    rm -f "$bin" "$apps" "$icon"
    echo "Pipit was removed. Your library is still in ${XDG_DATA_HOME:-$HOME/.local/share}/pipit"
    exit 0
fi
if [ -d src ]; then make; fi
missing=$(ldd ./pipit | awk '/not found/ {print $1}' | sort -u)
if [ -n "$missing" ]; then
    echo "Pipit needs these libraries, please install them first:" >&2
    echo "$missing" >&2
    exit 1
fi
install -Dm755 pipit "$bin"
install -Dm644 data/org.pipit.Player.svg "$icon"
mkdir -p "$(dirname "$apps")"
sed "s|@BIN@|$bin|" data/org.pipit.Player.desktop > "$apps"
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
