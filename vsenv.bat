@echo off
rem The Visual Studio C tools on PATH, found through vswhere when cl is not there yet.
rem   call vsenv.bat            in a batch file
rem   vsenv.bat <command...>    runs the command with them: vsenv.bat cl /?, vsenv.bat set
where cl >nul 2>nul && goto :run
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" echo vsenv.bat: Visual Studio is not installed & exit /b 1
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo vsenv.bat: no Visual Studio with the C++ build tools & exit /b 1
rem vcvars64.bat runs vswhere by its bare name: its folder on PATH, or each call prints that it is not found
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:run
if "%~1"=="" exit /b 0
%*
