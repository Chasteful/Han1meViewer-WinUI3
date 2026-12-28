<#
.SYNOPSIS
  Restores the pinned third-party dependencies before building Han1meViewer.
.DESCRIPTION
  Uses the current curl, Lexbor, nlohmann/json and MediaInfo files when present.
  Otherwise downloads official releases into build\dependencies, verifies their
  SHA-256 and installs into third_party, preserving any unrelated local files. No
  administrator privileges or package manager are required.
#>
[CmdletBinding()]
param(
    [ValidateSet('all', 'lexbor', 'curl', 'json', 'mediainfo')]
    [string]$Dependency = 'all',
    # Template with exactly one {url} placeholder, e.g. 'https://gh-proxy.com/{url}'.
    # An empty string uses the official URLs directly.
    [string]$Mirror = 'https://gh-proxy.com/{url}'
)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$thirdParty = Join-Path $repoRoot 'third_party'
$cache = Join-Path $repoRoot 'build\dependencies'

# Parse a downloaded archive before invoking MSBuild/CMake. This section must
# remain compatible with Windows PowerShell 5.1 (the MSBuild Exec host).
function Get-Sha256([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToUpperInvariant()
}

function Get-MirroredUri([string]$Uri) {
    if (-not $Mirror) { return $Uri }
    if ($Mirror -notmatch '^https?://[^?#\s]+/\{url\}$') {
        throw 'Mirror must be an empty string or an http(s) URL template ending in /{url}.'
    }
    $template = $Mirror.Substring(0, $Mirror.Length - 5).TrimEnd('/') + '/' + $Uri
    $parsed = $null
    if (-not [Uri]::TryCreate($template, [UriKind]::Absolute, [ref]$parsed) -or $parsed.Scheme -notin @('http', 'https')) {
        throw 'Mirror must be an empty string or an http(s) URL template ending in /{url}.'
    }
    return $template
}

function Get-CheckedFile([string]$Uri, [string]$Name, [string]$Sha256) {
    $file = Join-Path $cache $Name
    if (Test-Path -LiteralPath $file -PathType Leaf) {
        if ((Get-Sha256 $file) -eq $Sha256) { return $file }
        Write-Warning "Cached download $Name failed its SHA-256 check; downloading again."
        Remove-Item -LiteralPath $file -Force
    }
    $curl = Get-Command curl.exe -ErrorAction SilentlyContinue
    if (-not $curl) { throw 'curl.exe is required to download dependencies. Windows 10 1803+ ships with it.' }
    # A leading -- stops curl from treating a generated URI as an option. Do not
    # use -k: HTTPS certificate validation is required for every download.
    $source = Get-MirroredUri $Uri
    $failures = @()
    Write-Host "Downloading $Name"
    & $curl.Source --location --fail --silent --show-error --proto '=https' --proto-redir '=https' `
        --connect-timeout 15 --max-time 180 --retry 2 --retry-all-errors --retry-delay 2 --output $file --url $source
    if ($LASTEXITCODE -ne 0) {
        Remove-Item -LiteralPath $file -ErrorAction SilentlyContinue
        $failures += "curl exit $LASTEXITCODE ($source)"
    } elseif ((Get-Sha256 $file) -ne $Sha256) {
        Remove-Item -LiteralPath $file -ErrorAction SilentlyContinue
        $failures += "SHA-256 mismatch ($source)"
    }
    if ($failures.Count -eq 0) { return $file }

    # The default GitHub proxy does not serve curl.se or the GitHub archive host.
    # Fall back to official HTTPS when a mirror fails; every download must pass
    # the same checksum before it can be unpacked, cached or installed.
    if ($source -ne $Uri) {
        Write-Warning "$Name could not be downloaded through the mirror; trying the official URL."
        & $curl.Source --location --fail --silent --show-error --proto '=https' --proto-redir '=https' `
            --connect-timeout 15 --max-time 180 --retry 2 --retry-all-errors --retry-delay 2 --output $file --url $Uri
        if ($LASTEXITCODE -ne 0) {
            Remove-Item -LiteralPath $file -ErrorAction SilentlyContinue
            $failures += "curl exit $LASTEXITCODE ($Uri)"
        } elseif ((Get-Sha256 $file) -ne $Sha256) {
            Remove-Item -LiteralPath $file -ErrorAction SilentlyContinue
            $failures += "SHA-256 mismatch ($Uri)"
        } else { return $file }
    }
    throw "$Name could not be verified: $($failures -join '; '). Nothing was installed."
}

