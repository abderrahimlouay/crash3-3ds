#!/bin/sh
# Builds build-3ds/crash3.3dsx in devkitPro's container. Run ./build-pc.sh before.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
exec docker run --rm --user "$(id -u):$(id -g)" -v "$root:$root" -w "$root" devkitpro/devkitarm:latest sh -ec "
    cmake -S n3ds -B build-3ds -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/3DS.cmake -DCMAKE_BUILD_TYPE=Release
    cmake --build build-3ds -- -j 8"
