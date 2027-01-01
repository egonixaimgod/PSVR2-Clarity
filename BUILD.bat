@echo off
setlocal
cd /d "%~dp0"
set "SRC=%~dp0source"
set "NEV="
set "ID="
for /f "tokens=2,*" %%A in ('%SystemRoot%\System32\findstr.exe /b /c:"#define APP_NAME " "%SRC%\src\common\name.hpp"') do set "NEV=%%~B"
for /f "tokens=2,*" %%A in ('%SystemRoot%\System32\findstr.exe /b /c:"#define APP_ID " "%SRC%\src\common\name.hpp"') do set "ID=%%~B"
if not defined ID (
  echo HIBA: nem talalom a program nevet: source\src\common\name.hpp
  goto :rossz
)
rem A build szama: minden sikeres forditas eggyel emeli (source\verzio.txt)
set "REGI=0"
if exist "%SRC%\verzio.txt" for /f "usebackq tokens=1" %%A in ("%SRC%\verzio.txt") do set "REGI=%%A"
set /a VERZIO=REGI+1
set "VSZ=build %VERZIO%"
if %VERZIO% lss 100 set "VSZ=build 0%VERZIO%"
if %VERZIO% lss 10 set "VSZ=build 00%VERZIO%"
title %NEV% - %VSZ%
set "CEL=%~dp0%ID%"
set "BASH="
for %%B in ("%ProgramFiles%\Git\bin\bash.exe" "%LOCALAPPDATA%\Programs\Git\bin\bash.exe" "%ProgramFiles(x86)%\Git\bin\bash.exe") do if not defined BASH if exist "%%~B" set "BASH=%%~B"
if not defined BASH (
  echo HIBA: nincs meg a Git for Windows, abbol kell a bash.  https://git-scm.com/download/win
  goto :rossz
)
if not exist "%~dp0tools\mingw64\bin\g++.exe" (
  echo HIBA: hianyzik a fordito: tools\mingw64
  goto :rossz
)
for %%P in (%ID%.exe %ID%_Engine.exe) do "%SystemRoot%\System32\tasklist.exe" /fi "imagename eq %%P" /nh 2>nul | "%SystemRoot%\System32\findstr.exe" /i /c:"%ID%" >nul && (
  echo Fut a %NEV%. Zard be az ablakat es a VR jatekot, utana inditsd ujra ezt a fajlt.
  goto :rossz
)
echo %NEV% %VSZ% forditasa... elsore kb. egy perc, utana gyorsabb.
echo.
set "PATH=%~dp0tools\mingw64\bin;%PATH%"
"%BASH%" "%SRC:\=/%/build.sh"
if errorlevel 1 goto :rossz

echo.
echo Masolas ide: %CEL%
for %%D in ("%CEL%" "%CEL%\layer" "%CEL%\hook" "%CEL%\engine" "%CEL%\shaders") do if not exist "%%~D" mkdir "%%~D"
call :tesz "build\%ID%.exe" "%CEL%" || goto :rossz
for %%F in (%ID%_XR.dll %ID%_XR.json %ID%_VkLayer.dll %ID%_VkLayer.json) do call :tesz "build\%%F" "%CEL%\layer" || goto :rossz
call :tesz "build\%ID%_Hook.dll" "%CEL%\hook" || goto :rossz
call :tesz "build\%ID%_Engine.exe" "%CEL%\engine" || goto :rossz
del /q "%CEL%\shaders\*.cso" >nul 2>nul
call :tesz "build\shaders\*.cso" "%CEL%\shaders" || goto :rossz
call :tesz "LICENSE" "%CEL%" || goto :rossz
call :tesz "THIRD_PARTY_NOTICES.md" "%CEL%" || goto :rossz
>"%SRC%\verzio.txt" echo %VERZIO%
echo.
echo KESZ: %NEV% %VSZ%. Inditas: %CEL%\%ID%.exe
if /i "%~1"=="/csendben" exit /b 0
echo.
pause
exit /b 0

:tesz
copy /y "%SRC%\%~1" "%~2\" >nul && exit /b 0
echo HIBA: nem tudtam felulirni: %~1  -  zard be a VR jatekot, es probald ujra.
exit /b 1

:rossz
echo.
echo NEM SIKERULT. A hiba fentebb van.
if /i "%~1"=="/csendben" exit /b 1
echo.
pause
exit /b 1
