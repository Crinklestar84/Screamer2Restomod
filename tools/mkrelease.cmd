@echo off
rem mkrelease.cmd: the player's download, after tools\mkkit.cmd. Run from the repository root.
rem   dist\Screamer2Restomod-<version>\Screamer2Restomod.exe   the program to double-click
rem   dist\Screamer2Restomod-<version>\files\                 the kit (installer, ready-built game program, art)
rem   dist\Screamer2Restomod-<version>\LICENSE, THIRD_PARTY.md, licenses\, LISEZMOI-README.txt
rem   dist\Screamer2Restomod-<version>.zip
rem No CD content in it: the game files come from the player's own CDs.
setlocal
cd /d "%~dp0.."
set /p VER=<VERSION
findstr /c:"\"%VER%\"" tools\version.h >nul || ( echo VERSION and tools\version.h differ & exit /b 1 )
if not exist kit\s2install.exe ( echo run tools\mkkit.cmd first & exit /b 1 )
set "D=dist\Screamer2Restomod-%VER%"
if exist "%D%" rmdir /s /q "%D%"
mkdir "%D%\files" "%D%\licenses"
xcopy /e /q /y kit "%D%\files\" >nul
move /y "%D%\files\Screamer2Restomod.exe" "%D%\" >nul
del /q "%D%\files\LICENSE" "%D%\files\THIRD_PARTY.md"
copy /y LICENSE "%D%" >nul
copy /y THIRD_PARTY.md "%D%" >nul
copy /y licenses\*.txt "%D%\licenses" >nul
copy /y tools\LISEZMOI-README.txt "%D%" >nul
tar -a -c -f "dist\Screamer2Restomod-%VER%.zip" -C dist "Screamer2Restomod-%VER%" || exit /b 1
echo OK: dist\Screamer2Restomod-%VER%.zip
