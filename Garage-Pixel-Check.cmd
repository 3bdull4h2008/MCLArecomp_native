@echo off
setlocal
cd /d "%~dp0build" || exit /b 1
set "MCLA_NO_F9_PROBE=0"
set "MCLA_F9_AUTO_MS=0"
set "MCLA_REFL_CENSUS=1"
set "MCLA_F9_SHADOW_INPUT=1"
set "MCLA_F9_GARAGE_T13=1"
set "MCLA_F9_PS_CONSTANTS=1"
set "MCLA_F9_PS_HASHES=B39B5011564315FC,E43C50A42D2C48F3"
set "MCLA_DXC_DIR=%~dp0.research\XenosRecomp\thirdparty\dxc-bin\bin\x64"
if not exist "mcla.exe" exit /b 2
if not exist "%MCLA_DXC_DIR%\dxcompiler.dll" exit /b 3
if not exist "%MCLA_DXC_DIR%\dxil.dll" exit /b 4
if /i "%~1"=="--check" (
    echo Ready. Reports in "%CD%\owner_reports"
    set MCLA_F9_
    exit /b 0
)
tasklist /FI "IMAGENAME eq mcla.exe" /NH | findstr /I /L "mcla.exe" >nul
if not errorlevel 1 (
    echo Close the running game before using this shortcut.
    pause
    exit /b 5
)
echo In the garage, hover over each side of the Pirelli light boundary and press F9 once per side.
echo Wait for the game to resume between captures. Reports in "%CD%\owner_reports".
start "" "%CD%\mcla.exe"
