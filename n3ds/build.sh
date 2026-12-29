#!/bin/sh
# Builds build-3ds/crash3.3dsx in devkitPro's container. Run ./build-pc.sh before.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
docker run --rm --user "$(id -u):$(id -g)" -v "$root:$root" -w "$root" devkitpro/devkitarm:latest sh -ec "
    cmake -S n3ds -B build-3ds -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/3DS.cmake -DCMAKE_BUILD_TYPE=Release
    cmake --build build-3ds -- -j 8"
# Luma3DS would refuse to start a program that fails this.
python3 "$root/tools/check3dsx.py" "$root/build-3ds/crash3.3dsx"
echo "build-3ds/crash3.3dsx is ready"
