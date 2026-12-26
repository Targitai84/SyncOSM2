#!/bin/sh
# Cross-build mapmaker.exe for 64-bit Windows with clang + lld-link, linked
# against the system msvcrt.dll (no MinGW / Visual Studio). Runs on Linux.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/../../src"
OUT="${1:-$HERE/../mapmaker.exe}"
TMP="$(mktemp -d)"
LLVM="$(dirname "$(readlink -f "$(command -v lld-link)")")"
CFLAGS="--target=x86_64-pc-windows-msvc -O2 -ffreestanding -nostdlibinc -mno-stack-arg-probe -fno-stack-protector \
 -fms-extensions -w -Werror=implicit-function-declaration -DMM_NO_THREADS -I$HERE/win/include -I$HERE/zlib -I$HERE -D_CRT_SECURE_NO_WARNINGS"
FILES="$HERE/mm_main.c $HERE/mm_util.c $HERE/mm_pbf.c $HERE/mm_classify.c $HERE/mm_geom.c $HERE/mm_graph.c \
 $HERE/mm_search.c $HERE/mm_sea.c $HERE/mm_cells.c $HERE/mm_write.c $HERE/mm_check.c $HERE/mm_deflate.c $HERE/win/crt.c $SRC/navnorm.c \
 $HERE/zlib/adler32.c $HERE/zlib/crc32.c $HERE/zlib/inffast.c $HERE/zlib/inflate.c $HERE/zlib/inftrees.c $HERE/zlib/zutil.c"
for f in $FILES; do
    clang $CFLAGS -c "$f" -o "$TMP/$(basename "$f" .c).obj"
done
"$LLVM/llvm-dlltool" -m i386:x86-64 -d "$HERE/win/msvcrt.def" -l "$TMP/msvcrt.lib"
"$LLVM/llvm-dlltool" -m i386:x86-64 -d "$HERE/win/kernel32.def" -l "$TMP/kernel32.lib"
lld-link /nologo /subsystem:console /entry:mainCRTStartup /nodefaultlib /stack:16777216,16777216 \
    /out:"$OUT" "$TMP"/*.obj "$TMP/msvcrt.lib" "$TMP/kernel32.lib"
rm -rf "$TMP"
echo "built $OUT"
