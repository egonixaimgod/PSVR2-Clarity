# Változások

A **Következő** alá kerül, ami a legutóbbi build óta változott. A feltöltő `.bat` ebből írja a release leírását, és ráteszi a build számát.

## Következő

## build 007 (2027-01-01)

- Biztonsági javítás: a program már nem tölt be DLL-t a közös `C:\ProgramData` mappából, ahová a gép más felhasználója is írhat.

## build 005 (2027-01-01)

Az első build a GitHubon.

- DLSS 5, DLSS (DLAA, Quality, Balanced, Performance, Ultra Performance), Ray Reconstruction, RTX Super Resolution, frame generation (2x, 3x, 4x), szemkövetéses foveated rendering és Post-processing egy ablakból.
- A frame generation foveated mellett is az egész képre rámegy: az éles részen teljes felbontásban, körülötte kisebben.
- Javítva: foveated és frame generation együtt lefagyaszthatta vagy összeomlaszthatta a DirectX 11-es játékokat.
- Minden beállítás alatt ott van röviden, mit csinál.
- Részletes napló, hibakereséshez.
