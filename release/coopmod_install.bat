@echo off
cd /d "%~dp0"
if not exist "thoth_x64.exe" (echo Please put these files into the Shadow Man Remastered game folder. & pause & exit /b 1)
if not exist "coopmod_xaudio.dll" (echo coopmod_xaudio.dll is missing. & pause & exit /b 1)
if not exist "xaudio2_9redist_orig.dll" ren "xaudio2_9redist.dll" "xaudio2_9redist_orig.dll"
copy /y "coopmod_xaudio.dll" "xaudio2_9redist.dll" >nul
echo CoopMod installed. You can start the game now.
pause
