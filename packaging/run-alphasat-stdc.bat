@echo off
rem run-alphasat-stdc.bat: STD-C from Alphasat (25 E) with an RTL-SDR, the LNA powered through the
rem dongle's bias-tee. Double-click it, or run it from a Command Prompt in this folder.
rem It starts rtl_tcp (in rtl-sdr\), opens the live page, and keeps status and results here.
rem Stop it with Ctrl+C in this window (then answer N, so rtl_tcp is closed as well).
setlocal
cd /d "%~dp0"

rem ---- Settings: change these to suit your station ----
rem Frequency correction of your dongle in ppm (0 for a dongle with a TCXO).
set PPM=0
rem Tuner gain in dB; leave empty for automatic. Around 40 suits a patch antenna with an LNA.
set GAIN=40
rem 1: power the LNA through the dongle's bias-tee. 0: your LNA is powered another way, or needs no
rem power. Never 1 with an antenna that is a DC short (many dipoles, ADS-B ground planes).
set BIAS=1
rem Sample rate. 1024000 covers 1 MHz around the STD-C channel; some PCs lose samples above it.
set RATE=1024000
rem Port of the live page, and the name shown on it.
set PORT=8892
set STATION=UK-TEST
rem ------------------------------------------------------

if not exist "inmarsat-rx.exe" (echo inmarsat-rx.exe is not in this folder. & pause & exit /b 1)
if not exist "rtl-sdr\rtl_tcp.exe" (echo rtl-sdr\rtl_tcp.exe is not in this folder. & pause & exit /b 1)
tasklist /fi "imagename eq rtl_tcp.exe" | find /i "rtl_tcp.exe" >nul && (
  echo rtl_tcp is already running: close its window first, or it will hold the dongle.
  pause & exit /b 1
)

rem Alphasat's STD-C signalling channel (1537.1056 MHz) from the plan, and --scan for the other STD-C
rem carriers within the band. inmarsat-rx sets the bias-tee itself (-b on, otherwise off).
set OPTS=-i rtl_tcp:127.0.0.1:1234 -s %RATE% --plan alphasat --scan -p %PPM% --web %PORT% --stats 60 --archive results --station %STATION%
if not "%GAIN%"=="" set OPTS=%OPTS% -g %GAIN%
if "%BIAS%"=="1" set OPTS=%OPTS% -b

echo ---- %DATE% %TIME%: inmarsat-rx.exe %OPTS% >> status.txt

echo Starting rtl_tcp (its own window, minimised) ...
start "rtl_tcp: closes when inmarsat-rx stops" /min rtl-sdr\rtl_tcp.exe -a 127.0.0.1 -s %RATE%
ping -n 4 127.0.0.1 >nul

rem A window that follows status.txt, and the live page once inmarsat-rx is listening.
start "inmarsat-rx status (status.txt)" powershell -NoProfile -Command "Get-Content -Path status.txt -Tail 30 -Wait"
start "" /min cmd /c "ping -n 6 127.0.0.1 >nul & start http://localhost:%PORT%/"

echo.
echo inmarsat-rx is running: STD-C from Alphasat 25 E.
echo   Live page:  http://localhost:%PORT%/
echo   Status:     status.txt (shown in the status window, every 60 s)
echo   Results:    results\ (one file per day: safety broadcasts and status)
echo Press Ctrl+C to stop, then answer N to the "Terminate batch job" question.
echo.
inmarsat-rx.exe %OPTS% 2>> status.txt

echo Stopping rtl_tcp ...
taskkill /im rtl_tcp.exe /f >nul 2>&1
taskkill /fi "windowtitle eq inmarsat-rx status*" >nul 2>&1
echo Stopped. Please send status.txt and the results folder.
pause
