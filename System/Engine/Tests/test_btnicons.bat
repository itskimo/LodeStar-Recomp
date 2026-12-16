@echo off
rem Builds and runs Engine/Tests/test_btnicons.c (the game's button icons follow the input in use).
setlocal
set OUT=%TEMP%\sw_btnicons_test
if not exist "%OUT%" mkdir "%OUT%"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
cl /nologo /W4 /Fe:"%OUT%\test_btnicons.exe" /Fo:"%OUT%\\" test_btnicons.c gdi32.lib user32.lib || exit /b 1
"%OUT%\test_btnicons.exe"
