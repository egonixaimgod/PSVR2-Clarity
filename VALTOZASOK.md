# Változások

A **Következő** alá kerül, ami a legutóbbi build óta változott. A feltöltő `.bat` ebből írja a release leírását, és ráteszi a build számát.

## Következő

## build 010 (2027-01-02)

- Játék felbontása szemenként: Eredeti, 2048, PSVR2 (3400, ennyi a SteamVR 100%-a PSVR2-n), 4096, 6144, 8192.
- RTX Super Resolution, a videó mérete: Játék, 2K, 4K, 6K, 8K, 10K.

## build 009 (2027-01-02)

- Az egér kézre vált, ha olyan helyen áll, amire rá lehet kattintani.
- A DLSS 5 kinézete oldalon a visszaállító gomb neve: **Vissza az alapra**.

## build 008 (2027-01-01)

- Frissítés a programból: induláskor megnézi, van-e a GitHubon újabb build, és megkérdezi, felrakja-e. Egy pipával kikapcsolható. Bal alul a **Frissítések keresése** gombbal bármikor megnézheted.
- Első indításkor parancsikont rak az asztalra. Ha már van, azt írja át, így a helyén marad.
- A bal felső logóra kattintva a Játék oldalra jutsz.

## build 007 (2027-01-01)

- Biztonsági javítás: a program már nem tölt be DLL-t a közös `C:\ProgramData` mappából, ahová a gép más felhasználója is írhat.

## build 005 (2027-01-01)

Az első build a GitHubon.

- DLSS 5, DLSS (DLAA, Quality, Balanced, Performance, Ultra Performance), Ray Reconstruction, RTX Super Resolution, frame generation (2x, 3x, 4x), szemkövetéses foveated rendering és Post-processing egy ablakból.
- A frame generation foveated mellett is az egész képre rámegy: az éles részen teljes felbontásban, körülötte kisebben.
- Javítva: foveated és frame generation együtt lefagyaszthatta vagy összeomlaszthatta a DirectX 11-es játékokat.
- Minden beállítás alatt ott van röviden, mit csinál.
- Részletes napló, hibakereséshez.
