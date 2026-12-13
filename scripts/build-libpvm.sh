#!/bin/bash
# 构建 iOS 静态库：设备(arm64) + 模拟器(arm64/x86_64)，最后合成 xcframework
# 用法：./scripts/build-libpvm.sh          产物在 build/
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/src"
INC="$ROOT/include"
OUT="$ROOT/build"
CFLAGS="-O2 -std=c99 -fno-common -I$INC -I$SRC -DPVM_EMBEDDED=1"

SOURCES=("$SRC/rv64.c" "$SRC/machine.c" "$SRC/pvm_api.c")

rm -rf "$OUT"
mkdir -p "$OUT"/{iphoneos,iphonesim-arm64,iphonesim-x86_64}

echo "==> iphoneos/arm64"
for f in "${SOURCES[@]}"; do
  xcrun --sdk iphoneos clang -arch arm64 $CFLAGS -c "$f" -o "$OUT/iphoneos/$(basename "${f%.c}").o"
done
xcrun --sdk iphoneos libtool -static -o "$OUT/libpvm-ios.a" "$OUT"/iphoneos/*.o

echo "==> iphonesimulator/arm64"
for f in "${SOURCES[@]}"; do
  xcrun --sdk iphonesimulator clang -arch arm64 $CFLAGS -c "$f" -o "$OUT/iphonesim-arm64/$(basename "${f%.c}").o"
done
xcrun --sdk iphonesimulator libtool -static -o "$OUT/libpvm-sim-arm64.a" "$OUT"/iphonesim-arm64/*.o

echo "==> iphonesimulator/x86_64"
for f in "${SOURCES[@]}"; do
  xcrun --sdk iphonesimulator clang -arch x86_64 $CFLAGS -c "$f" -o "$OUT/iphonesim-x86_64/$(basename "${f%.c}").o"
done
xcrun --sdk iphonesimulator libtool -static -o "$OUT/libpvm-sim-x86_64.a" "$OUT"/iphonesim-x86_64/*.o

echo "==> lipo 模拟器双架构"
lipo -create "$OUT/libpvm-sim-arm64.a" "$OUT/libpvm-sim-x86_64.a" \
     -output "$OUT/libpvm-sim.a"

echo "==> 生成 xcframework"
rm -rf "$OUT/libpvm.xcframework"
xcodebuild -create-xcframework \
  -library "$OUT/libpvm-ios.a" -headers "$INC" \
  -library "$OUT/libpvm-sim.a" -headers "$INC" \
  -output "$OUT/libpvm.xcframework"

echo "==> 完成"
lipo -info "$OUT/libpvm-ios.a"
lipo -info "$OUT/libpvm-sim.a"
ls -la "$OUT"