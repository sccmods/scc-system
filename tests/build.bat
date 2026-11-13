@echo off
rem Builds the ConvictionSystem test and runs it against out\scripts\ConvictionSystem.asi
rem (build that first: build.bat System at the repo root).
rem It runs copies of itself named Conviction_game.exe in %TEMP% and crashes some on purpose.
setlocal
for %%I in ("%~dp0..\..\..") do set "ROOT=%%~fI"
set "ASI=%ROOT%\out\scripts\ConvictionSystem.asi"
if not exist "%ASI%" (
    echo %ASI% is missing: run build.bat System in %ROOT% first. 1>&2
    exit /b 2
)
call "%ROOT%\common\msvc.bat"
if errorlevel 1 exit /b 1
set "OBJ=%ROOT%\out\obj\System-tests"
if not exist "%OBJ%" mkdir "%OBJ%"
cl /nologo /std:c++17 /O1 /GS- /MT /W4 /EHs-c- /GR- /D_CRT_SECURE_NO_WARNINGS "%~dp0test_system.cpp" ^
   /Fo"%OBJ%\\" /Fe"%OBJ%\test_system.exe" /link /MACHINE:X86 /INCREMENTAL:NO kernel32.lib
if errorlevel 1 exit /b 1
"%OBJ%\test_system.exe" "%ASI%"
