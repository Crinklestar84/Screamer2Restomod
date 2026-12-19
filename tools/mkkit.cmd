@echo off
rem mkkit.cmd: makes the installer kit (kit\) for players: everything s2install needs except the game.
rem   kit\Screamer2Restomod.exe                 the player's program (choose the CD, install, play)
rem   kit\s2install.exe, kit\s2rc.exe           the installer and the recompiler (no LLVM library)
rem   kit\bin\clang.exe, kit\bin\lld-link.exe   the compiler and linker (LLVM for Windows, Apache-2.0 with LLVM exception)
rem   kit\clang-include\                        clang's own headers
rem   kit\include\, kit\include\win\            runtime headers, minimal C headers (win\include)
rem   kit\lib\s2r_runtime.lib + import libs     the host runtime, compiled here (no game code in it)
rem Needs LLVM for Windows and the Windows SDK (dxc), like build.cmd. Run from the repository root.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
if exist "%ProgramFiles%\LLVM\bin\lld-link.exe" set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
for /f "delims=" %%i in ('clang -print-resource-dir') do set "RES=%%i"
for %%i in (clang.exe) do set "LLVMBIN=%%~dp$PATH:i"
if exist kit rmdir /s /q kit
mkdir kit kit\bin kit\include kit\include\win kit\lib kit\clang-include build_kit 2>nul

echo   s2rc, s2install
clang -O2 -DS2RC_NO_LLVM -D_CRT_SECURE_NO_WARNINGS tools\s2rc.c -o kit\s2rc.exe || exit /b 1
clang -O2 -D_CRT_SECURE_NO_WARNINGS tools\s2install.c -o kit\s2install.exe || exit /b 1
clang -O2 -D_CRT_SECURE_NO_WARNINGS tools\s2launcher.c -o kit\Screamer2Restomod.exe -luser32 -lgdi32 -lcomdlg32 -lshell32 -lcomctl32 -ladvapi32 -lole32 -Wl,/subsystem:windows -Wl,/entry:wWinMainCRTStartup -Wl,/manifest:embed "-Wl,/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'" || exit /b 1

echo   runtime
set "W=-Wno-everything -Wpointer-to-int-cast -Wint-to-pointer-cast -Wint-conversion"
set "OBJS="
for %%f in (src\*.c) do (
  set "n=%%~nf"
  if /I not "!n!"=="rc_gen" if /I not "!n!"=="render_d3d12" (
    clang --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-builtin -fno-stack-protector -mno-stack-arg-probe -nostdinc -isystem "%RES%\include" -Iwin\include %W% -c %%f -o build_kit\!n!.o || exit /b 1
    set "OBJS=!OBJS! build_kit\!n!.o"
  )
)
set "DXC="
for /d %%d in ("%ProgramFiles(x86)%\Windows Kits\10\bin\10.*") do if exist "%%d\x64\dxc.exe" set "DXC=%%d\x64\dxc.exe"
if not defined DXC ( echo dxc.exe not found: install the Windows SDK & exit /b 1 )
for %%s in ("vs_6_0 VSMain vs_game" "ps_6_0 PSMain ps_game" "vs_6_0 VSBlit vs_blit" "ps_6_0 PSBlit ps_blit" "vs_6_0 VSOverlay vs_overlay" "ps_6_0 PSOverlay ps_overlay" "cs_6_5 CSDebug cs_rtdebug" "cs_6_5 CSReflect cs_rtrefl" "cs_6_5 CSGi cs_rtgi") do (
  for /f "tokens=1-3" %%a in (%%s) do ( "!DXC!" -nologo -T %%a -E %%b -O3 -Vn %%c -Fh build_kit\d3d12_%%c.h src\d3d12_shaders.hlsl >nul || exit /b 1 )
)
clang --target=x86_64-pc-windows-msvc -O2 -ffunction-sections -fno-stack-protector -mno-stack-arg-probe -Wno-microsoft-anon-tag -D_CRT_SECURE_NO_WARNINGS -Ibuild_kit -c src\render_d3d12.c -o build_kit\render_d3d12.o || exit /b 1
llvm-lib /nologo /out:kit\lib\s2r_runtime.lib %OBJS% build_kit\render_d3d12.o || exit /b 1
copy /y win\defs64\*.lib kit\lib >nul

echo   headers, compiler
copy /y src\*.h kit\include >nul
copy /y win\include\*.h kit\include\win >nul
xcopy /e /q /y "%RES%\include" kit\clang-include >nul
copy /y "%LLVMBIN%clang.exe" kit\bin >nul
copy /y "%LLVMBIN%lld-link.exe" kit\bin >nul
copy /y LICENSE kit >nul
copy /y THIRD_PARTY.md kit >nul
echo OK: kit\
