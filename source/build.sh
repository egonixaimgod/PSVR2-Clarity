#!/usr/bin/env bash
# Builds the program (its name is in src/common/name.hpp) (64-bit Windows) with MinGW-w64: build/ gets the program's files.
# On Windows: double-click BUILD.bat one folder up; it brings its own compiler.
set -euo pipefail
cd "$(dirname "$0")"
CXX=${CXX:-g++}; CC=${CC:-gcc}; WINDRES=${WINDRES:-windres}; OUT=build; OBJ=$OUT/obj
mkdir -p "$OBJ"
# the version: BUILD.bat gives the next one (VERZIO); without it, the last one built
N=${VERZIO:-$(tr -cd '0-9' < verzio.txt 2>/dev/null || true)}; N=$((10#${N:-0})); V=$(printf 'build %03d' "$N")
printf '#define APP_VERSION "%s"\n#define APP_VERSION_NO %d\n' "$V" "$N" > "$OBJ/verzio.h.uj"
if cmp -s "$OBJ/verzio.h.uj" "$OBJ/verzio.h"; then rm "$OBJ/verzio.h.uj"; else mv -f "$OBJ/verzio.h.uj" "$OBJ/verzio.h"; rm -f "$OBJ/src_common_app_version.cpp.o"; fi
name() { sed -n "s/^#define $1 \"\(.*\)\".*/\1/p" src/common/name.hpp; }
NAME=$(name APP_NAME); ID=$(name APP_ID); UPPER=$(name APP_ID_UPPER)
DEFS="-include src/common/name.hpp -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE"
CXXFLAGS="-std=c++20 -O2 -g0 ${WARN:--w} $DEFS -Ithird_party/include -Ithird_party/minhook/include -I$OBJ -ffunction-sections -fdata-sections"
CFLAGS="-O2 -Ithird_party/minhook/include -ffunction-sections -fdata-sections"
LDFLAGS="-static -static-libgcc -static-libstdc++ -Wl,--gc-sections -s"

obj() { echo "$OBJ/$(echo "$1" | tr '/' '_').o"; }
objs() { local o=(); for s in "$@"; do o+=("$(obj "$s")"); done; echo "${o[@]}"; }
compile() { # rebuilt when the source, or any of the project's headers, is newer than the object
  local src=$1 o; o=$(obj "$src")
  if [[ ! -f $o || $src -nt $o || -n "$(find src \( -name '*.hpp' -o -name '*.inc' -o -name '*.hlsl' \) -newer "$o" -print -quit)" ]]; then
    echo "  $src"
    case $src in *.c) $CC $CFLAGS -c "$src" -o "$o" ;; *) $CXX $CXXFLAGS -c "$src" -o "$o" ;; esac || { rm -f "$o"; return 1; }
  fi
}
JOBS=${JOBS:-10}; PIDS=()
spawn() { while (( $(jobs -rp | wc -l) >= JOBS )); do wait -n || true; done; "$@" & PIDS+=($!); }
join() { local rc=0; for p in "${PIDS[@]}"; do wait "$p" || rc=1; done; PIDS=(); [[ $rc == 0 ]] || { echo "BUILD FAILED" >&2; exit 1; }; }

COMMON="src/common/app_version.cpp src/common/layer_order.cpp src/common/ofxr_compat.cpp src/common/pvr_gaze.cpp src/common/settings.cpp src/common/hotkeys.cpp src/common/status.cpp src/common/log.cpp src/common/remote_env.cpp src/common/fps_meter.cpp"
BRIDGES="src/common/runtime_state.cpp src/bridge/game_vrs.cpp src/engine/formats.cpp src/bridge/bridge_d3d11.cpp src/bridge/bridge_d3d12.cpp src/bridge/bridge_vulkan.cpp src/bridge/bridge_gl.cpp"
ENGINE="src/engine/ngx.cpp src/engine/engine.cpp src/engine/engine_fg.cpp src/engine/engine_fx.cpp src/engine/engine_remote.cpp"
MH="third_party/minhook/src/buffer.c third_party/minhook/src/hook.c third_party/minhook/src/trampoline.c third_party/minhook/src/hde/hde64.c"
XR="src/openxr/xr_layer.cpp"
HOOK="src/hook/hook_main.cpp src/hook/openvr_hook.cpp src/hook/libovr_hook.cpp src/hook/vk_hook.cpp"
APP="src/app/control_app.cpp src/app/ui.cpp src/app/install_state.cpp src/app/dll_check.cpp src/app/game_watch.cpp src/app/trace.cpp src/app/update.cpp"

echo "== compile $V"
for s in $COMMON $BRIDGES $ENGINE $MH $XR $HOOK $APP src/vklayer/vk_layer.cpp src/host/engine_host.cpp; do spawn compile "$s"; done
join
$WINDRES -Isrc/app -I$OBJ src/app/app.rc -O coff -o $OBJ/app_res.o

echo "== shaders"
S=$OUT/obj/shaders.txt
SUM=$(cat src/engine/*shaders.hpp src/engine/shader_cache.hpp src/tools/make_shaders.cpp src/common/name.hpp | cksum)
if [[ ! -f $S || "$(cat "$S")" != "$SUM" ]]; then
  rm -rf $OUT/shaders "$OBJ/sh"; mkdir -p $OUT/shaders "$OBJ/sh"
  $CXX $CXXFLAGS -municode -o "$OBJ/make_shaders.exe" src/tools/make_shaders.cpp $LDFLAGS -lole32
  "$OBJ/make_shaders.exe" "$OBJ/sh"
  cp "$OBJ/sh/$ID/shadercache/"*.cso $OUT/shaders/
  echo "$SUM" > "$S"
fi

echo "== link"
SYS="-lshell32 -lole32 -luuid"
spawn $CXX -shared -o $OUT/${ID}_XR.dll $(objs $COMMON $BRIDGES $ENGINE $XR $MH) src/openxr/xr_layer.def $LDFLAGS $SYS
spawn $CXX -shared -o $OUT/${ID}_Hook.dll $(objs $COMMON $BRIDGES $ENGINE $HOOK $MH) src/hook/hook_injected.def $LDFLAGS $SYS
spawn $CXX -shared -o $OUT/${ID}_VkLayer.dll $(objs src/vklayer/vk_layer.cpp) src/vklayer/vk_layer.def $LDFLAGS
spawn $CXX -mwindows -municode -o $OUT/${ID}_Engine.exe $(objs $COMMON src/engine/formats.cpp $ENGINE src/host/engine_host.cpp) $LDFLAGS $SYS
mkdir -p $OUT/nomf; : > "$OBJ/empty.c"; $CC -c "$OBJ/empty.c" -o $OUT/nomf/default-manifest.o # (the program has its own manifest: not the compiler's too)
spawn $CXX -B$OUT/nomf/ -mwindows -municode -o $OUT/$ID.exe $(objs $COMMON $APP) $OBJ/app_res.o $LDFLAGS \
  -lgdiplus -lgdi32 -lcomdlg32 -lshlwapi -ladvapi32 -ldwmapi -lversion -lwinhttp -lbcrypt -lwintrust -lcrypt32 $SYS
join
json() { sed "s/@UPPER@/$UPPER/g; s/@ID@/$ID/g; s/@NAME@/$NAME/g" "$1" > "$2"; }
json src/openxr/xr_layer.json.in "$OUT/${ID}_XR.json"
json src/vklayer/vk_layer.json.in "$OUT/${ID}_VkLayer.json"
echo "== done $V"
