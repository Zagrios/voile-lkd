#!/bin/sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -arch arm64 -fobjc-arc -O2 -Wall -Wno-deprecated-declarations -o "$tmp/icon" "$here/wsd-icon.m" \
  -framework Cocoa -framework Metal -framework QuartzCore -framework Carbon -framework AudioToolbox -framework CoreAudio -framework IOKit
"$tmp/icon"
