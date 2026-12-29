$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

$vcvars = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $vcvars) { throw '[tests] vcvars64.bat not found; install Visual Studio 2022 Build Tools with C++ tools.' }

if (-not (Test-Path 'build\lexbor\Release\lexbor_static.lib')) {
    throw '[tests] build\lexbor\Release\lexbor_static.lib is missing. Run scripts\build.ps1 first.'
}

# Import the MSVC environment into this process so cl/link can run directly.
$envLines = & cmd.exe /c "`"$vcvars`" >nul && set"
if ($LASTEXITCODE -ne 0) { throw '[tests] failed to initialise vcvars64.bat' }
foreach ($line in $envLines) {
    if ($line -match '^([^=][^=]*)=(.*)$') {
        Set-Item -Path ("Env:" + $Matches[1]) -Value $Matches[2]
    }
}

$objDir = 'build\test_bridge\obj'
$dll = 'build\test_bridge\hanime_test_bridge.dll'
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$sources = @(
    @{ Src = 'src\Parsing\Parser.cpp'; Obj = 'Parser.obj' },
    @{ Src = 'src\Parsing\CookieImport.cpp'; Obj = 'CookieImport.obj' },
    @{ Src = 'src\Playback\MediaProxy.cpp'; Obj = 'MediaProxy.obj' },
    @{ Src = 'src\Services\AppServices.cpp'; Obj = 'AppServices.obj' },
    @{ Src = 'src\Services\DownloadManager.cpp'; Obj = 'DownloadManager.obj' },
    @{ Src = 'src\Services\HttpClient.cpp'; Obj = 'HttpClient.obj' },
    @{ Src = 'src\Services\ServiceInternals.cpp'; Obj = 'ServiceInternals.obj' },
    @{ Src = 'src\Services\UserAgent.cpp'; Obj = 'UserAgent.obj' },
    @{ Src = 'tests\native\bridge_main.cpp'; Obj = 'bridge_main.obj' },
    @{ Src = 'tests\native\parser_bridge.cpp'; Obj = 'parser_bridge.obj' },
    @{ Src = 'tests\native\service_bridge.cpp'; Obj = 'service_bridge.obj' },
    @{ Src = 'tests\native\proxy_bridge.cpp'; Obj = 'proxy_bridge.obj' }
)
$headers = Get-ChildItem include, src, tests\native -Recurse -File -Include *.h, *.hpp, *.inc
$headerTime = [datetime]::MinValue
if ($headers) {
    $headerTime = ($headers | Measure-Object -Property LastWriteTimeUtc -Maximum).Maximum
}

$includes = @(
    '/Iinclude', '/Ithird_party', '/Ithird_party\curl\include',
    '/Ithird_party\nlohmann', '/Ithird_party\lexbor-src\source'
)
$compileFlags = @('/nologo', '/c', '/std:c++20', '/EHsc', '/utf-8', '/MD', '/O2', '/bigobj', '/W3', '/MP')

$needLink = -not (Test-Path $dll)
foreach ($item in $sources) {
    $obj = Join-Path $objDir $item.Obj
    $srcTime = (Get-Item $item.Src).LastWriteTimeUtc
    $outdated = -not (Test-Path $obj)
    if (-not $outdated) {
        $objTime = (Get-Item $obj).LastWriteTimeUtc
        if ($srcTime -gt $objTime -or $headerTime -gt $objTime) { $outdated = $true }
    }
    if ($outdated) {
        Write-Host "[tests] compile $($item.Src)"
        & cl @compileFlags @includes "/Fo:$obj" $item.Src
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        $needLink = $true
    }
}

if ($needLink) {
    Write-Host '[tests] link hanime_test_bridge.dll'
    $objFiles = $sources | ForEach-Object { Join-Path $objDir $_.Obj }
    & link.exe /NOLOGO /DLL /OUT:$dll @objFiles `
        'third_party\curl\lib\libcurl.lib' 'build\lexbor\Release\lexbor_static.lib' `
        ws2_32.lib bcrypt.lib
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Copy-Item 'third_party\curl\bin\libcurl-x64.dll' 'build\test_bridge\libcurl-x64.dll' -Force
