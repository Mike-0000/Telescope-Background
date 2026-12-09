@echo off
rem Builds TelescopeBackground.exe and the tests with MSVC. No third-party libraries.
rem   build.cmd                everything
rem   build.cmd decode_test    only the decoder tests
rem   build.cmd overview_test  only the overview plan tests
setlocal
cd /d "%~dp0"
where cl >nul 2>nul && goto have_cl
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (echo Visual Studio with C++ tools not found. & exit /b 1)
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found. & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:have_cl
if not exist build mkdir build

set CFLAGS=/nologo /std:c++17 /O2 /EHsc /W4 /permissive- /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /MT /Zi
set DECODE=src\decode.cpp src\decode_tiff.cpp src\decode_wic.cpp src\inflate.cpp src\lzw.cpp
set APP=src\common.cpp src\verify.cpp src\main.cpp src\desktop.cpp src\renderer.cpp src\cache.cpp src\planner.cpp src\config.cpp src\tray.cpp src\install.cpp src\setup.cpp src\download.cpp src\tour.cpp src\settings_ui.cpp src\overview.cpp src\overview_plan.cpp src\overview_stage.cpp src\overview_render.cpp

if "%1"=="decode_test" goto decode_test
if "%1"=="overview_test" goto overview_test

rc /nologo /fo build\app.res src\app.rc || exit /b 1
cl %CFLAGS% /Fobuild\ /Fdbuild\ /Febuild\TelescopeBackground.exe %APP% %DECODE% build\app.res ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\app.manifest ^
  user32.lib gdi32.lib shell32.lib ole32.lib d3d11.lib dxgi.lib d3dcompiler.lib windowscodecs.lib advapi32.lib ^
  wtsapi32.lib dwmapi.lib comctl32.lib winhttp.lib uxtheme.lib || exit /b 1

:decode_test
cl %CFLAGS% /Fobuild\ /Fdbuild\ /Febuild\decode_test.exe tests\decode_test.cpp %DECODE% ole32.lib windowscodecs.lib || exit /b 1
if "%1"=="decode_test" goto done

:overview_test
cl %CFLAGS% /Fobuild\ /Fdbuild\ /Febuild\overview_test.exe tests\overview_test.cpp src\overview_plan.cpp src\planner.cpp || exit /b 1

:done
echo Build OK
