@echo off
rem Builds every tool into bin: the console bridge and attacher for both
rem architectures, and the symbol tool. Probes are built by probe\new-probe.ps1.
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -prerelease -products * -property installationPath`) do set "VS=%%i"
if not defined VS echo Visual Studio not found & exit /b 1
cd /d "%~dp0"
if not exist bin mkdir bin
call :one x64 64 || exit /b 1
call :one x86 32 || exit /b 1
exit /b 0

:one
setlocal
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %1 >nul || exit /b 1
set "O=obj\%2"
if not exist %O% mkdir %O%
set "FLAGS=/nologo /O2 /MT /EHsc /std:c++20 /W3 /D_CRT_SECURE_NO_WARNINGS /Fo%O%\"
cl %FLAGS% /LD console\skcon.cpp /Febin\skcon%2.dll /link /IMPLIB:%O%\skcon.lib || exit /b 1
cl %FLAGS% attach\attach.cpp /Febin\sk-attach%2.exe || exit /b 1
if %2==32 exit /b 0
cl %FLAGS% symbols\sym.cpp /Febin\sk-sym.exe || exit /b 1
exit /b 0
