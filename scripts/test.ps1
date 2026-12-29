$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

$dll = 'build\test_bridge\hanime_test_bridge.dll'
$inputs = @(
    Get-ChildItem include, src, tests\native -Recurse -File -Include *.h, *.hpp, *.cpp, *.inc
)
$stale = -not (Test-Path $dll)
if (-not $stale) {
    $dllTime = (Get-Item $dll).LastWriteTimeUtc
    $stale = [bool]($inputs | Where-Object { $_.LastWriteTimeUtc -gt $dllTime } | Select-Object -First 1)
}
if ($stale) {
    Write-Host '=== building native test bridge ==='
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build_test_bridge.ps1')
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

& python (Join-Path $PSScriptRoot '..\tests\python\run_tests.py') @args
exit $LASTEXITCODE
