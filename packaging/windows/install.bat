@echo off
rem Installs the DJI Goggles plugin into OBS (all users, C:\ProgramData\obs-studio\plugins).
setlocal
set "DEST=%ProgramData%\obs-studio\plugins"
if not exist "%DEST%" mkdir "%DEST%"
xcopy /E /I /Y /Q "%~dp0dji-goggles" "%DEST%\dji-goggles" >nul
if errorlevel 1 (
  echo.
  echo Could not copy to %DEST%\dji-goggles.
  echo Close OBS and try again, or right-click install.bat and choose "Run as administrator".
  pause
  exit /b 1
)
echo.
echo Installed: %DEST%\dji-goggles
echo Restart OBS, then use Tools ^> DJI Goggles: Start / Stop.
echo The goggles also need DJI's USB driver: install DJI Assistant 2 (Consumer Drones Series) once.
echo.
pause
