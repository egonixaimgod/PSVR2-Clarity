@echo off
setlocal
rem Egy gombnyomas: build szam +1, forditas, commit, push, GitHub Release. A munkat a source\kiadas.sh vegzi.
title PSVR2 Clarity - build es feltoltes
set "BASH="
for %%B in ("%ProgramFiles%\Git\bin\bash.exe" "%LOCALAPPDATA%\Programs\Git\bin\bash.exe" "%ProgramFiles(x86)%\Git\bin\bash.exe") do if not defined BASH if exist "%%~B" set "BASH=%%~B"
if not defined BASH (
  echo HIBA: nincs meg a Git for Windows.  https://git-scm.com/download/win
  set "KOD=1"
  goto :vege
)
set "SH=%~dp0source\kiadas.sh"
"%BASH%" "%SH:\=/%" %1
set "KOD=%errorlevel%"
if not "%KOD%"=="0" (
  echo.
  echo NEM SIKERULT. A hiba fentebb van.
)
:vege
if /i "%~1"=="/csendben" exit /b %KOD%
echo.
pause
exit /b %KOD%
