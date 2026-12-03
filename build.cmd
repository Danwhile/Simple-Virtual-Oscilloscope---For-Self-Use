@echo off
setlocal
pushd "%~dp0"
set "SCOPE_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%SCOPE_VSWHERE%" goto missing
for /f "usebackq delims=" %%I in (`"%SCOPE_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "SCOPE_VSROOT=%%I"
if not defined SCOPE_VSROOT goto missing
call "%SCOPE_VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 goto failure
if not exist ".build" mkdir ".build"
if not exist "bin" mkdir "bin"
rc /nologo /fo .build\app.res src\app.rc
if errorlevel 1 goto failure
cl /nologo /std:c++17 /utf-8 /EHsc /permissive- /W4 /O2 /MT /DUNICODE /D_UNICODE /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /Fo.build\\ /Fe:bin\VirtualScope.exe src\main.cpp src\app_shell.cpp src\app_analysis.cpp src\app_preferences.cpp src\scope_view.cpp src\numeric_edit.cpp src\theme_dialog.cpp src\dsp.cpp src\audio.cpp .build\app.res /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\app.manifest d2d1.lib dwrite.lib windowscodecs.lib ole32.lib oleaut32.lib uuid.lib mfplat.lib mfreadwrite.lib mfuuid.lib propsys.lib avrt.lib winmm.lib comctl32.lib comdlg32.lib shell32.lib shlwapi.lib user32.lib gdi32.lib dwmapi.lib uxtheme.lib
if errorlevel 1 goto failure
echo Built bin\VirtualScope.exe
popd
exit /b 0
:missing
echo Visual Studio C++ Build Tools were not found.
:failure
popd
exit /b 1
