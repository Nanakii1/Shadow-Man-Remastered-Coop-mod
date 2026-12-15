@echo off
cd /d "%~dp0"
if not exist "xaudio2_9redist_orig.dll" (echo CoopMod is not installed. & pause & exit /b 0)
del "xaudio2_9redist.dll"
ren "xaudio2_9redist_orig.dll" "xaudio2_9redist.dll"
echo CoopMod removed, original files restored.
pause
