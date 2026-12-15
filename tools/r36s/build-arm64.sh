#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 3 ]]; then
    printf 'Usage: %s FOCAL_SYSROOT DEPENDENCY_OVERLAY BUILD_DIR\n' "$0" >&2
    exit 2
fi

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
sysroot=$(realpath -e -- "$1")
overlay=$(realpath -e -- "$2")
build_dir=$(realpath -m -- "$3")
target=aarch64-linux-gnu
gcc_dir=$sysroot/usr/lib/gcc/$target/9
target_lib=$sysroot/usr/lib/$target
overlay_lib=$overlay/usr/lib/$target
runtime_paths=$overlay_lib:$target_lib:$target_lib/pulseaudio:$sysroot/lib/$target
flags="--gcc-install-dir=$gcc_dir -mcpu=cortex-a35 -mno-outline-atomics"
vulkan=(-DREVC_NATIVE_VULKAN=OFF)
linker_flags="-Wl,-rpath-link,$runtime_paths"

for required in "$gcc_dir/crtbeginS.o" "$overlay_lib/libopenal.so" "$overlay_lib/libmpg123.so"; do
    if [[ ! -r "$required" ]]; then
        printf 'Missing ARM64 dependency: %s\n' "$required" >&2
        exit 1
    fi
done

export PKG_CONFIG_SYSROOT_DIR="$sysroot"
export PKG_CONFIG_LIBDIR="$target_lib/pkgconfig:$sysroot/usr/share/pkgconfig"
unset PKG_CONFIG_PATH

if [[ ${VICECITYX_NATIVE_VULKAN:-0} == 1 ]]; then
    : "${VICECITYX_VULKAN_SYSROOT:?Set a sysroot with the AArch64 Vulkan loader and headers}"
    vk_sysroot=$(realpath -e -- "$VICECITYX_VULKAN_SYSROOT")
    scripts="$source_dir/tools/r36s"
    patches=("$scripts"/librw-native-*.patch)
    revision=$(git -C "$source_dir/vendor/librw" rev-parse --short HEAD)
    patch_id=$(cat "${patches[@]}" | sha256sum | cut -c1-12)
    mkdir -p -- "$build_dir"
    staged="$build_dir/librw-$revision-$patch_id"
    include="$build_dir/vulkan-headers"
    mkdir -p -- "$include"
    cp -a -- "$vk_sysroot/usr/include/vulkan" "$vk_sysroot/usr/include/vk_video" "$include/"
    if [[ ! -d "$staged" ]]; then
        scratch=$(mktemp -d "$build_dir/librw.XXXXXX")
        git -C "$source_dir/vendor/librw" archive HEAD | tar -xf - -C "$scratch"
        for change in "${patches[@]}"; do
            patch --batch --fuzz=0 -d "$scratch" -p1 < "$change"
        done
        mv -- "$scratch" "$staged"
    fi

    vulkan=(-DREVC_NATIVE_VULKAN=ON "-DREVC_LIBRW_SOURCE_DIR=$staged"
        "-DVulkan_INCLUDE_DIR=$include" "-DVulkan_LIBRARY=$vk_sysroot/usr/lib/$target/libvulkan.so.1")
    linker_flags+=" -fuse-ld=lld -Wl,--allow-shlib-undefined"
fi

cmake -S "$source_dir" -B "$build_dir" -G Ninja \
    -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_C_COMPILER=clang-20 -DCMAKE_CXX_COMPILER=clang++-20 \
    -DCMAKE_C_COMPILER_TARGET="$target" -DCMAKE_CXX_COMPILER_TARGET="$target" \
    -DCMAKE_SYSROOT="$sysroot" "-DCMAKE_FIND_ROOT_PATH=$overlay;$sysroot" \
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
    "-DCMAKE_C_FLAGS=$flags" "-DCMAKE_CXX_FLAGS=$flags" \
    "-DCMAKE_EXE_LINKER_FLAGS=$linker_flags" -DCMAKE_SKIP_RPATH=ON \
    "-DOPENAL_INCLUDE_DIR=$overlay/usr/include/AL" "-DOPENAL_LIBRARY=$overlay_lib/libopenal.so" \
    "-Dmpg123_INCLUDE_DIR=$overlay/usr/include" "-Dmpg123_LIBRARIES=$overlay_lib/libmpg123.so" \
    -DLIBRW_PLATFORM=GL3 -DLIBRW_GL3_GFXLIB=SDL2 -DREVC_R36S_PROFILE=ON \
    -DREVC_R36S_VULKAN_SHADERS=ON "${vulkan[@]}" -DCMAKE_BUILD_TYPE=Release -DREVC_INSTALL=OFF
cmake --build "$build_dir" --parallel "${VICECITYX_BUILD_JOBS:-4}"
sha256sum "$build_dir/src/reVC"
