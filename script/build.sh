#!/usr/bin/env bash
# Build and package cmake-tui-tool for Linux / macOS.
# Usage: ./script/build.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

NAME="cmake-tui-tool"
OS="$(uname -s)"
ARCH="$(uname -m)"

case "$OS" in
    Linux)  PLATFORM="linux" ;;
    Darwin) PLATFORM="macos" ;;
    *)
        echo "Unsupported OS: $OS" >&2
        exit 1
        ;;
esac

VERSION="$(sed -n 's/^project(cmake-tui-tool VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt | head -n 1)"
if [ -z "$VERSION" ]; then
    echo "Could not read version from CMakeLists.txt" >&2
    exit 1
fi

echo "Building $NAME v$VERSION (release) for $PLATFORM/$ARCH ..."
git submodule update --init --recursive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

BIN="$ROOT/build/$NAME"
if [ ! -f "$BIN" ]; then
    echo "Build finished but executable not found: $BIN" >&2
    exit 1
fi
echo "Executable: $BIN"

DIST="$ROOT/build/dist"
mkdir -p "$DIST"
ARCHIVE="$DIST/${NAME}-${VERSION}-${PLATFORM}-${ARCH}.tar.gz"
tar -czf "$ARCHIVE" -C "$ROOT/build" "$NAME"
echo "Packaged: $ARCHIVE"
