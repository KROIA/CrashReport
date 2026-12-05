@echo off
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_loader_churn_stress.ps1" %*
exit /b %errorlevel%
