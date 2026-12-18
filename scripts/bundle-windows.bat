@echo off
REM scripts\bundle-windows.bat
REM
REM Packages qtpyte-term, the host application, as a self-contained folder
REM deployed with windeployqt, and optionally a zip.
REM
REM   scripts\bundle-windows.bat --qt C:\Qt\6.10.3\msvc2022_64
REM   scripts\bundle-windows.bat --qt C:\Qt\6.10.3\msvc2022_64 --ghostty C:\tools\ghostty-vt --zip
REM
REM Writes dist\qtpyte-term\, and with --zip
REM dist\qtpyte-term-<version>-windows-x64.zip. The version is the one in
REM pyproject.toml.
REM
REM Options:
REM   --qt <prefix>       Qt prefix (bin\, lib\, include\). Default: the first
REM                       entry of CMAKE_PREFIX_PATH.
REM   --ghostty <prefix>  build on libghostty-vt (scripts\build-ghostty-vt.bat
REM                       --prefix ^<prefix^>); default pyte. Also
REM                       QTPYTE_GHOSTTY_PREFIX.
REM   --build-dir <dir>   default build-windows
REM   --zip               also write the zip
REM
REM Run from an "x64 Native Tools Command Prompt for VS 2022" (or after
REM vcvars64.bat): cl.exe on PATH and VCToolsRedistDir set are both required.
REM
REM windeployqt is taken from the Qt prefix, NOT from PATH: it must come from
REM the Qt the binary linked against, or the package runs here and fails on a
REM machine without that Qt.
REM
REM No path variable is expanded inside a ( ) block below -- "(x86)" in a path
REM closes the block early. Errors go through :fail instead.
setlocal EnableDelayedExpansion

set "ROOT=%~dp0.."
pushd "%ROOT%"

set "QTPREFIX="
set "GHOSTTY=%QTPYTE_GHOSTTY_PREFIX%"
set "BUILD_DIR=build-windows"
set "MAKEZIP=0"

:parse
if "%~1"=="" goto parsed
if /i "%~1"=="--qt" (set "QTPREFIX=%~f2" & shift & shift & goto parse)
if /i "%~1"=="--ghostty" (set "GHOSTTY=%~f2" & shift & shift & goto parse)
if /i "%~1"=="--build-dir" (set "BUILD_DIR=%~2" & shift & shift & goto parse)
if /i "%~1"=="--zip" (set "MAKEZIP=1" & shift & goto parse)
set "MSG=unknown option: %~1"
goto fail
:parsed

REM --- version ---------------------------------------------------------------

set "VERSION="
for /f "tokens=2 delims==" %%V in ('findstr /r /c:"^version *=" pyproject.toml') do if not defined VERSION set "VERSION=%%~V"
set "VERSION=%VERSION: =%"
set "VERSION=%VERSION:"=%"
set "MSG=could not read the version out of pyproject.toml"
if "%VERSION%"=="" goto fail

REM --- Qt --------------------------------------------------------------------

if not "%QTPREFIX%"=="" goto have_qt
for /f "tokens=1 delims=;" %%P in ("%CMAKE_PREFIX_PATH%") do set "QTPREFIX=%%~fP"
:have_qt
set "MSG=no Qt prefix: pass --qt C:\Qt\6.10.3\msvc2022_64 or set CMAKE_PREFIX_PATH"
if "%QTPREFIX%"=="" goto fail
set "MSG=no bin\windeployqt.exe under %QTPREFIX% -- that is not a Qt prefix"
if not exist "%QTPREFIX%\bin\windeployqt.exe" goto fail

REM --- toolchain -------------------------------------------------------------

set "MSG=cl.exe not on PATH; run from an x64 Native Tools Command Prompt for VS 2022"
where cl.exe >nul 2>nul
if errorlevel 1 goto fail
set "MSG=ninja not on PATH (pip install ninja)"
where ninja.exe >nul 2>nul
if errorlevel 1 goto fail

