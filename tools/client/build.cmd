@echo off
setlocal
cd /d "%~dp0..\..\client\native" || exit /b 1

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo Visual Studio Installer ^(vswhere.exe^) was not found.
  exit /b 1
)
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
if not defined VSINSTALL (
  echo Visual Studio C++ build tools were not found.
  exit /b 1
)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

if not exist obj mkdir obj
if not exist bin mkdir bin

cl /nologo /std:c++20 /EHsc /MT /O1 /GL /W4 /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_WIN32_WINNT=0x0A00 /I third_party\webview2\include /c /Fo:obj\ main.cpp browser.cpp proxy.cpp session.cpp || exit /b 1
rc /nologo /fo obj\picowisp.res picowisp.rc || exit /b 1
link /nologo /SUBSYSTEM:WINDOWS /OUT:bin\PicoWisp.exe /LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /MANIFEST:NO obj\main.obj obj\browser.obj obj\proxy.obj obj\session.obj obj\picowisp.res third_party\webview2\WebView2LoaderStatic.lib user32.lib gdi32.lib comctl32.lib advapi32.lib ws2_32.lib iphlpapi.lib ole32.lib shell32.lib uxtheme.lib setupapi.lib || exit /b 1

if not exist "..\dist\PicoWisp-win-x64" mkdir "..\dist\PicoWisp-win-x64"
copy /Y bin\PicoWisp.exe "..\dist\PicoWisp-win-x64\PicoWisp.exe" >nul || exit /b 1
echo Built %CD%\bin\PicoWisp.exe
