@echo off
rem Rebuild and run all offline backend tests. Requires build\lexbor\Release\lexbor_static.lib.
setlocal
cd /d "%~dp0.."

set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
  echo [tests] vcvars64.bat not found; install Visual Studio 2022 Build Tools with C++ tools.
  exit /b 1
)
call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

if not exist build\lexbor\Release\lexbor_static.lib (
  echo [tests] build\lexbor\Release\lexbor_static.lib is missing. Run scripts\build.ps1 first.
  exit /b 1
)

set "INC=/Iinclude /Ithird_party /Ithird_party\curl\include /Ithird_party\nlohmann /Ithird_party\lexbor-src\source"
set "CL=/nologo /std:c++20 /EHsc /utf-8 /MD /O2 /bigobj /W3"
set "LEX=build\lexbor\Release\lexbor_static.lib"
set "CURL=third_party\curl\lib\libcurl.lib"

if not exist build\parser_test mkdir build\parser_test
if not exist build\playback-test mkdir build\playback-test
if not exist build\service_tests\obj mkdir build\service_tests\obj

echo === [1/4] parser ===
cl %CL% %INC% /Fo:build\parser_test\ /Fe:build\parser_test\test_parser.exe src\Parsing\Parser.cpp src\Parsing\CookieImport.cpp tests\test_parser.cpp %LEX%
if errorlevel 1 exit /b 1
build\parser_test\test_parser.exe
if errorlevel 1 exit /b 1

echo === [2/4] media proxy ===
cl %CL% %INC% /Fo:build\playback-test\ /Fe:build\playback-test\test_media_proxy.exe tests\test_media_proxy.cpp src\Playback\MediaProxy.cpp %CURL%
if errorlevel 1 exit /b 1
copy /y third_party\curl\bin\libcurl-x64.dll build\playback-test\libcurl-x64.dll >nul
build\playback-test\test_media_proxy.exe
if errorlevel 1 exit /b 1

echo === [3/4] service ===
cl %CL% %INC% /Fo:build\service_tests\obj\ /Fe:build\service_tests\test_service.exe src\Services\AppServices.cpp src\Services\DownloadManager.cpp src\Services\HttpClient.cpp src\Services\ServiceInternals.cpp src\Parsing\Parser.cpp tests\test_service.cpp %CURL% %LEX%
if errorlevel 1 exit /b 1
copy /y third_party\curl\bin\libcurl-x64.dll build\service_tests\libcurl-x64.dll >nul
build\service_tests\test_service.exe
if errorlevel 1 exit /b 1

echo === [4/4] store ===
cl %CL% %INC% /Fo:build\service_tests\obj\ /Fe:build\service_tests\test_store.exe src\Services\AppServices.cpp src\Services\DownloadManager.cpp src\Services\HttpClient.cpp src\Services\ServiceInternals.cpp src\Parsing\Parser.cpp tests\test_store.cpp %CURL% %LEX%
if errorlevel 1 exit /b 1
copy /y third_party\curl\bin\libcurl-x64.dll build\service_tests\libcurl-x64.dll >nul
build\service_tests\test_store.exe
if errorlevel 1 exit /b 1

echo === all tests passed ===
exit /b 0
