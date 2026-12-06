@echo off
rem Builds and runs asm-test.cpp: the assembler, the decoder and moving instructions (mcp\x86.inl), against the
rem debugger engine. Needs no game.
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
set "VS="
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo No Visual Studio with the C++ x64/x86 build tools was found & exit /b 1
cd /d "%~dp0..\.."
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
if not exist obj\test mkdir obj\test
cl /nologo /O2 /MT /EHsc /std:c++20 /W3 /D_CRT_SECURE_NO_WARNINGS /Foobj\test\ mcp\test\asm-test.cpp /Feobj\test\asm-test.exe /link /DELAYLOAD:dbghelp.dll >obj\test\build.txt || (type obj\test\build.txt & exit /b 1)
obj\test\asm-test.exe
