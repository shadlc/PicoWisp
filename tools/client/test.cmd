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

if not exist obj\test mkdir obj\test
cl /nologo /std:c++20 /EHsc /MT /O2 /W4 /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_WIN32_WINNT=0x0A00 /Fo:obj\test\ /Fe:obj\test\tests.exe tests.cpp proxy.cpp session.cpp ws2_32.lib iphlpapi.lib advapi32.lib setupapi.lib || exit /b 1
obj\test\tests.exe
if errorlevel 1 exit /b 1
if not exist obj\window mkdir obj\window
cl /nologo /std:c++20 /EHsc /MT /O1 /W4 /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_WIN32_WINNT=0x0A00 /I third_party\webview2\include /c /Fo:obj\window\ window_tests.cpp browser.cpp || exit /b 1
rc /nologo /fo obj\window\picowisp.res picowisp.rc || exit /b 1
link /nologo /SUBSYSTEM:CONSOLE /OUT:obj\window\checks.exe /MANIFEST:NO obj\window\window_tests.obj obj\window\browser.obj obj\test\proxy.obj obj\test\session.obj obj\window\picowisp.res third_party\webview2\WebView2LoaderStatic.lib user32.lib gdi32.lib comctl32.lib advapi32.lib ws2_32.lib iphlpapi.lib ole32.lib shell32.lib uxtheme.lib setupapi.lib || exit /b 1
(
 echo [Application]
 echo AutoUsb=0
 echo RetryUsb=0
 echo AutoProxy=0
 echo CloseToTray=0
) > obj\window\config.ini || exit /b 1
obj\window\checks.exe
