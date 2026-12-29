@echo off
rem Run the Python test suites. Native code is rebuilt incrementally only when it changes.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0test.ps1" %*
exit /b %ERRORLEVEL%
