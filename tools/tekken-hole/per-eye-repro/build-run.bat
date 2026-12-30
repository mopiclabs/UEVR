@echo off
rem Builds and runs the "Cut out for each eye" standalone repro (per_eye_repro.cpp): debug layer + GPU-based validation,
rem then once without the debug layer, as another game's process, stage 28 and a long menu on their own, the console variable "Hide in VR" writes and the UI on the screen plane (seven REPRO PASS). Usage: build-run.bat <output folder>
set NoDefaultCurrentDirectoryInExePath=
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set SRC=%~dp0
rem the OpenXR headers: from a configured UEVR build folder
if "%OPENXR_INCLUDE%"=="" set OPENXR_INCLUDE=%SRC%..\..\..\build\_deps\openxr-src\include
set OUT=%~1
if "%OUT%"=="" set OUT=%SRC%out
if not exist "%OUT%" mkdir "%OUT%"
cd /d "%OUT%"
cl /nologo /utf-8 /EHsc /O2 /std:c++20 /W3 /DHUD_CUTOUT_ANY_PROCESS /I "%SRC%stub" /I "%OPENXR_INCLUDE%" /I "%SRC%..\..\..\dependencies\submodules\spdlog\include" ^
   /Fe:per-eye-repro.exe "%SRC%per_eye_repro.cpp" "%SRC%..\..\..\src\mods\vr\HudCutoutPerEye.cpp" || exit /b 3
rem stage 13's test shaders (dxc from the Windows SDK, on PATH after vcvars64)
dxc -T vs_6_0 -E slate_vs "%SRC%reflect_test.hlsl" -Fo reflect-vs.cso >nul || exit /b 3
dxc -T ps_6_0 -E slate_ps "%SRC%reflect_test.hlsl" -Fo reflect-flag116.cso >nul || exit /b 3
for %%d in (OFF68 FLOAT_FLAG RENAMED NO_STENCIL FLOAT_STENCIL OTHER_B0) do (
  dxc -T ps_6_0 -E slate_ps -D %%d "%SRC%reflect_test.hlsl" -Fo reflect-%%d.cso >nul || exit /b 3
)
per-eye-repro.exe || exit /b 1
per-eye-repro.exe nogbv || exit /b 1
rem the same frames in a process that is not TEKKEN 8's: nothing is hooked, cleared or cut
per-eye-repro.exe other-game || exit /b 1
rem stage 28: HUD draws on a pipeline made before the hooks (ends the session, so in its own process)
per-eye-repro.exe pre-hook || exit /b 1
rem a long menu before the first fight (the session's first frames, so in its own process)
per-eye-repro.exe menu || exit /b 1
rem the console variable "Hide in VR" writes, held at a higher priority (no D3D)
per-eye-repro.exe cvar || exit /b 1
rem the UI quad on the screen plane against a model of the runtime (no D3D)
per-eye-repro.exe plane || exit /b 1