function Read-ZipEntry([System.IO.Compression.ZipArchiveEntry]$Entry) {
    $reader = New-Object System.IO.StreamReader($Entry.Open())
    try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
}

function Expand-CheckedZip([string]$ZipFile, [string]$Prefix, [string]$Destination, [string[]]$Include = @()) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [System.IO.Compression.ZipFile]::OpenRead($ZipFile)
    try {
        foreach ($entry in $archive.Entries) {
            # Zip uses forward slashes; reject absolute and traversing paths.
            $parts = $entry.FullName.Split('/')
            if ($entry.FullName.Contains('\') -or $entry.FullName.StartsWith('/') -or ($parts -contains '..' -or $parts -contains '.')) {
                throw "Unexpected path in $ZipFile`: $($entry.FullName)"
            }
            if ($parts -contains '') { continue } # rooted directory entry
            if ($Prefix -and -not $entry.FullName.StartsWith($Prefix + '/')) { continue }
            $skipCount = if ($Prefix) { $Prefix.Split('/').Count } else { 0 }
            $parts = @($parts | Select-Object -Skip $skipCount)
            if ($parts.Count -eq 0 -or ($entry.Name -eq '' -and $entry.Length -ne 0)) {
                throw "Unexpected file in archive root: $($entry.FullName)"
            }
            # The official package also carries examples and docs. Install only
            # what this project consumes, not the entire upstream distribution.
            $relativePath = $parts -join '/'
            if ($Include.Count -gt 0 -and -not ($Include | Where-Object { $relativePath -like $_ })) { continue }
            $target = Join-Path $Destination ($parts -join '\')
            $parent = Split-Path -Parent $target
            if (-not (Test-Path -LiteralPath $parent -PathType Container)) {
                New-Item -ItemType Directory -Path $parent -Force | Out-Null
            }
            [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $false)
        }
    } finally { $archive.Dispose() }
}

# Run a staged install only on the PowerShell that owns the mutation lock.
# Existing files are backed up so a failed installation can be rolled back.
function Invoke-StagedInstall([string]$Target, [string]$Stage, [scriptblock]$Populate, [string]$Release) {
    # Existing builds serialize on the project-wide lock at the entry point.
    $mutex = $null
    $repoHash = ''
    $ownsLock = $false
    try {
        if ($mutex) {
            try { $ownsLock = $mutex.WaitOne(120000) } catch [System.Threading.AbandonedMutexException] { $ownsLock = $true }
            if (-not $ownsLock) { throw 'Timed out waiting for another build to finish installing dependencies.' }
        }
        $installed = @(Get-ChildItem -LiteralPath $Stage -File -Recurse -Force | ForEach-Object {
            $_.FullName.Substring($Stage.Length + 1)
        })
        if ($installed.Count -eq 0) { throw "No files to install for $Dependency." }

        $stamp = Join-Path $Target '.dependency'
        $stampFile = Join-Path $stamp 'version'
        $backup = "$Stage.backup"
        $added = New-Object System.Collections.Generic.List[string]
        $replaced = New-Object System.Collections.Generic.List[string]
        $saved = New-Object System.Collections.Generic.List[string]
        $stampExisted = Test-Path -LiteralPath $stampFile -PathType Leaf
        $stampRootExisted = Test-Path -LiteralPath $stamp -PathType Container
        $stampBytes = @()
        try {
            if (-not (Test-Path -LiteralPath $stamp -PathType Container)) { New-Item -ItemType Directory -Path $stamp -Force | Out-Null }
            elseif ($stampExisted) { $stampBytes = [IO.File]::ReadAllBytes($stampFile) }
            # Commit the stamp only after every file succeeds, but do it while
            # the same rollback still covers both the files and the stamp.
            foreach ($relative in $installed) {
                $source = Join-Path $Stage $relative
                $dest = Join-Path $Target $relative
                $parent = Split-Path -Parent $dest
                if (-not (Test-Path -LiteralPath $parent -PathType Container)) { New-Item -ItemType Directory -Path $parent -Force | Out-Null }
                if (Test-Path -LiteralPath $dest -PathType Leaf) {
                    if ((Get-Sha256 $source) -eq (Get-Sha256 $dest)) { continue }
                    $old = Join-Path $backup $relative
                    $oldParent = Split-Path -Parent $old
                    if (-not (Test-Path -LiteralPath $oldParent -PathType Container)) { New-Item -ItemType Directory -Path $oldParent -Force | Out-Null }
                    Move-Item -LiteralPath $dest -Destination $old
                    $replaced.Add($relative)
                    $saved.Add($relative)
                } else {
                    $added.Add($relative)
                }
                Move-Item -LiteralPath $source -Destination $dest
            }
            [IO.File]::WriteAllText($stampFile, "$Release`n", (New-Object Text.UTF8Encoding($false)))
        } catch {
            if ($stampExisted) {
                [IO.File]::WriteAllBytes($stampFile, $stampBytes)
            } elseif (Test-Path -LiteralPath $stampFile -PathType Leaf) {
                Remove-Item -LiteralPath $stampFile -Force -ErrorAction SilentlyContinue
            }
            if (-not $stampRootExisted -and (Test-Path -LiteralPath $stamp -PathType Container)) {
                Remove-Item -LiteralPath $stamp -Force -ErrorAction SilentlyContinue
            }
            foreach ($relative in $replaced) {
                $old = Join-Path $backup $relative
                if (Test-Path -LiteralPath $old -PathType Leaf) { Move-Item -LiteralPath $old -Destination (Join-Path $Target $relative) -Force }
            }
            foreach ($relative in $added) {
                $dest = Join-Path $Target $relative
                if (Test-Path -LiteralPath $dest -PathType Leaf) { Remove-Item -LiteralPath $dest -Force }
            }
            throw
        }
        Remove-Item -LiteralPath $backup -Recurse -Force -ErrorAction SilentlyContinue
    } finally {
        if ($mutex) {
            if ($ownsLock) { $mutex.ReleaseMutex() }
            $mutex.Dispose()
        }
    }
}

function Test-Install([string]$Name, [string]$Release, [string[]]$Files) {
    $root = Join-Path $thirdParty $Name
    $stamp = Join-Path $root '.dependency\version'
    if (-not (Test-Path -LiteralPath $stamp -PathType Leaf)) { return $false }
    if (([IO.File]::ReadAllText($stamp)).Trim() -cne $Release) { return $false }
    foreach ($relative in $Files) {
        $file = Join-Path $root $relative
        if (-not (Test-Path -LiteralPath $file -PathType Leaf) -or (Get-Item -LiteralPath $file).Length -eq 0) { return $false }
    }
    return $true
}

function New-Stage([string]$Name) {
    $stage = Join-Path $cache ("$Name.stage-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $stage -Force | Out-Null
    return $stage
}

function Install-Nlohmann {
    $release = '3.11.3'
    $files = @('json.hpp', 'LICENSE.MIT')
    if (Test-Install 'nlohmann' $release $files) { return }
    $rawBase = 'https://raw.githubusercontent.com/nlohmann/json/v3.11.3/'
    $header = Get-CheckedFile ($rawBase + 'single_include/nlohmann/json.hpp') 'json-3.11.3.hpp' '9BEA4C8066EF4A1C206B2BE5A36302F8926F7FDC6087AF5D20B417D0CF103EA6'
    $license = Get-CheckedFile ($rawBase + $files[1]) 'json-3.11.3-LICENSE.MIT' '86B998C792894CCB911A1CB7994F7A9652894E7A094C0B5E45BE2F553F45CF14'
    $stage = New-Stage 'nlohmann'
    try {
        Copy-Item -LiteralPath $header -Destination (Join-Path $stage 'json.hpp')
        Copy-Item -LiteralPath $license -Destination (Join-Path $stage 'LICENSE.MIT')
        Invoke-StagedInstall (Join-Path $thirdParty 'nlohmann') $stage { } $release
        Write-Host 'Restored nlohmann/json 3.11.3'
    } finally { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue }
}

function Install-Lexbor {
    $release = '3.0.1'
    $files = @('CMakeLists.txt', 'version', 'LICENSE', 'NOTICE', 'source\lexbor\core\base.h')
    if (Test-Install 'lexbor-src' $release $files) { return }
    $archive = Get-CheckedFile 'https://github.com/lexbor/lexbor/archive/refs/tags/v3.0.1.tar.gz' 'lexbor-3.0.1.tar.gz' '08CE3D18EFDD09B8B3488779B97509F83CC181E09A5A4CD8162AC08D77266600'
    $stage = New-Stage 'lexbor-src'
    $tar = Get-Command tar.exe -ErrorAction SilentlyContinue
    if (-not $tar) { throw 'tar.exe is required to unpack the Lexbor release. Windows 10 1803+ ships with it.' }
    try {
        # Windows bsdtar supports gzip without a separate gzip executable.
        # Only a regular unpacked tree is accepted; links are rejected below.
        $archiveRoot = 'lexbor-3.0.1'
        $sourceRoot = Join-Path $stage $archiveRoot
        if (-not (Test-Path -LiteralPath $sourceRoot -PathType Container)) { New-Item -ItemType Directory -Path $sourceRoot -Force | Out-Null }
        & $tar.Source -xzf $archive --no-same-owner -C $stage
        if ($LASTEXITCODE -ne 0) { throw 'Could not extract Lexbor.' }
        if (-not (Test-Path -LiteralPath (Join-Path $sourceRoot 'source\lexbor\core\base.h') -PathType Leaf) -or
            ([IO.File]::ReadAllText((Join-Path $sourceRoot 'version'))).Trim() -ne 'LEXBOR_VERSION=3.0.1') {
            throw 'Unexpected Lexbor archive layout.'
        }
        $entries = @(Get-ChildItem -LiteralPath $stage -Force)
        if ($entries.Count -ne 1 -or $entries[0].Name -cne $archiveRoot -or (-not $entries[0].PSIsContainer)) {
            throw 'Unexpected Lexbor archive layout.'
        }
        if ($entries[0].Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected link in Lexbor staging.' }
        $namedLinks = @(Get-ChildItem -LiteralPath $sourceRoot -Recurse -Force | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })
        if ($namedLinks.Count -gt 0) { throw 'Unexpected link in Lexbor staging.' }
        if ((Get-Sha256 $archive) -cne '08CE3D18EFDD09B8B3488779B97509F83CC181E09A5A4CD8162AC08D77266600') { throw 'Lexbor archive changed during extraction.' }
        $existing = Join-Path $repoRoot 'third_party\lexbor-src'
        $conflicts = @(Get-ChildItem -LiteralPath $sourceRoot -File -Recurse -Force | Where-Object {
            $dest = Join-Path $existing $_.FullName.Substring($sourceRoot.Length + 1)
            (Test-Path -LiteralPath $dest -PathType Leaf) -and
            ([IO.File]::ReadAllText($_.FullName) -cne [IO.File]::ReadAllText($dest))
        })
        if ($conflicts.Count -gt 0) {
            throw ('Local modifications found in third_party\lexbor-src: ' +
                (($conflicts | ForEach-Object { $_.FullName.Substring($sourceRoot.Length + 1) }) -join ', ') +
                '. Move them out of the dependency tree (or review a release upgrade) before restoring.')
        }
        Invoke-StagedInstall $existing $sourceRoot { } $release
        Write-Host 'Restored Lexbor 3.0.1'
    } finally { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue }
}

function Install-Curl {
    $release = '8.24.0_4'
    $files = @('include\curl\curl.h', 'bin\libcurl-x64.dll', 'bin\libcurl-x64.def', 'lib\libcurl.lib', 'LICENSES\curl-COPYING.txt')
    if (-not (Test-Install 'curl' $release $files)) {
        $archive = Get-CheckedFile 'https://curl.se/windows/dl-8.24.0_4/curl-8.24.0_4-win64-mingw.zip' 'curl-8.24.0_4-win64-mingw.zip' '0DDE57ADCDB805C3EB0A1200D944527C19C16BDDC84C5465CE3EFDAD7B4E4064'
        $stage = New-Stage 'curl'
        try {
            # Search the build-tools install explicitly, not every subtree of
            # Program Files. The generator already requires MSVC for this build.
            $archiveRoot = 'curl-8.24.0_4-win64-mingw'
            $payload = @('include/*', 'bin/libcurl-x64.dll', 'bin/libcurl-x64.def', 'COPYING.txt')
            Expand-CheckedZip $archive $archiveRoot $stage $payload
            # The ZIP's top-level release directory becomes the staged root.
            $releaseDir = $stage
            $def = Join-Path $releaseDir 'bin\libcurl-x64.def'
            if ((Get-Sha256 $def) -ne 'DB4BDF56C8961DA1C321FDDF6DC1B97F5B1FD15B91424A4A0EB0452B7F51968E' -or
                (Get-Sha256 (Join-Path $releaseDir 'bin\libcurl-x64.dll')) -ne 'CAFCEDAD29F87D7F8DA95FF4D1A4E86EAFCEE02D94131BCDC04465C3A8A58254' -or
                (Get-Sha256 (Join-Path $releaseDir 'COPYING.txt')) -ne '82F2F4427D6545EE5AAAC4F0B80428DA6CC8BA41C2CF5DA3A03680EC327B9681') {
                throw 'Official curl archive contents do not match the pinned release.'
            }
            # The official Windows build is MinGW-only. Generate a genuine x64
            # MSVC import library from its exports rather than checking in a binary.
            $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
            $toolDirs = @()
            if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
                foreach ($installationPath in @(& $vswhere -all -products * -property installationPath)) {
                    $tools = Join-Path $installationPath 'VC\Tools\MSVC'
                    if (Test-Path -LiteralPath $tools -PathType Container) {
                        $toolDirs += @(Get-ChildItem -LiteralPath $tools -Directory)
                    }
                }
            }
            if ($toolDirs.Count -eq 0) {
                # Fallback when vswhere is absent (for example, a portable VS layout).
                $vsRoots = @((Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio'), (Join-Path $env:ProgramFiles 'Microsoft Visual Studio'))
                $toolDirs = @($vsRoots | Where-Object { Test-Path -LiteralPath $_ -PathType Container } | ForEach-Object {
                    Get-ChildItem -Path (Join-Path $_ '*\*\VC\Tools\MSVC') -Directory -ErrorAction SilentlyContinue
                })
            }
            $lib = @($toolDirs | ForEach-Object {
                $tool = Join-Path $_.FullName 'bin\Hostx64\x64\lib.exe'
                if (Test-Path -LiteralPath $tool -PathType Leaf) { Get-Item -LiteralPath $tool }
            }) | Sort-Object FullName -Descending | Select-Object -First 1
            if (-not $lib) { throw 'MSVC lib.exe is required to create the curl import library. Install the C++ build tools.' }
            $outLib = Join-Path $stage 'libcurl.lib'
            & $lib.FullName /nologo /machine:x64 "/def:$def" "/out:$outLib" '/name:libcurl-x64.dll' | Out-Null
            if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $outLib -PathType Leaf)) { throw 'Failed to create libcurl.lib from the official DLL exports.' }
            # lib.exe also emits an unused export file next to the import library.
            Remove-Item -LiteralPath (Join-Path $stage 'libcurl.exp') -Force -ErrorAction SilentlyContinue
            $libParent = Join-Path $releaseDir 'lib'
            New-Item -ItemType Directory -Path $libParent | Out-Null
            Move-Item -LiteralPath $outLib -Destination (Join-Path $releaseDir 'lib\libcurl.lib')
            New-Item -ItemType Directory -Path (Join-Path $releaseDir 'LICENSES') -Force | Out-Null
            Move-Item -LiteralPath (Join-Path $releaseDir 'COPYING.txt') -Destination (Join-Path $releaseDir 'LICENSES\curl-COPYING.txt')
            Invoke-StagedInstall (Join-Path $thirdParty 'curl') $releaseDir { } $release
            Write-Host 'Restored libcurl 8.24.0'
        } finally { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue }
    }
}

function Install-MediaInfo {
    $release = '26.12'
    $files = @('MediaInfo.dll', 'Developers\Source\MediaInfoDLL\MediaInfoDLL.h', 'Developers\License.html')
    if (Test-Install 'mediainfo' $release $files) { return }
    $archive = Get-CheckedFile 'https://mediaarea.net/download/binary/libmediainfo0/26.12/MediaInfo_DLL_26.12_Windows_x64_WithoutInstaller.zip' 'MediaInfo_DLL_26.12_Windows_x64_WithoutInstaller.zip' '846DC9C028CE8CA986B9123D20D0F62BD96F8ECF79BB0D0020C7AA106796121D'
    $stage = New-Stage 'mediainfo'
    try {
        # The official archive keeps the x64 runtime at its root and headers
        # under Developers/. Only the runtime, the C API header used as
        # reference and the upstream license are installed.
        $payload = @('MediaInfo.dll', 'Developers/Source/MediaInfoDLL/MediaInfoDLL.h', 'Developers/License.html')
        Expand-CheckedZip $archive '' $stage $payload
        if ((Get-Sha256 (Join-Path $stage 'MediaInfo.dll')) -ne 'D5FE387E534DE8DF0AF48CB8CA0E6B271F80B0A6BA9711BAF7806BC9CB2CB05F' -or
            (Get-Sha256 (Join-Path $stage 'Developers\Source\MediaInfoDLL\MediaInfoDLL.h')) -ne '7A5FB166D8FF78B3AFE9F1EFDDC001819746553CC81C13BEE71B14C005625C34' -or
            (Get-Sha256 (Join-Path $stage 'Developers\License.html')) -ne 'F2053049E519672DFAF798A874652C7BBD82163D1E1B3811F2840D008448C16C') {
            throw 'Official MediaInfo archive contents do not match the pinned release.'
        }
        Invoke-StagedInstall (Join-Path $thirdParty 'mediainfo') $stage { } $release
        Write-Host 'Restored MediaInfo 26.12'
    } finally { Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue }
}

function Invoke-DependencyRestore {
    if (-not (Test-Path -LiteralPath $cache -PathType Container)) { New-Item -ItemType Directory -Path $cache -Force | Out-Null }
    if ($Dependency -eq 'curl') { Install-Curl; return }
    if ($Dependency -eq 'lexbor') { Install-Lexbor; return }
    if ($Dependency -eq 'json') { Install-Nlohmann; return }
    if ($Dependency -eq 'mediainfo') { Install-MediaInfo; return }
    Install-Curl
    Install-Lexbor
    Install-Nlohmann
    Install-MediaInfo
}

$rootBytes = [Text.Encoding]::UTF8.GetBytes($repoRoot.TrimEnd('\').ToLowerInvariant())
$repoHash = [Convert]::ToBase64String([Security.Cryptography.SHA256]::Create().ComputeHash($rootBytes))
$restoreLock = New-Object System.Threading.Mutex -ArgumentList $false, ('Local\Han1meViewer-restore-' + $repoHash.Substring(0, 24))
$ownsLock = $false
try {
    try { $ownsLock = $restoreLock.WaitOne(120000) } catch [System.Threading.AbandonedMutexException] { $ownsLock = $true }
    if (-not $ownsLock) { throw 'Timed out waiting for another build to restore dependencies.' }
    Invoke-DependencyRestore
    $exitCode = 0
} catch {
    Write-Error $_ -ErrorAction Continue
    $exitCode = 1
} finally {
    if ($ownsLock) { $restoreLock.ReleaseMutex() }
    $restoreLock.Dispose()
}
exit $exitCode