REM --- terminal core ---------------------------------------------------------
REM
REM The backend option is always passed, so an existing build directory
REM switches cleanly in either direction.

set "VTBACKEND=pyte"
set "PREFIXPATH=%QTPREFIX%"
if "%GHOSTTY%"=="" goto vt_done
set "MSG=no bin\ghostty-vt.dll under %GHOSTTY% (scripts\build-ghostty-vt.bat --prefix %GHOSTTY%)"
if not exist "%GHOSTTY%\bin\ghostty-vt.dll" goto fail
set "MSG=no lib\cmake\ghostty-vt package config under %GHOSTTY%"
if not exist "%GHOSTTY%\lib\cmake\ghostty-vt\ghostty-vt-config.cmake" goto fail
set "VTBACKEND=ghostty"
set "PREFIXPATH=%QTPREFIX%;%GHOSTTY%"
:vt_done

echo ==^> qtpyte-term %VERSION%
echo ==^> Qt         %QTPREFIX%
echo ==^> core       %VTBACKEND% %GHOSTTY%
echo ==^> build dir  %BUILD_DIR%

REM --- build -----------------------------------------------------------------
REM
REM Wiped every time. A cached Qt6_DIR beats -DCMAKE_PREFIX_PATH, so a build
REM directory configured against another Qt would keep it silently and the
REM binary would link one Qt while windeployqt deploys another.

if exist "%BUILD_DIR%" rmdir /s /q "%BUILD_DIR%"
echo ==^> building
cmake -S . -B "%BUILD_DIR%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_WIDGET=ON -DBUILD_BINDINGS=OFF -DQTPYTE_BUILD_APP=ON -DQTPYTE_BUILD_TESTS=OFF -DPYTE_BUILD_TESTS=OFF -DPYTE_BUILD_TOOLS=OFF -DQTPYTE_APP_PACKAGE=ON -DQTPYTE_APP_VERSION=%VERSION% -DQTPYTE_VT_BACKEND=%VTBACKEND% "-DCMAKE_PREFIX_PATH=%PREFIXPATH%"
set "MSG=cmake configure failed"
if errorlevel 1 goto fail
cmake --build "%BUILD_DIR%" --target qtpyte-term
set "MSG=build failed"
if errorlevel 1 goto fail

set "EXE=%BUILD_DIR%\qtpyte\qtpyte-term.exe"
set "MSG=no %EXE% after the build"
if not exist "%EXE%" goto fail

REM --- stage -----------------------------------------------------------------

set "STAGE=dist\qtpyte-term"
echo ==^> staging into %STAGE%
if exist "%STAGE%" rmdir /s /q "%STAGE%"
mkdir "%STAGE%"
copy /y "%EXE%" "%STAGE%\qtpyte-term.exe" >nul
set "MSG=could not copy %EXE%"
if errorlevel 1 goto fail

echo ==^> running windeployqt from %QTPREFIX%\bin
"%QTPREFIX%\bin\windeployqt.exe" --release --no-translations --no-system-d3d-compiler --compiler-runtime "%STAGE%\qtpyte-term.exe"
set "MSG=windeployqt failed"
if errorlevel 1 goto fail

REM --- the MSVC runtime ------------------------------------------------------
REM
REM Without these the package dies on a clean box with a missing-DLL dialog,
REM and runs fine on any machine that has the VS 2022 redistributable.
REM --compiler-runtime is asked for but not trusted: depending on the Qt
REM version it drops vc_redist.x64.exe into the folder instead of the DLLs.
REM ucrtbase.dll is not needed; the UCRT ships with Windows 10 and later.

