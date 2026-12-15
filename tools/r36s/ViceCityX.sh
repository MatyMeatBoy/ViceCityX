#!/usr/bin/env bash

# PortMaster entry for the experimental R36S build.
ports=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P) || exit 1
app="$ports/vicecityx"
game="${ports%/*}/ports-datos/vicecityx"
engine="$app/vicecityx"

for folder in /opt/system/Tools/PortMaster /opt/tools/PortMaster \
    "${XDG_DATA_HOME:-$HOME/.local/share}/PortMaster" "$ports/PortMaster"; do
    if [[ -r "$folder/control.txt" ]]; then
        controlfolder=$folder
        source "$controlfolder/control.txt"
        if command -v get_controls >/dev/null; then get_controls; fi
        break
    fi
done

message() {
    if command -v pm_message >/dev/null; then pm_message "$1"; else printf '%s\n' "$1" >&2; fi
}

finish() {
    status=$?
    trap - EXIT
    if command -v pm_finish >/dev/null; then pm_finish; fi
    exit "$status"
}
trap finish EXIT

if [[ ! -x "$engine" || ! -r "$game/data/gta_vc.dat" || ! -r "$game/models/gta3.img" ]]; then
    message "ViceCityX requires the ARM64 engine in ports/vicecityx and the classic PC data in ports-datos/vicecityx."
    exit 1
fi

cache="$game/cache/vicecityx"
mkdir -p -- "$cache" || exit 1
cd -- "$game" || exit 1
export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-kmsdrm}"
mapping=${sdl_controllerconfig:-${SDL_GAMECONTROLLERCONFIG:-}}
if [[ -z ${SDL_GAMECONTROLLERCONFIG_FILE:-} ]]; then
    # PortMaster names this controller by its Nintendo labels. SDL's logical
    # positions must instead be south/east/west/north for the PS2 bindings.
    guid=190000004b4800000011000000010000
    mapped=
    while IFS= read -r line; do
        if [[ -n $line && $line != "$guid,"* ]]; then mapped+="$line"$'\n'; fi
    done <<< "$mapping"
    mapping="$mapped$guid,GO-Super Gamepad,a:b0,b:b1,x:b3,y:b2,leftx:a0,lefty:a1,rightx:a2,righty:a3,leftshoulder:b4,rightshoulder:b5,lefttrigger:b6,righttrigger:b7,dpup:b8,dpdown:b9,dpleft:b10,dpright:b11,back:b12,start:b13,leftstick:b14,rightstick:b15,platform:Linux,"
fi
export SDL_GAMECONTROLLERCONFIG="$mapping"
export LD_LIBRARY_PATH="$app/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export VICECITYX_FPS="${VICECITYX_FPS:-60}"
export VICECITYX_VK_SHADER_DIR="$app/vulkan-shaders"
export VICECITYX_VK_PIPELINE_CACHE="$cache/vulkan-driver.bin"
export VICECITYX_VK_WORLD_PIPELINES="$cache/world-pipelines.txt"

case ${VICECITYX_RENDERER:-vulkan} in
    vulkan)
        if [[ ! -r "$VICECITYX_VK_SHADER_DIR/im2d.vert.spv" || ! -r "$VICECITYX_VK_SHADER_DIR/vc-world.frag.spv" ]]; then
            message "Reinstall the ViceCityX Vulkan shader catalog in ports/vicecityx/vulkan-shaders."
            exit 1
        fi
        export VICECITYX_VULKAN=1
        ;;
    gles)   export VICECITYX_VULKAN=0 ;;
    *)      message "VICECITYX_RENDERER must be vulkan or gles."; exit 2 ;;
esac

if command -v pm_platform_helper >/dev/null; then pm_platform_helper "$engine"; fi
if "$engine" "$@" >"$cache/last-run.log" 2>&1; then
    exit 0
else
    status=$?
    message "ViceCityX exited with an error. Log: $cache/last-run.log"
    exit "$status"
fi
