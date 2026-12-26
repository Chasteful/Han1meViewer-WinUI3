$ErrorActionPreference = 'Stop'
& cmd.exe /c (Join-Path $PSScriptRoot 'test.bat')
exit $LASTEXITCODE
