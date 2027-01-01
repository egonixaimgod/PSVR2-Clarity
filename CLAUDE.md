# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

PSVR2 Clarity: DLSS 5, DLSS / DLAA, Ray Reconstruction, RTX Super Resolution, frame generation és szemkövetéses foveated rendering bármelyik 64 bites VR programban (OpenXR, SteamVR, Oculus; DirectX 11 / 12, Vulkan, OpenGL). A Neural Rendering VR 4.7.6 forkja, GPL-3.0. C++20, MinGW-w64, csak Windows.

## Alapszabályok

Ezeket a program gazdája kérte, nem vezethetők le a kódból, és minden változtatásra érvényesek.

- **Ami az ablakban be van állítva, pontosan az történik.** Nincs rejtett korlát, fps-cél vagy magától állítódó érték. Ha túl sok a gépnek, a felhasználó vesz vissza belőle, nem a program.
- **Univerzális.** Többen használják, többféle géppel és játékkal. Nem egy gépre vagy egy játékra hangoljuk.
- **Nyitott ablak nélkül semmi nem fut**: nincs autostart, szolgáltatás, ottmaradó réteg. Nyitott ablaknál sem történik semmi, amíg egy kapcsoló nincs bekapcsolva, és minden indulás kikapcsolva kezdődik. Kivétel, a gazdája kérésére: induláskor megnézi, van-e újabb build (kikapcsolható), és az első indításkor parancsikont rak az asztalra.
- **Két nagy kapcsoló, egyszerre csak az egyik**: DLSS 5 / Without DLSS 5. Ha egyik sincs bekapcsolva, csak a Post-processing működhet, a saját kapcsolójával.
- **Foveated**: a kiválasztott rész mindig teljes felbontású, a többi a második csúszka szerinti. A DLSS 5, a DLSS és a frame generation az egész képre rámegy; a Ray Reconstruction és a Super Resolution csak az éles részen fut. Ez szándékos.
- **Felület**: rövid, hétköznapi magyar szövegek, minden beállítás alatt egy kis magyarázattal; chess.com-szerű sötét kinézet. VR-ban megjelenő panel nincs, és ne is legyen.
- A build száma (`build 004`) csak az ablakon belül, a naplókban és a fájl tulajdonságainál látszik. Ablakcímben, tálcán, parancsikonon nem.
- A PSVR2 Toolkit telepítő és Eltávolítás gombja maradjon meg. A DeoVR külön támogatása szándékosan kikerült.

## Fordítás

