#!/bin/sh
set -e
cd "$(dirname "$0")"
NDK=${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME to your NDK path}
cmake -S native -B out -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release
cmake --build out
mkdir -p module/zygisk
cp out/libdevspoof.so module/zygisk/arm64-v8a.so
rm -f DevSpoof.zip
(cd module && zip -r ../DevSpoof.zip . -x '.*')
echo "Built DevSpoof.zip"
