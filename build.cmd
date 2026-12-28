@echo off
rem Builds every tool into bin: the bridge and attacher for both
rem architectures, and the symbol tool, live patch tool and MCP server. Probes are built by probe\new-probe.ps1.
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
set "VS="
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo No Visual Studio with the C++ x64/x86 build tools was found & exit /b 1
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
cl %FLAGS% /LD bridge\bridge.cpp /Febin\sk-bridge%2.dll /link /IMPLIB:%O%\bridge.lib || exit /b 1
cl %FLAGS% attach\attach.cpp /Febin\sk-attach%2.exe || exit /b 1
if %2==32 exit /b 0
rem A running server or "sk-live watch" cannot be overwritten, but it can be renamed
for %%t in (sk-mcp sk-live) do (
  del /q bin\%%t.old*.exe >nul 2>nul
  if exist bin\%%t.exe ren bin\%%t.exe %%t.old%RANDOM%.exe
)
cl %FLAGS% mcp\server.cpp /Febin\sk-mcp.exe /link /DELAYLOAD:dbghelp.dll || exit /b 1
cl %FLAGS% symbols\sym.cpp /Febin\sk-sym.exe || exit /b 1
cl %FLAGS% live\live.cpp /Febin\sk-live.exe || exit /b 1
exit /b 0
