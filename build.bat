@echo off
rem Builds the compiler with MSVC, as the Makefile does with cc: build\tinygen.o, build\rt.o, build\pomar.exe and build\pomar-lsp.exe.
rem   build.bat [tinygen checkout]    else TINYGEN, else ..\tinygen beside this checkout
setlocal
cd /d "%~dp0"
call "%~dp0vsenv.bat" || exit /b 1
set "TG=%~1"
if "%TG%"=="" set "TG=%TINYGEN%"
if "%TG%"=="" if exist "%~dp0tinygen\include\tinygen.h" set "TG=%~dp0tinygen"
if "%TG%"=="" set "TG=%~dp0..\tinygen"
if not exist "%TG%\include\tinygen.h" echo build.bat: no tinygen at %TG%: pass its checkout, or set TINYGEN & exit /b 1
if not exist build mkdir build
rem the warnings left out are the narrowing conversions the code does on purpose, and the names MSVC calls deprecated
set CFLAGS=/nologo /std:clatest /O2 /Zi /W3 /wd4244 /wd4267 /wd4018 /wd4146 /wd4996 /D_CRT_SECURE_NO_WARNINGS /D_CRT_NONSTDC_NO_DEPRECATE /Fd:build\
echo == compiling tinygen (one big C file)
cl %CFLAGS% /c /I "%TG%\include" /Fo:build\tinygen.o "%TG%\src\tinygen.c" || exit /b 1
echo == compiling the runtime rt\rt.c
cl %CFLAGS% /c /Fo:build\rt.o rt\rt.c || exit /b 1
set /p VERSION=<VERSION
echo == compiling the compiler: 11 C files in one cl run (a few minutes at /O2)
cl %CFLAGS% /DPOMAR_VERSION=\"%VERSION%\" /I "%TG%\include" /Fo:build\ /Fe:build\pomar.exe src\util.c src\lex.c src\parse.c src\types.c src\check.c src\load.c src\gen.c src\fmt.c src\apicmd.c src\auditcmd.c src\main.c /link /STACK:67108864 build\tinygen.o || exit /b 1
echo == building the language server
build\pomar.exe build tools\lsp\lsp.pmr -o build\pomar-lsp.tmp.exe --release || exit /b 1
move /y build\pomar-lsp.tmp.exe build\pomar-lsp.exe >nul || exit /b 1
echo build\pomar.exe build\pomar-lsp.exe
