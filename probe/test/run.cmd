@echo off
rem Builds and runs the stub tests for both architectures.
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
set "VS="
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo No Visual Studio with the C++ x64/x86 build tools was found & exit /b 1
cd /d "%~dp0"
if not exist ..\out\test mkdir ..\out\test
for %%l in (0 1) do (
  call :one x64 64 %%l || exit /b 1
  call :one x86 32 %%l || exit /b 1
)
exit /b 0

:one
setlocal
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %1 >nul || exit /b 1
set OBJ=
if %2==64 (
  ml64 /nologo /c /Fo..\out\test\stub64.obj ..\stub64.asm >nul || exit /b 1
  set OBJ=..\out\test\stub64.obj
)
cl /nologo /O2 /MT /EHsc /std:c++20 /W3 /D_CRT_SECURE_NO_WARNINGS /DPROBE_LEAVE=%3 /I. /I.. stub-test.cpp %OBJ% /Fo..\out\test\ /Fe..\out\test\stub-test%2-%3.exe || exit /b 1
..\out\test\stub-test%2-%3.exe
if not %errorlevel%==0 echo FAILED: exit code %errorlevel% & exit /b 1
exit /b 0
