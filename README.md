# PSVR2 Clarity

**DLSS 5, DLSS, Ray Reconstruction, RTX Super Resolution, frame generation és szemkövetéses foveated rendering szinte bármelyik PC-s VR játékban, egyetlen ablakból.**

A játéknak nem kell támogatnia: a program a kész képet javítja, mielőtt a headsetbe kerül. Videólejátszókban is működik. PlayStation VR2-höz készült, de más headsettel is megy, amit a SteamVR, az OpenXR vagy az Oculus program kezel.

### [⬇ Letöltés: PSVR2Clarity.zip](https://github.com/egonixaimgod/PSVR2-Clarity/releases/latest/download/PSVR2Clarity.zip) · [Mi változott?](VALTOZASOK.md)

![A program ablaka](kepek/jatek.png)

## Mit tud

| | Mire jó | Milyen kártya kell |
|---|---|---|
| **DLSS 5** | Újrarajzolja a fényeket, a felületeket, a bőrt és a hajat, élethűbb lesz a kép | RTX 50 (20, 30 és 40 külön kapcsolóval, garancia nélkül) |
| **DLSS / DLAA** | Kisimítja a recés éleket, megszünteti a vibrálást | bármelyik RTX |
| **Ray Reconstruction** | A DLSS okosabb hálózata: több finom részlet | bármelyik RTX |
| **RTX Super Resolution** | Videókhoz: eltünteti a tömörítés hibáit, élesebbre rajzolja | bármelyik RTX |
| **Frame generation** | Köztes képeket rajzol, simább lesz a mozgás (2x, 3x, 4x) | DLSS-szel RTX 40 (2x) és RTX 50 (4x-ig), máson FSR |
| **Foveated rendering** | Ott teljes a felbontás, ahová nézel, a kép szélén kisebb. Ettől lesz minden más gyorsabb | bármelyik RTX |
| **Post-processing** | Élesség, részletek, kontraszt, színek | bármelyik RTX |

Működik OpenXR-es, SteamVR-es és Oculusos játékokkal, DirectX 11, DirectX 12 és Vulkan alatt. Minden beállítás alatt ott van az ablakban, hogy mit csinál.

## Telepítés

1. Töltsd le a zipet, és csomagold ki egy mappába.
2. Indítsd el a `PSVR2Clarity.exe` fájlt. Nincs digitálisan aláírva, ezért a Windows elsőre figyelmeztethet: **További információ**, majd **Futtatás mindenképpen**.
3. Nyisd meg a **DLL-ek** oldalt, és nyomd meg a **Hiányzók letöltése** gombot. Az NVIDIA fájljait nem szabad mellékelni, ezért a program magától az NVIDIA-tól tölti le őket.
4. **A DLSS 5 fájlja külön eset:** azt egy olyan játékból veszi át, amelyik már a gépeden van, és benne van a DLSS 5. Erre való a **Keresés a gépen** gomb. Enélkül is minden más működik.

Az első indításkor a program parancsikont rak az asztalra.

**Frissítés:** induláskor a program megnézi, van-e újabb build, és megkérdezi, felrakja-e. Ha a **Ne jelenjen meg többé** pipát bejelölöd, magától nem kérdez, de bal alul a **Frissítések keresése** gombbal bármikor megnézheted. A beállításaid megmaradnak.

## Használat

1. Fent kapcsold be az egyiket: **DLSS 5** vagy **Without DLSS 5**.
2. Válaszd ki lent, mit szeretnél.
3. Indítsd el a VR játékot, és **hagyd nyitva az ablakot**.

A legtöbb beállítás játék közben is azonnal átvált. A **Ctrl+F9** ki- és bekapcsolja az egészet, így könnyű összehasonlítani.

Ha bezárod az ablakot, semmi nem fut tovább, és a Windowszal sem indul el semmi.

### Szemkövetés PSVR2-vel

![Foveated rendering](kepek/foveated.png)

