param(
    [switch]$SkipRestore,
    [switch]$SkipLexbor
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

function Find-MSBuild {
    $override = $env:MSBUILD_EXE
    if ($override -and (Test-Path $override)) { return $override }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $found = @(& $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'MSBuild\**\Bin\MSBuild.exe' 2>$null)
        $v2022 = $found | Where-Object { $_ -match '\\2022\\' } | Select-Object -First 1
        if ($v2022) { return $v2022 }
        if ($found.Count -gt 0) { return $found[0] }
    }
    foreach ($candidate in @(
        'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe')) {
        if (Test-Path $candidate) { return $candidate }
    }
    throw 'MSBuild.exe not found. Set MSBUILD_EXE or install Visual Studio 2022 Build Tools with C++ workload.'
}

$needsLexbor = -not $SkipLexbor -and -not (Test-Path 'build\lexbor\Release\lexbor_static.lib')
if ($needsLexbor) {
    # MSBuild's pre-build target normally handles Lexbor too. This explicit
    # restore also supports -SkipRestore and checking for CMake before building.
    & (Join-Path $PSScriptRoot 'fetch-dependencies.ps1') -Dependency lexbor
    if ($LASTEXITCODE -ne 0) { throw 'Third-party dependency restore failed.' }
    if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) { throw 'cmake is required to build Lexbor the first time.' }
    Write-Host '=== Configuring Lexbor ==='
    & cmake -S third_party/lexbor-src -B build/lexbor -G 'Visual Studio 17 2022' -A x64 `
        -DLEXBOR_BUILD_STATIC=ON -DLEXBOR_BUILD_SHARED=OFF `
        -DLEXBOR_BUILD_TESTS=OFF -DLEXBOR_BUILD_EXAMPLES=OFF -DLEXBOR_BUILD_UTILS=OFF
    if ($LASTEXITCODE -ne 0) { throw 'Lexbor CMake configure failed.' }
    Write-Host '=== Building Lexbor ==='
    & cmake --build build/lexbor --config Release --target lexbor_static
    if ($LASTEXITCODE -ne 0) { throw 'Lexbor build failed.' }
}

$msbuild = Find-MSBuild
Write-Host "MSBuild: $msbuild"

if (-not $SkipRestore) {
    Write-Host '=== Restoring NuGet packages ==='
    & $msbuild Han1meViewer.vcxproj /t:Restore /p:Configuration=Release /p:Platform=x64 /nologo /v:minimal
    if ($LASTEXITCODE -ne 0) { throw 'NuGet restore failed.' }
}

Write-Host '=== Building Han1meViewer (Release x64) ==='
& $msbuild Han1meViewer.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
if ($LASTEXITCODE -ne 0) { throw 'MSBuild failed; see the output above.' }

# Copy app-local VC++ runtime so out\Release can be moved to a clean machine.
$vsRoots = @(
    'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools',
    'C:\Program Files\Microsoft Visual Studio\2022\Community',
    'C:\Program Files\Microsoft Visual Studio\18\Community'
)
foreach ($vsRoot in $vsRoots) {
    $redistRoot = Join-Path $vsRoot 'VC\Redist\MSVC'
    if (-not (Test-Path $redistRoot)) { continue }
    $crt = Get-ChildItem $redistRoot -Directory |
        Sort-Object Name -Descending |
        ForEach-Object { Join-Path $_.FullName 'x64\Microsoft.VC143.CRT' } |
        Where-Object { Test-Path $_ } |
        Select-Object -First 1
    if ($crt) {
        Copy-Item (Join-Path $crt '*.dll') 'out\Release' -Force
        Write-Host "Copied VC++ runtime from: $crt"
        break
    }
}

Write-Host ''
Write-Host 'Build complete: out\Release\Han1meViewer.exe'
Write-Host 'Run:           .\out\Release\Han1meViewer.exe'
