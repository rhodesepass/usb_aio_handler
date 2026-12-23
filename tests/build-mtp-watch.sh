#!/bin/sh
set -eu
tests=$(cd "$(dirname "$0")" && pwd)
src=${MTP_SOURCE:-"$tests/.."}/src
mtp="$src/funcs/mtp"
# The test intercepts read() with --wrap; fortified builds rename fixed-size
# reads to __read_chk and would bypass the control endpoint observation.
"${CC:-cc}" ${CFLAGS:-} -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -D_GNU_SOURCE -O1 -Wall -ffunction-sections \
    -I"$src" -I"$mtp" "$tests/test_mtp_watch.c" "$src/aio_log.c" "$src/aio_util.c" \
    "$mtp"/*.c "$mtp"/mtp_operations/*.c -Wl,--gc-sections -Wl,--wrap=write \
    -Wl,--wrap=read -Wl,--wrap=ioctl -pthread -o "${1:?pass output path}"