A kész programot mindig a `BUILD.bat` készíti: eggyel emeli a számot (`source\verzio.txt`), és a `PSVR2Clarity\` mappába másol. Nyitott programablaknál megáll.

```bash
cmd //c ".\\BUILD.bat /csendben" < /dev/null      # kész program, a szám +1 (Git Bashból)
```

Fejlesztés közben, a szám emelése nélkül, a tesztekhez:

```bash
cd source && export PATH="$PWD/../tools/mingw64/bin:$PATH" && bash build.sh
cd ../teszt && bash telep.sh                       # a friss build ide kerül: teszt/app
```

- `rebuild_verzioszam_novelessel_es_github_pushal.bat` (`source/kiadas.sh`): `BUILD.bat`, commit, push és GitHub Release, egy gombnyomásra. Csak akkor futtasd, ha a felhasználó kéri. Ami elakadhat, azt a fordítás előtt nézi meg; a félbemaradt feltöltést a következő indítás befejezi.
- Ami a felhasználónak is számít, azt írd a `VALTOZASOK.md` **Következő** része alá, röviden, magyarul. Ebből lesz a release leírása.
- Bármelyik `.hpp` módosítása mindent újrafordít (kb. 40 s). A `build.sh` a shadereket is lefordítja (`make_shaders.cpp`), és a program mellé teszi.
- A fordító (WinLibs MinGW-w64 UCRT, `tools\mingw64`) és a kész program (`PSVR2Clarity\`, benne az NVIDIA `nvngx_*.dll` fájljaival) nincs a repóban. A kész program a Releases oldalra megy, az NVIDIA fájljai nélkül. Azokat a program DLL-ek oldala tölti le, soha ne kerüljenek se a repóba, se a zipbe.
- A program nevét egyedül a `source\src\common\name.hpp` tartalmazza.

## Tesztek

A `teszt\` mappában vannak (Python, `numpy`, `pillow`), headset nélkül futnak, de RTX kártya kell hozzájuk. Nincs összesítő: minden script külön fut, és a parancssorban kapja, melyik esetet nézze. Az esetek neve a script elején lévő szótárban van.

```bash
cd teszt
python matrix.py a1                 # egy eset: az történik-e, ami be van állítva (a*: DLSS 5 nélkül, b*: DLSS 5-tel)
python katt.py                      # az ablak minden gombja
python kez.py                       # az egérmutató: kéz, ahol kattintani lehet (terkep post: képre rajzolva)
python elo.py ketto                 # átkapcsolások játék közben; fgfov: foveated állítgatása frame generation mellett
python ovr.py dlss5                 # SteamVR-es játék (fg, post, vrs25, ...)
python kinez.py                     # az ablak képei a README-hez (kepek/)
python frissites.py                 # frissítés a valódi GitHubról; előtte: VERZIO=1 bash build.sh, telep.sh
bash frissites.sh                   # a frissítő hibás csomagokkal
python szem.py                      # szemkövetés hamis Toolkit-szerverrel
python fgteszt.py x2 nehez4         # a frame generation egyenletessége
python fgkep.py fix50 gyors         # a készített köztes kép összevetése az igazival
MIND=1 MOZOG=1 FG=2 python verseny.py 2   # minden egyszerre, ugráló tekintettel (összeomlás-vadászat)
```

- A játékot egy helyettesítő program játssza (`src/playa.cpp` -> `playa/PlayaVR.exe`, fordítása: `ford.sh`), ami az OpenXR futtatókörnyezetet is utánozza. A kapcsolói környezeti változók (`MP` hossz, `KOTES`, `VRAM`, ...).
- Minden teszt saját `LOCALAPPDATA`-t kap (`teszt/la/<név>`), ott van a naplója is, és saját „asztalt" (`NVR_TEST_DESKTOP`), hogy a parancsikon ne az igazira kerüljön. **Kivétel a `vegso.py`**: az a kész programot futtatja a felhasználó valódi beállításaival, és a végén visszaírja őket.
- Időt mérő tesztet egyedül futtass, fordítás közben soha. Előtte nézd meg, nem fut-e a felhasználó programja vagy VR játéka.
- Ha az ablak elrendezése változik, a `katt.py` és a `vegso.py` koordinátái is változnak (96 DPI-s, görgetés nélküli helyek).
- Ha egy teszt fél percig „áll", valószínűleg shadert fordít: `telep.sh` nélkül hiányzik a gyorsítótára.
- A `telep.sh` után a `teszt/app`, `la`, `shadercache` és a `kep` képei újra elkészülnek, törölhetők (a két `.jpg` nem).

## Felépítés

**Az út a játéktól a headsetig:** belépési pont -> `bridge` -> `EngineApi::Plan/Submit` -> `bridge` vissza a játék képébe.

- **Ablak** (`src/app`, `PSVR2Clarity.exe`): az egyetlen program, amit a felhasználó indít. A nyitott ablak jele a `Local\PSVR2Clarity.ControlPanel` mutex. Amíg nyitva van, regisztrálja az OpenXR és a Vulkan réteget a HKCU-ba, bezáráskor leveszi. A `game_watch.cpp` egy szála tölti be a hook DLL-t a SteamVR-es és Oculusos játékokba (csalásvédelem mellett soha). A felület immediate-mode, GDI+-szal (`ui.cpp`).
- **Frissítő** (`src/app/update.cpp`): a GitHub legújabb release-ét nézi (`build-00N` címke, `PSVR2Clarity.zip`), ezeket a `source/kiadas.sh` készíti, a kettőnek egyeznie kell. Az SHA-256 ellenőrzés után a futó program fájljait átnevezi (`*.regi`), az újakat a helyükre teszi, és újraindul. Ha bármelyik elakad, mindet visszarakja. A `.regi` fájlokat a következő indulás törli.
- **Belépési pontok**: `openxr/xr_layer.cpp` (OpenXR API réteg), `hook/openvr_hook.cpp` és `hook/libovr_hook.cpp` (befecskendezett hook). Mindháromnak saját frame generation presentere van, ezért egy ottani változtatást általában mindhárom helyen el kell végezni.
- **Kapu** (`common/runtime_state.cpp`, `Runtime::Gate`): a játékban futó részek itt tudják meg, nyitva van-e az ablak, és melyik kapcsoló él. Zárt ablaknál minden kikapcsolt állapotú beállítást kap. Új funkciót ide is be kell kötni, hogy kikapcsolva tényleg ne fusson.
- **Bridge** (`src/bridge`): egy szem képét viszi a játék API-jából a motorba és vissza, megosztott D3D12 textúrákkal. A `game_vrs.cpp` a játék saját rajzolását is foveálja (VRS).
- **Motor** (`src/engine`): saját D3D12 eszközön fut, kártyánként egy. Az `engine.cpp` a DLSS 5 / DLSS / RR / VSR lánc, az `engine_fg.cpp` a frame generation, az `engine_fx.cpp` az utóeffektek, az `ngx.cpp` tölti be közvetlenül az NVIDIA DLL-jeit. Az `.inc` fájlok a megfelelő `.cpp` végére vannak behúzva.
- **Külön motorfolyamat** (`host/engine_host.cpp`, `engine_remote.cpp`, `ipc.hpp`): ha a játék maga is NGX-et vagy Streamline-t használ, a motor a `PSVR2Clarity_Engine.exe`-ben fut. Mindennek, ami az `EyeInput`-on átmegy, itt is működnie kell.
- **Beállítások**: `%LOCALAPPDATA%\PSVR2Clarity\config.ini`. Az ablak írja, a játékok 500 ms-onként olvassák. Új beállítás helye: `settings.hpp`, `settings.cpp` (olvasás, írás, tartomány), `control_app.cpp`.
- **Állapot visszafelé**: megosztott memória (`common/status.hpp`), ebből írja ki az ablak, mi fut.

**Frame generation foveateddel** (`engine_fg.cpp`): a DLSS Gen szemenként kétszer fut, egyszer az egész szemre a külső felbontáson, egyszer egy teljes felbontású kivágásra az éles rész körül. A kivágás követi a tekintetet és a fejfordítást. Ha nagyot ugrott, a régebbi képkocka az új helyről kivágva még egyszer bekerül a hálózatba. A két képet az `FgDgOut` shader rakja össze.

## Buktatók

- A játék D3D11 immediate contextjén az NVAPI hívások nem veszik fel a Direct3D zárját, közben a presenter szála is használja. Ezért a `game_vrs.cpp` a `ContextLock`-ot veszi fel először; enélkül a játék lefagy vagy az NVIDIA driverében omlik össze.
- Az `EyeInput` és az `ipc::Block` mérete rögzített (`static_assert` az `ipc.hpp`-ban). Ha az elrendezésük változik, `kVersion` is. A `status.hpp` változásakor a `kStatusVersion` és a megosztott blokk neve (`.Status3`) is.
- A shaderek a `*_shaders.hpp` fájlokban szövegként vannak, 60 DWORD root konstanssal, aminek egyeznie kell a C++ struktúrával. A közös fej módosítása minden shader gyorsítótár-nevét megváltoztatja.
- Az `fx_shaders.hpp` fejléce szerint generált, de a generátor nincs a repóban: közvetlenül azt kell szerkeszteni.
- Az eredetiből maradt megjegyzések olyan részeket is említenek, amik itt már nincsenek: Agent program, VR panel, 32 bites változat, telepítő.
- Hibakeresés a naplóból: `%LOCALAPPDATA%\PSVR2Clarity\logs`. `app-...` az ablaké, `openxr-...` / `hook-...` a játéké, 5 másodpercenként egy `status:` sorral (fps, akadás, mi futott, mekkora képen, GPU-idő). A régi futások a `logs\regi` mappában vannak.
