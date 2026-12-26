#!/bin/sh
# Build a native Linux mapmaker (for building maps on Linux, same output as
# mapmaker.exe). Needs gcc. Output: ../mapmaker
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/../../src"
OUT="${1:-$HERE/../mapmaker}"
CFLAGS="-O2 -std=gnu99 -w -I$HERE -I$HERE/zlib -D_FILE_OFFSET_BITS=64"
FILES="$HERE/mm_main.c $HERE/mm_util.c $HERE/mm_pbf.c $HERE/mm_classify.c $HERE/mm_geom.c \
 $HERE/mm_graph.c $HERE/mm_search.c $HERE/mm_sea.c $HERE/mm_cells.c $HERE/mm_write.c \
 $HERE/mm_check.c $HERE/mm_deflate.c $SRC/navnorm.c \
 $HERE/zlib/adler32.c $HERE/zlib/crc32.c $HERE/zlib/inffast.c $HERE/zlib/inflate.c \
 $HERE/zlib/inftrees.c $HERE/zlib/zutil.c"
# -static: the glibc and libm code is put inside the binary, so it runs on any
# x86-64 Linux (no "version `GLIBC_2.38' not found" on older distros).
gcc $CFLAGS $FILES -static -lm -lpthread -o "$OUT"
echo "built $OUT"