set "CRTOK=1"
for %%F in (VCRUNTIME140.dll VCRUNTIME140_1.dll MSVCP140.dll) do if not exist "%STAGE%\%%F" set "CRTOK=0"
if "%CRTOK%"=="1" goto crt_done
set "MSG=MSVC runtime DLLs missing and VCToolsRedistDir is unset; run from an x64 Native Tools Command Prompt"
if "%VCToolsRedistDir%"=="" goto fail
set "CRTDIR="
for /f "delims=" %%D in ('dir /b /ad /o-n "%VCToolsRedistDir%x64\Microsoft.VC*.CRT" 2^>nul') do if not defined CRTDIR set "CRTDIR=%VCToolsRedistDir%x64\%%D"
set "MSG=no Microsoft.VC*.CRT directory under VCToolsRedistDir; add the v143 redistributable in the VS Installer"
if not defined CRTDIR goto fail
echo ==^> copying the MSVC runtime from !CRTDIR!
copy /y "!CRTDIR!\VCRUNTIME140.dll" "%STAGE%\" >nul
copy /y "!CRTDIR!\VCRUNTIME140_1.dll" "%STAGE%\" >nul
copy /y "!CRTDIR!\MSVCP140.dll" "%STAGE%\" >nul
:crt_done
if exist "%STAGE%\vc_redist.x64.exe" del /q "%STAGE%\vc_redist.x64.exe"

REM windeployqt deploys Qt and nothing else, so the core's DLL goes in here,
REM beside the exe where the loader looks first.
if not "%VTBACKEND%"=="ghostty" goto core_done
echo ==^> copying ghostty-vt.dll
copy /y "%GHOSTTY%\bin\ghostty-vt.dll" "%STAGE%\" >nul
set "MSG=could not copy ghostty-vt.dll"
if errorlevel 1 goto fail
:core_done

REM --- verify ----------------------------------------------------------------

set "MSG=platforms\qwindows.dll missing; the package would not start"
if not exist "%STAGE%\platforms\qwindows.dll" goto fail
set "MSG=Qt6Widgets.dll missing; windeployqt did not do its job"
if not exist "%STAGE%\Qt6Widgets.dll" goto fail
for %%F in (VCRUNTIME140.dll VCRUNTIME140_1.dll MSVCP140.dll) do if not exist "%STAGE%\%%F" set "MSG=%%F missing; the package dies on a machine without the VS 2022 redistributable" & goto fail

REM Present is not the same as right: a Qt6Core.dll from another Qt is present,
REM correctly named, and wrong.
set "USEDQT="
for /f "tokens=2 delims==" %%V in ('findstr /c:"Qt6_DIR:PATH=" "%BUILD_DIR%\CMakeCache.txt"') do set "USEDQT=%%V"
set "WANT=%QTPREFIX:\=/%"
REM Percent, not !bang!, on purpose: each side of a pipe runs in a child cmd
REM with delayed expansion off, where !USEDQT! would be echoed literally.
echo %USEDQT% | findstr /i /c:"%WANT%" >nul
set "MSG=the build linked Qt from %USEDQT% but windeployqt deployed %QTPREFIX%"
if errorlevel 1 goto fail

REM The core: present, and actually imported -- a DLL that is present but not
REM linked means CMake quietly built pyte.
if not "%VTBACKEND%"=="ghostty" goto verified
set "MSG=ghostty-vt.dll missing; the package would not start"
if not exist "%STAGE%\ghostty-vt.dll" goto fail
dumpbin /dependents "%STAGE%\qtpyte-term.exe" | findstr /i "ghostty-vt.dll" >nul
set "MSG=qtpyte-term.exe does not import ghostty-vt.dll -- it was built with pyte"
if errorlevel 1 goto fail
:verified
echo ==^> platform plugin, Qt DLLs and MSVC runtime present, one Qt throughout, core %VTBACKEND%

REM --- zip -------------------------------------------------------------------

if "%MAKEZIP%"=="0" goto done
set "ZIP=dist\qtpyte-term-%VERSION%-windows-x64.zip"
echo ==^> writing %ZIP%
if exist "%ZIP%" del /q "%ZIP%"
powershell -NoProfile -Command "Compress-Archive -Path '%STAGE%' -DestinationPath '%ZIP%'"
set "MSG=Compress-Archive failed"
if errorlevel 1 goto fail

:done
popd
exit /b 0

:fail
echo error: %MSG% 1>&2
popd
exit /b 1
