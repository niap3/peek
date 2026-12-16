@echo off
rem Builds Peek.exe as a standalone native x64 Win32 executable with embedded icon
rem using MSVC (Visual Studio / Build Tools). Zero runtime dependencies.
setlocal
set HERE=%~dp0

set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
set VCVARS=
if exist "%VSWHERE%" (
  for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
  )
)
if not defined VCVARS (
  for %%p in (
    "C:\Program Files\Microsoft Visual Studio\2022\Community"
    "C:\Program Files\Microsoft Visual Studio\2022\Professional"
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
    "D:\Program Files\Microsoft Visual Studio\2022\Community"
    "D:\Program Files\Microsoft Visual Studio\18\Community"
  ) do (
    if not defined VCVARS if exist "%%~p\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%~p\VC\Auxiliary\Build\vcvars64.bat"
  )
)
if not defined VCVARS (
  echo Visual Studio C++ x64 build tools not found.
  exit /b 1
)

call "%VCVARS%" >nul || exit /b 1
rc /nologo /fo "%TEMP%\peek.res" "%HERE%windows\peek.rc" || exit /b 1
cl /nologo /O2 /GL /MT /EHsc /utf-8 /W3 /Fe:"%HERE%Peek.exe" /Fo:"%TEMP%\Peek.obj" "%HERE%windows\main.cpp" "%TEMP%\peek.res" /link /LTCG /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF || exit /b 1
del /q "%TEMP%\Peek.obj" "%TEMP%\peek.res" 2>nul
echo Built "%HERE%Peek.exe"
