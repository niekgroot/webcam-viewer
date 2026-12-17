@echo off
rem Builds WebcamViewer.exe. Needs Visual Studio or its Build Tools, with the C++ workload.
setlocal
cd /d "%~dp0"
where cl >nul 2>nul && goto build
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%vswhere%" goto missing
set "vs="
for /f "usebackq delims=" %%i in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%i"
if not defined vs goto missing
call "%vs%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

:build
if not exist build mkdir build
cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /Fobuild\ main.cpp /Febuild\WebcamViewer.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED || exit /b 1
echo Built build\WebcamViewer.exe
exit /b 0

:missing
echo Could not find Visual Studio C++ tools.
exit /b 1
