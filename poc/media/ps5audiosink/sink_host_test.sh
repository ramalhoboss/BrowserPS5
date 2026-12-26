#!/usr/bin/env bash
# The sound sink on the PC (sink_host_test.c): does the sound of a live source
# (Web Audio) and of a file (<audio>) reach the title's rings? Needs gcc and
# libgstreamer-plugins-base1.0-dev.
#
#   bash sink_host_test.sh
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT

# The FreeBSD headers the sink includes.
mkdir "$out/sys"
printf '#include <sched.h>\ntypedef cpu_set_t cpuset_t;\n' > "$out/sys/cpuset.h"
printf '#include <pthread.h>\n' > "$out/pthread_np.h"

# shellcheck disable=SC2046 # one word per flag
gcc -std=gnu11 -O2 -Wall -D_GNU_SOURCE -I"$out" -I"$here" -I"$here/../../common" \
    -o "$out/sink_host_test" "$here/sink_host_test.c" "$here/ps5audiosink.c" \
    $(pkg-config --cflags --libs gstreamer-audio-1.0 gstreamer-app-1.0) -lpthread -lrt

status=0
"$out/sink_host_test" live || status=1
"$out/sink_host_test" file || status=1
exit $status
