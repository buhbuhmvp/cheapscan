#!/bin/bash
# Build CheapScan Stream - live sub-$15 scanner (CopperSpice 2.1)
#
# Two facts that cost hours and are not obvious:
#   1. Only CopperSpice's own MinGW 13.3 toolchain can link against its DLLs
#      (their libstdc++ is the only one exporting __cxa_thread_atexit).
#   2. Do NOT put C:/msys64/mingw64/lib on the link line just to get libcurl.
#      ld then finds msys's libmingw32/libmsvcrt first and the link dies with
#      undefined `_gnu_exception_handler`, `mingw_initcharmax`,
#      `mingw_initltssuo_force`. Pass the import library by absolute path instead.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
DEST="$HERE/stream"
TOOLCHAIN="F:/Toolchains/cs_mingw_13.3"
CS="C:/CopperSpice"
export PATH="$TOOLCHAIN/bin:$PATH"

mkdir -p "$DEST/platforms" "$DEST/themes"

echo "== compiling =="
"$TOOLCHAIN/bin/g++.exe" -std=c++20 -O1 -w "$HERE/gui/cheapscan_stream.cpp" -o "$DEST/CheapScanStream.exe" \
  -I"$CS/include" -I"$CS/include/QtCore" -I"$CS/include/QtGui" \
  -I"C:/msys64/mingw64/include" \
  -L"$CS/lib" -lCsGui2.1 -lCsCore2.1 \
  "C:/msys64/mingw64/lib/libcurl.dll.a" \
  -lws2_32 -lole32 -luuid -lshell32 -luser32 -lgdi32 -lcomdlg32 -loleaut32 \
  -lwinspool -lopengl32 -luxtheme

echo "== staging runtimes =="
cp -n "$CS/bin/libCsCore2.1.dll" "$CS/bin/libCsGui2.1.dll" "$DEST/"
cp -n "$TOOLCHAIN/bin/libstdc++-6.dll" "$TOOLCHAIN/bin/libgcc_s_seh-1.dll" \
      "$TOOLCHAIN/bin/libwinpthread-1.dll" "$DEST/"
cp -n "$CS/lib/CsGuiWin2.1.dll" "$DEST/platforms/"
cp -n "$HERE/ca-bundle.crt" "$DEST/"
for f in libcurl-4.dll libcrypto-3-x64.dll libssl-3-x64.dll libzstd.dll \
         libbrotlicommon.dll libbrotlidec.dll libnghttp2-14.dll libnghttp3-9.dll \
         libngtcp2-16.dll libngtcp2_crypto_ossl-0.dll libssh2-1.dll libpsl-5.dll \
         libidn2-0.dll libunistring-5.dll libiconv-2.dll libintl-8.dll zlib1.dll; do
  cp -n "$HERE/$f" "$DEST/" 2>/dev/null || true
done
cp -n F:/Projects/CheapStockScanner/gui/themes/*.qss F:/Projects/CheapStockScanner/gui/themes/*.pal "$DEST/themes/" 2>/dev/null || true

echo "== selftest (network) =="
"$DEST/CheapScanStream.exe" --selftest
echo "built: $DEST/CheapScanStream.exe"
echo "run:   $DEST/CheapScanStream.exe          (or --pins F,AAL --theme Midnight)"
