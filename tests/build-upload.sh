#!/bin/sh
set -eu
base=$(cd "$(dirname "$0")/.." && pwd)
src="$base/src"
epass="$src/funcs/epass"
"${CC:-cc}" ${CFLAGS:-} -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -pthread \
    -I"$src" -I"$epass" "$base/tests/upload_server.c" "$src/aio_util.c" \
    "$epass/file_ops.c" "$epass/protocol.c" "$epass/crc32.c" "$epass/io_utils.c" \
    "$epass/shell_exec.c" "$epass/functionfs_descriptors.c" "$src/funcs/fido/third_party/sha256.c" \
    -Wl,--wrap=renameat2 -o "${1:?pass output path}"
