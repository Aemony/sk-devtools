@echo off
rem Builds the bridge DLLs and attachers, 64- and 32-bit, and the symbol tool, next to this script.
setlocal
set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "PATH=%VSW%;%PATH%"
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -prerelease -products * -property installationPath`) do set "VS=%%i"
if not defined VS echo Visual Studio not found & exit /b 1
cd /d "%~dp0"
call :one x64 64 || exit /b 1
call :one x86 32 || exit /b 1
exit /b 0

:one
setlocal
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %1 >nul || exit /b 1
if not exist obj%2 mkdir obj%2
cl /nologo /O2 /MT /EHsc /std:c++20 /W3 /D_CRT_SECURE_NO_WARNINGS /LD skcon.cpp /Fo:obj%2\ /Fe:skcon%2.dll /link /IMPLIB:obj%2\skcon.lib
if errorlevel 1 exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++20 /W3 attach.cpp /Fo:obj%2/ /Fe:skcon-attach%2.exe
if errorlevel 1 exit /b 1
if %2==64 cl /nologo /O2 /MT /EHsc /std:c++20 /W3 sym.cpp /Fo:obj%2/ /Fe:skcon-sym.exe
exit /b %errorlevel%
