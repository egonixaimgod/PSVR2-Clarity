# a PLAY'A-helyettes forditasa
cd "$(dirname "$0")"; export PATH="$(cd .. && pwd)/tools/mingw64/bin:$PATH"; I=../source; g++ -std=c++20 -O2 -municode -static -s -DNOMINMAX -DUNICODE -D_UNICODE -I$I/third_party/include -I$I/src src/playa.cpp -o playa/PlayaVR.exe -ld3d11 -ldxgi -ldxguid -luuid -lole32 -lwinmm -ld3dcompiler_47 2>&1 | grep -i "error" | head
