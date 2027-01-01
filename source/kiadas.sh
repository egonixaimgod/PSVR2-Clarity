#!/usr/bin/env bash
# Egy gombnyomas: build szam +1, forditas, commit, push, GitHub Release. A rebuild_..._pushal.bat inditja.
# Ami elakadhat (bejelentkezes, internet, tiltott fajl, ujabb valtozat a GitHubon), azt a forditas ELOTT nezi meg, igy nem vesz el
# build szam. Ha a feltoltes megszakadt, a kovetkezo inditas ugyanazt a buildet fejezi be.
# A vegen visszaolvassa a GitHubrol, hogy tenyleg az van-e fent, ami itt elkeszult.
set -euo pipefail
cd "$(dirname "$0")/.."
CSEND=${1:-}
nev() { sed -n "s/^#define $1 \"\(.*\)\".*/\1/p" source/src/common/name.hpp; }
ID=$(nev APP_ID); NEV=$(nev APP_NAME); ZIP=source/build/kiadas/$ID.zip; VALT=VALTOZASOK.md
hiba() { echo; echo "HIBA: $*"; exit 1; }
szam() { N=$(tr -cd '0-9' < source/verzio.txt); V=$(printf 'build %03d' "$((10#$N))"); TAG=${V/ /-}; }
fut() { tasklist //fi "imagename eq $1" //nh 2>/dev/null | grep -qi "^$1"; }
# a kiadashoz feltoltott zip ellenorzo osszege a GitHub szerint (ures, ha nincs fent)
fent() { gh release view "$TAG" --json assets -q ".assets[]|select(.name==\"$ID.zip\")|.digest" 2>/dev/null || true; }

echo "[1/5] Ellenorzes"
command -v git >/dev/null || hiba "nincs meg a git.  https://git-scm.com/download/win"
command -v gh >/dev/null || hiba "nincs meg a GitHub CLI.  winget install GitHub.cli   utana: gh auth login"
[[ -d .git ]] || hiba "ez a mappa meg nincs osszekotve a GitHubbal."
git remote get-url origin >/dev/null 2>&1 || hiba "nincs megadva, melyik GitHub projektbe menjen: git remote add origin ..."
AG=$(git symbolic-ref -q --short HEAD) || hiba "a git most nem egy agon all. git switch main"
gh auth status >/dev/null 2>&1 || hiba "nem vagy bejelentkezve a GitHubra (vagy nincs internet). gh auth login"
git fetch -q origin || hiba "nem erem el a GitHubot. Van internet?"
if git rev-parse -q --verify "origin/$AG" >/dev/null && ! git merge-base --is-ancestor "origin/$AG" HEAD; then
  hiba "a GitHubon ujabb valtozat van, mint itt. Elobb: git pull"
fi
# Ami nem kerulhet fel: az NVIDIA fajljai es a GitHub 100 MB-os hataranal nagyobbak
while IFS= read -r -d '' f; do
  [[ -f $f ]] || continue
  [[ ! ${f,,} =~ nvngx_.*\.dll$ ]] || hiba "NVIDIA DLL kerulne a feltoltesbe: $f  (nezd meg a .gitignore fajlt)"
  (( $(stat -c %s "$f") < 95000000 )) || hiba "tul nagy a GitHubnak: $f"
done < <(git ls-files -z -co --exclude-standard)

szam
if [[ $(git log -1 --format=%s 2>/dev/null) == "$V" && -z $(git status --porcelain) && -z $(fent) ]] && grep -qa "$V" "$ID/layer/${ID}_XR.dll"; then
  echo "A $V elkeszult, de a feltoltese felbemaradt. Azt fejezem be."
else
  if fut "$ID.exe"; then
    [[ $CSEND != /csendben ]] || hiba "nyitva van a $NEV. Zard be."
    read -rp "Nyitva van a $NEV. Bezarjam? [i/n] " v
    [[ $v == [iI]* ]] || hiba "zard be, es inditsd ujra ezt a fajlt."
    taskkill //im "$ID.exe" >/dev/null 2>&1 || true # (mint az ablak X gombja, nem eroszakkal)
    for _ in {1..20}; do fut "$ID.exe" || break; sleep .5; done
  fi
  echo; echo "[2/5] Build szam +1, forditas"
  cmd //c ".\\BUILD.bat /csendben" < /dev/null || exit 1
  szam
  grep -qa "$V" "$ID/layer/${ID}_XR.dll" || hiba "a kesz programban nem a $V van."
  # a valtozaslista "Kovetkezo" resze megkapja ezt a build szamot
  if [[ -f $VALT ]] && awk '/^## /{k=/^## Következő/} k&&!/^## /&&NF{van=1} END{exit !van}' "$VALT"; then
    awk -v uj="## $V ($(date +%F))" '/^## Következő/{print; print ""; print uj; next} {print}' "$VALT" > "$VALT.uj" && mv "$VALT.uj" "$VALT"
  fi
  echo; echo "[3/5] Commit: $V"
  git add -A
  git --no-pager diff --cached --stat | tail -12
  git commit -q -m "$V"
fi

echo; echo "[4/5] Push"
git push -q -u origin "HEAD:$AG" || hiba "a push nem sikerult. Inditsd ujra ezt a fajlt, onnan folytatja."
SHA=$(git rev-parse HEAD)
[[ $(git ls-remote origin "refs/heads/$AG" | cut -f1) == "$SHA" ]] || hiba "a GitHubon nem ez a valtozat van."

echo; echo "[5/5] Release: $TAG"
mkdir -p "$(dirname "$ZIP")"; rm -f "$ZIP"
# (a program frissitoje ezt a cimket es ezt a fajlnevet keresi: src/app/update.cpp)
# csak a sajat fajlok: az NVIDIA DLL-jeit mindenki a program DLL-ek oldalan tolti le
"$SYSTEMROOT/System32/tar.exe" --exclude "*.regi*" -a -cf "$ZIP" "$ID/$ID.exe" "$ID/LICENSE" "$ID/THIRD_PARTY_NOTICES.md" "$ID/layer" "$ID/hook" "$ID/engine" "$ID/shaders"
OSSZEG=sha256:$(sha256sum "$ZIP" | cut -d' ' -f1)
LEIR=source/build/kiadas/leiras.md
{
  [[ -f $VALT ]] && awk -v v="## $V" 'index($0,v)==1{k=1; print "### Mi változott"; next} /^## /{k=0} k' "$VALT"
  echo; echo "### Telepítés"
  echo "1. Töltsd le a **$ID.zip** fájlt, és csomagold ki egy mappába. Frissítésnél a régire rá, a beállításaid megmaradnak."
  echo "2. Indítsd el a \`$ID.exe\` fájlt."
  echo "3. Első alkalommal: **DLL-ek** oldal, **Hiányzók letöltése**. Az NVIDIA fájljai nincsenek a zipben."
} > "$LEIR"
if gh release view "$TAG" >/dev/null 2>&1; then
  gh release upload "$TAG" "$ZIP" --clobber || hiba "a release feltoltese nem sikerult. Inditsd ujra, onnan folytatja."
else
  gh release create "$TAG" "$ZIP" --title "$NEV $V" --notes-file "$LEIR" --target "$SHA" --latest || hiba "a release nem jott letre. Inditsd ujra, onnan folytatja."
fi
for _ in {1..5}; do [[ $(fent) == "$OSSZEG" ]] && break; sleep 2; done
[[ $(fent) == "$OSSZEG" ]] || hiba "a GitHubon levo zip nem egyezik az itt elkeszulttel."
echo
echo "KESZ: $NEV $V fent van a GitHubon, a release is."
gh release view "$TAG" --json url -q .url