A PSVR2 szemkövetéséhez a [PSVR2 Toolkit](https://github.com/BnuuySolutions/PSVR2Toolkit) kell. A **DLL-ek** oldalon egy gombbal felrakható és levehető. A headset driverfájlját cseréli le, a Sony eredetijét megtartja mellette. Utána a Foveated rendering alatt válaszd az **Ahová nézek** gombot. Szemkövetés nélkül a kép közepe lesz éles.

## Mire számíts

Mérés RTX 5070-nel, szemenként 4096 x 4176 képponton, Ray Reconstructionnel, 55%-os éles résszel és 50%-os külső felbontással, egy próbaprogramban:

| DLSS | Without DLSS 5 | DLSS 5 |
|---|---|---|
| DLAA | 22 fps | 14 fps |
| Quality | 31 fps | 23 fps |
| Balanced | 35 fps | 26 fps |
| Performance | 38 fps | 30 fps |
| Ultra Performance | 45 fps | 36 fps |

**Nincs rejtett korlát.** A program azt csinálja, amit beállítasz, akkor is, ha a géped nem bírja. Ha lassú, ebben a sorrendben érdemes visszavenni:

1. Foveated rendering: kisebb éles rész, kisebb külső felbontás.
2. DLSS: Quality vagy lejjebb.
3. Játék felbontása szemenként: kisebb szám.
4. DLSS 5: csak minden második képkockán fusson.

A frame generation sok videómemóriát kér, 4096-os szemenkénti felbontásnál nagyjából 2,5-4 GB-ot.

## Ha valami nem megy

| Gond | Megoldás |
|---|---|
| A játékban semmi nem változik | Előbb az ablak legyen nyitva és a kapcsoló bekapcsolva, utána indítsd a játékot |
| A felbontás nem változik | A játék csak induláskor kérdezi meg, indítsd újra |
| Van a játékban saját DLSS | Ott kapcsold ki, és használd ezt |
| Csalásvédelemmel futó játék | Oda szándékosan nem lép be |
| 32 bites vagy rendszergazdaként indított játék | Ezeket nem támogatja |
| A headset nem indul a PSVR2 Toolkit óta | DLL-ek oldal, **Eltávolítás**: visszakerül a Sony eredeti fájlja |

Ha hibát jelentesz, csatold a naplót: a **Napló** gomb nyitja meg a mappát. Az `app-...` az ablaké, az `openxr-...` és a `hook-...` a játéké. A program magától csak annyit csinál a neten, hogy induláskor megkérdezi a GitHubot, van-e újabb build. Rólad vagy a gépedről nem küld adatot.

## Fordítás

Kell hozzá a [Git for Windows](https://git-scm.com/download/win) és a [WinLibs](https://winlibs.com) MinGW-w64 fordítója (GCC 16, UCRT, 64 bit) a `tools\mingw64` mappában, hogy a `tools\mingw64\bin\g++.exe` meglegyen.

- **`BUILD.bat`**: lefordítja a programot a `PSVR2Clarity` mappába, és eggyel emeli a build számát.
- **`rebuild_verzioszam_novelessel_es_github_pushal.bat`**: ugyanez, és utána commit, push és GitHub Release. Ehhez a [GitHub CLI](https://cli.github.com) is kell. Ha félbeszakad, a következő indítás befejezi.

A felépítés, a tesztek és a szabályok a [CLAUDE.md](CLAUDE.md) fájlban vannak.

## Köszönet és licenc

Nem hivatalos fork: az alapja a [**Neural Rendering VR 4.7.6**](https://github.com/BerZerker96/Neural-VR) (BerZerker96), az érdem nagy része az ő szerzőié. A frame generation módszere az [OFXR-Bridge](https://github.com/tig3rmast3r/OFXR-Bridge) munkája. A teljes lista: [THIRD_PARTY_NOTICES.md](source/THIRD_PARTY_NOTICES.md).

Licenc: [GPL-3.0](LICENSE). Nincs kapcsolatban az NVIDIA-val, a Sonyval és a Valve-val. Az NVIDIA DLL-jeire az NVIDIA saját licence érvényes.
