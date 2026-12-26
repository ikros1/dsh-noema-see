@echo off
rem ============================================================
rem  record_hq.bat  --  高画质录像（1600x1200，JPEG Q8）
rem  实测: 10 分钟, 1600x1200, 每帧约 114 KB, 6.5 fps
rem
rem  常用参数（覆盖默认值）:
rem     record_hq.bat -Quality 12    更小  ~8.1 fps, 82 KB/帧
rem     record_hq.bat -Quality 20    更小  ~9.0 fps, 59 KB/帧
rem     record_hq.bat -Seconds 60    只录 60 秒
rem     record_hq.bat -Out D:\hq.avi
rem  注意: -Quality 0~4 是 1600x1200 下 JPEG 的最清晰区间, 但文件很大。
rem  产物默认写到 <repo>\_local\captures\
rem ============================================================
chcp 65001 >nul
setlocal
set "SCRIPT=%~dp0record.ps1"
powershell -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" -Quality 8 %*
echo.
pause
