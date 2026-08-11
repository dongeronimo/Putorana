@echo off
REM Atalho para o adb-wifi.ps1 sem depender da execution policy da maquina.
REM -File (e nao -Command) faz os parametros nomeados chegarem inteiros:
REM   tools\adb-wifi.cmd connect -Endpoint 192.168.0.10:5555
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0adb-wifi.ps1" %*
exit /b %ERRORLEVEL%
