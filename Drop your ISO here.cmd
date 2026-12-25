@echo off
cd /d "%~dp0"
if "%~1"=="" (echo Drag your own disc image onto this file.& pause & exit /b 1)
set PY=python
where py >nul 2>nul && set PY=py -3
%PY% build.py %*
pause
