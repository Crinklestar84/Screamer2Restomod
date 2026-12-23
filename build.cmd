@echo off
rem Builds Screamer 2 Restomod (build_win64\S2N.exe) from this source tree; nothing else is needed.
rem The converted code of the 3Dfx program is in src\rc_gen0.c .. rc_gen8.c and its data in src\s2_3dfx_data.c. To make them again
rem (after a change in tools\s2rc.c):   s2rc.exe S2_3DFX.EXE src\rc_gen.c --split
rem Compiles the host runtime with it (LLVM clang + lld-link, -nostdinc with win\include, msvcrt.dll;
rem x64 import libraries in win\defs64) and the Direct3D 12 backend (shaders by dxc from the Windows SDK).
setlocal enabledelayedexpansion
cd /d "%~dp0"
if exist "%ProgramFiles%\LLVM\bin\lld-link.exe" set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
if not exist build_win64 mkdir build_win64
for /f "delims=" %%i in ('clang -print-resource-dir') do set "R=%%i\include"
if exist build_win64\objs.rsp del build_win64\objs.rsp
set "W=-Wno-everything -Wpointer-to-int-cast -Wint-to-pointer-cast -Wint-conversion"
for %%f in (src\*.c) do (
  set "n=%%~nf"
  if /I not "!n!"=="host_linux" if /I not "!n!"=="video_egl" if /I not "!n!"=="render_d3d12" (
    echo   %%~nxf
    clang --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-builtin -fno-stack-protector -mno-stack-arg-probe -nostdinc -isystem "!R!" -Iwin\include !W! -c "%%f" -o "build_win64\!n!.o" || exit /b 1
    echo build_win64\!n!.o>> build_win64\objs.rsp
  )
)

rem ---- Direct3D 12 backend: shaders (newest SDK dxc), then the C file
set "DXC="
for /d %%d in ("%ProgramFiles(x86)%\Windows Kits\10\bin\10.*") do if exist "%%d\x64\dxc.exe" set "DXC=%%d\x64\dxc.exe"
if not defined DXC ( echo dxc.exe not found: install the Windows SDK & exit /b 1 )
for %%s in ("vs_6_0 VSMain vs_game" "ps_6_0 PSMain ps_game" "vs_6_0 VSBlit vs_blit" "ps_6_0 PSBlit ps_blit" "vs_6_0 VSOverlay vs_overlay" "ps_6_0 PSOverlay ps_overlay" "cs_6_5 CSDebug cs_rtdebug" "cs_6_5 CSReflect cs_rtrefl" "cs_6_5 CSGi cs_rtgi") do (
  for /f "tokens=1-3" %%a in (%%s) do (
    "!DXC!" -nologo -T %%a -E %%b -O3 -Vn %%c -Fh build_win64\d3d12_%%c.h src\d3d12_shaders.hlsl >nul || exit /b 1
  )
)
echo   render_d3d12.c (Windows SDK)
clang --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-stack-protector -mno-stack-arg-probe -Wno-microsoft-anon-tag -D_CRT_SECURE_NO_WARNINGS -Ibuild_win64 -c src\render_d3d12.c -o build_win64\render_d3d12.o || exit /b 1
echo build_win64\render_d3d12.o>> build_win64\objs.rsp

for %%l in (win\defs64\*.lib) do echo %%l>> build_win64\objs.rsp
lld-link /nologo /out:build_win64\S2N.exe /entry:s2_start /subsystem:windows /nodefaultlib /machine:x64 /dynamicbase:no /highentropyva:no /stack:0x4000000,0x4000000 @build_win64\objs.rsp || exit /b 1
echo OK: build_win64\S2N.exe
