@echo off
rem Compatibility wrapper: the real incremental build lives in build_test_bridge.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build_test_bridge.ps1" %*
exit /b %ERRORLEVEL%
