# a frissito reszei hibas csomagokkal (serult zip, mappabol kivezeto nev, zarolt fajl...): a friss build targykodjabol, a GitHub legujabb zipjevel
cd "$(dirname "$0")"; export PATH="$(cd .. && pwd)/tools/mingw64/bin:$PATH"; M=la/reszek; rm -rf $M; mkdir -p $M; cd ../source
O=(); for f in app_update app_dll_check app_install_state common_app_version common_layer_order common_ofxr_compat common_pvr_gaze common_settings common_hotkeys common_status common_log common_remote_env common_fps_meter; do O+=(build/obj/src_$f.cpp.o); done
g++ -std=c++20 -O1 -municode -static -s -include src/common/name.hpp -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE -Isrc ../teszt/src/frissites.cpp "${O[@]}" -o ../teszt/$M/frissites.exe -lversion -lwinhttp -lbcrypt -lwintrust -lcrypt32 -lshell32 -lole32 -luuid -ladvapi32 -lshlwapi || exit 1
cd ../teszt; N=$(gh release view -R egonixaimgod/PSVR2-Clarity --json tagName -q .tagName); gh release download "$N" -R egonixaimgod/PSVR2-Clarity -D $M || exit 1
export LOCALAPPDATA="$(cygpath -w "$PWD/$M")"; $M/frissites.exe "$LOCALAPPDATA\\m" "$LOCALAPPDATA\\PSVR2Clarity.zip" "$((10#${N#build-}))"
