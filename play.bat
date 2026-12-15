@echo off
cd /d "%~dp0"
for %%f in (*.gg) do (
  ggfrontend.exe "%%f"
  if errorlevel 1 pause
  goto :eof
)
echo Put your own Sonic Labyrinth Game Gear ROM (.gg file) in this folder.
pause
