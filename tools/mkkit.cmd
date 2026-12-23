@echo off
rem mkkit.cmd: makes the installer kit (kit\) for players: everything s2install needs except the game.
rem   kit\Screamer2Restomod.exe                 the player's program (choose the CD, install, play)
rem   kit\s2install.exe                        the installer
rem   kit\S2Restomod.exe                       the game program, ready-built: src\ with the converted code of the 3Dfx update
rem   kit\art\                                  the bonus tracks' signs and team emblems, drawn here (tools\art)
rem   kit\hd\                                   Real-ESRGAN for the HD cars, if REALESRGAN_DIR names its folder (portable Windows release)
rem   kit\default_ini.txt, default_sky.txt      default settings
rem Needs LLVM for Windows and the Windows SDK (dxc), like build.cmd. Run from the repository root.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
if exist "%ProgramFiles%\LLVM\bin\lld-link.exe" set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
for /f "delims=" %%i in ('clang -print-resource-dir') do set "RES=%%i"
if exist kit rmdir /s /q kit
mkdir kit build_kit 2>nul

echo   programs, runtime, shaders, art
set "PSA=powershell -NoProfile -ExecutionPolicy Bypass -File"
set "W=-Wno-everything -Wpointer-to-int-cast -Wint-to-pointer-cast -Wint-conversion"
set "L=build_kit\jobs.txt"
set "OBJS="
type nul >%L%
rem the longest first
for %%n in (phys_c rc_gen1 rc_gen2 rc_gen3 rc_gen4 rc_gen5 rc_gen6 rc_gen7 rc_gen8 nrcam) do call :cc %%n
for %%f in (src\*.c) do (
  set "n=%%~nf"
  if /I not "!n!"=="render_d3d12" if /I not "!n!"=="phys_c" if /I not "!n!"=="nrcam" ( echo !n!| findstr /r "^rc_gen[1-8]$" >nul || call :cc !n! )
)
>>%L% echo clang -O2 -D_CRT_SECURE_NO_WARNINGS tools\s2install.c -o kit\s2install.exe -lgdiplus
>>%L% echo clang -O2 -D_CRT_SECURE_NO_WARNINGS tools\s2launcher.c -o kit\Screamer2Restomod.exe -luser32 -lgdi32 -lcomdlg32 -lshell32 -lcomctl32 -ladvapi32 -lole32 -Wl,/subsystem:windows -Wl,/entry:wWinMainCRTStartup -Wl,/manifest:embed "-Wl,/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'"
set "DXC="
for /d %%d in ("%ProgramFiles(x86)%\Windows Kits\10\bin\10.*") do if exist "%%d\x64\dxc.exe" set "DXC=%%d\x64\dxc.exe"
if not defined DXC ( echo dxc.exe not found: install the Windows SDK & exit /b 1 )
for %%s in ("vs_6_0 VSMain vs_game" "ps_6_0 PSMain ps_game" "vs_6_0 VSBlit vs_blit" "ps_6_0 PSBlit ps_blit" "vs_6_0 VSOverlay vs_overlay" "ps_6_0 PSOverlay ps_overlay" "cs_6_5 CSDebug cs_rtdebug" "cs_6_5 CSReflect cs_rtrefl" "cs_6_5 CSGi cs_rtgi") do (
  for /f "tokens=1-3" %%a in (%%s) do >>%L% echo "!DXC!" -nologo -T %%a -E %%b -O3 -Vn %%c -Fh build_kit\d3d12_%%c.h src\d3d12_shaders.hlsl ^>nul
)
mkdir kit\art\s1_tracks kit\art\sr_tracks 2>nul
>>%L% echo %PSA% tools\art\cards.ps1 -Set S1 -Out kit\art\s1_tracks ^>nul
>>%L% echo %PSA% tools\art\cards.ps1 -Set SR -Out kit\art\sr_tracks ^>nul
>>%L% echo %PSA% tools\art\cards.ps1 -Set S1 -Plates -Out kit\art\s1_tracks ^>nul
>>%L% echo %PSA% tools\art\cards.ps1 -Set SR -Plates -Out kit\art\sr_tracks ^>nul
>>%L% echo %PSA% tools\art\team_logo.ps1 -Out kit\art\sr_tracks ^>nul
>>%L% echo %PSA% tools\art\car_names.ps1 -Out kit\art\sr_tracks ^>nul
%PSA% tools\par.ps1 %L% || exit /b 1
if not exist kit\art\sr_tracks\car_name_4.bmp ( echo the art was not drawn & exit /b 1 )
clang --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-stack-protector -mno-stack-arg-probe -Wno-microsoft-anon-tag -D_CRT_SECURE_NO_WARNINGS -Ibuild_kit -c src\render_d3d12.c -o build_kit\render_d3d12.o || exit /b 1
>build_kit\objs.rsp ( for %%o in (%OBJS% build_kit\render_d3d12.o win\defs64\*.lib) do echo %%o)
lld-link /nologo /out:kit\S2Restomod.exe /entry:s2_start /subsystem:windows /nodefaultlib /machine:x64 /dynamicbase:no /highentropyva:no /stack:0x4000000,0x4000000 @build_kit\objs.rsp || exit /b 1

copy /y tools\default_*.txt kit >nul
if defined REALESRGAN_DIR (
  mkdir kit\hd\models
  copy /y "%REALESRGAN_DIR%\realesrgan-ncnn-vulkan.exe" kit\hd >nul || exit /b 1
  copy /y "%REALESRGAN_DIR%\vcomp140.dll" kit\hd >nul || exit /b 1
  copy /y "%REALESRGAN_DIR%\models\realesrgan-x4plus.*" kit\hd\models >nul || exit /b 1
) else echo   NOTE: REALESRGAN_DIR is not set, the kit has no HD cars
copy /y LICENSE kit >nul
copy /y THIRD_PARTY.md kit >nul
echo OK: kit\
exit /b 0

:cc
>>%L% echo clang --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-builtin -fno-stack-protector -mno-stack-arg-probe -nostdinc -isystem "%RES%\include" -Iwin\include %W% -c src\%1.c -o build_kit\%1.o
set "OBJS=%OBJS% build_kit\%1.o"
exit /b 0
