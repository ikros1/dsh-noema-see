@echo off
rem ============================================================
rem  record.bat  --  one-click recorder for XIAO ESP32S3 Sense
rem  Double-click it, or:   record.bat  [any record.ps1 args]
rem
rem  examples:
rem     record.bat                                 10 min, 1600x1200, Q30
rem     record.bat -Seconds 20                     20 s test
rem     record.bat -Seconds 20 -Quality 20         better quality per frame
rem     record.bat -Framesize 8 -Seconds 30        VGA (25 fps)
rem     record.bat -Out D:\cam.avi -Seconds 60     custom path
rem ============================================================
chcp 65001 >nul
setlocal
set "SCRIPT=%~dp0record.ps1"
if not exist "%SCRIPT%" (
  echo [ERROR] record.ps1 not found next to this file: %SCRIPT%
  pause
  exit /b 1
)
echo Starting recorder ... press Ctrl+C to stop early (the file stays playable).
powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" %*
echo.
pause
