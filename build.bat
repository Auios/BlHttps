@echo off
rem Builds BlHttps.dll (32-bit, like Blockland) with Visual Studio's C++ tools, and with
rem -install copies it to Blockland\modules\ (only while the game is not running).
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo vswhere.exe not found: install Visual Studio with "Desktop development with C++".
  exit /b 1
)
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
  echo No Visual Studio with the C++ x86/x64 tools found.
  exit /b 1
)
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VS%\Common7\Tools\VsDevCmd.bat" -arch=x86 -host_arch=x64 -no_logo || exit /b 1

if not exist build mkdir build
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /LD /FIwindows.h /D_CRT_SECURE_NO_WARNINGS /Iexternal ^
  src\main.cpp src\browser.cpp external\redoblhooks\RedoBlHooks.cpp external\tge\TSFuncs.cpp ^
  /Fobuild\ /Fe:build\BlHttps.dll ^
  /link /NOLOGO winhttp.lib psapi.lib user32.lib ole32.lib oleaut32.lib uuid.lib || exit /b 1

if /i "%~1"=="-install" (
  tasklist /fi "imagename eq Blockland.exe" | find /i "Blockland.exe" >nul && (
    echo Blockland is running: close it before installing the module.
    exit /b 1
  )
  copy /y build\BlHttps.dll ..\Blockland\modules\BlHttps.dll >nul || exit /b 1
  echo Installed ..\Blockland\modules\BlHttps.dll
)
