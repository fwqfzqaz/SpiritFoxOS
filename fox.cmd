@echo off
rem SpiritFoxOS 统一入口：fox build
setlocal
python "%~dp0fox.py" %*
exit /b %ERRORLEVEL%
