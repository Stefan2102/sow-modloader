@echo off
rem Configures, builds and tests the project with the MSVC x64 presets.
rem Usage: build.bat [Release|Debug]   (default: Release)
rem The window stays open at the end so the result can be read.

setlocal
cd /d "%~dp0"

set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Release"
if /i "%CONFIG%"=="Release" (set "PRESET=release") else if /i "%CONFIG%"=="Debug" (set "PRESET=debug") else (
    echo Unknown configuration "%CONFIG%". Use Release or Debug.
    goto :failed
)

where cmake >nul 2>nul
if errorlevel 1 (
    echo CMake was not found on PATH. Install CMake 3.24 or newer.
    goto :failed
)

echo === Configure ===
cmake --preset msvc-x64
if errorlevel 1 goto :failed

echo.
echo === Build (%CONFIG%) ===
cmake --build --preset %PRESET%
if errorlevel 1 goto :failed

echo.
echo === Test (%CONFIG%) ===
ctest --preset %PRESET%
if errorlevel 1 goto :failed

echo.
echo BUILD SUCCEEDED (%CONFIG%)
echo Output: build\loader\%CONFIG%\winhttp.dll
echo.
pause
exit /b 0

:failed
echo.
echo BUILD FAILED
echo.
pause
exit /b 1
