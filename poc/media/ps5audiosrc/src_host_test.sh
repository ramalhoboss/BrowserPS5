#!/usr/bin/env bash
# The microphone source on the PC (src_host_test.c): is it listed, made and
# read as WebKit does it, with no sample lost and the port closed after? Needs
# gcc and libgstreamer1.0-dev with libgstreamer-plugins-base1.0-dev.
#
#   bash src_host_test.sh
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT

# shellcheck disable=SC2046 # one word per flag
gcc -std=gnu11 -O2 -Wall -Werror -DBROWSERPS5_CRASH_HOOK -o "$out/src_host_test" \
    "$here/src_host_test.c" "$here/ps5audiosrc.c" \
    $(pkg-config --cflags --libs gstreamer-audio-1.0)

"$out/src_host_test"
