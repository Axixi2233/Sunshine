[CmdletBinding()]
param(
    [ValidateSet('Windows', 'Android')]
    [Parameter(Mandatory)] [string] $Target,
    [string] $TailcatSource = 'E:/project/github/tailcat',
    [string] $Go = 'G:/codexTools/go1.27.4/go/bin/go.exe',
    [string] $ToolCache = 'G:/codexTools/tailcat-build',
    [string] $AndroidNdk = 'D:/Android/SDK/ndk/27.0.12077973',
    [string] $Msys2 = 'C:/msys64',
    [string] $OutputRoot = (Join-Path $PSScriptRoot '../../cmake-build-tailcat'),
    [switch] $Test
)

$ErrorActionPreference = 'Stop'
$revision = 'b9491c13c63925af4119aca70bd21b1691ff3d5b'

function Invoke-Checked {
    param([string] $Program, [string[]] $Arguments)
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Program exited with status $LASTEXITCODE"
    }
}

$source = (Resolve-Path -LiteralPath $TailcatSource).Path
$sourceForGit = $source.Replace('\', '/')
$gitArgs = @('-c', "safe.directory=$sourceForGit", '-C', $source)
$actualRevision = Invoke-Checked 'git' ($gitArgs + @('rev-parse', 'HEAD'))
if ($actualRevision -ne $revision) {
    throw "Expected Tailcat $revision, found $actualRevision. Use a checkout of the pinned revision."
}
if (Invoke-Checked 'git' ($gitArgs + @('status', '--porcelain', '--untracked-files=no'))) {
    throw 'Use a Tailcat checkout without modifications to tracked files.'
}

$output = [System.IO.Path]::GetFullPath($OutputRoot)
$cache = [System.IO.Path]::GetFullPath($ToolCache)
$settings = @{
    CGO_ENABLED = '1'
    GOTOOLCHAIN = 'local'
    GOCACHE = (Join-Path $cache 'cache')
    GOMODCACHE = (Join-Path $cache 'modules')
    GOTMPDIR = (Join-Path $cache 'tmp')
    GOARCH = 'amd64'
    GOOS = 'windows'
}
$library = 'libtailcat.dll'
$linkerOptions = @()
$sourceOptions = @()

if ($Target -eq 'Windows') {
    if (!(Test-Path -LiteralPath (Join-Path $Msys2 'ucrt64/bin/gcc.exe'))) {
        $Msys2 = 'D:/Program Files/msys64'
    }
    $ucrtBin = (Resolve-Path -LiteralPath (Join-Path $Msys2 'ucrt64/bin')).Path
    $settings.CC = 'gcc'
    $settings.PATH = "$ucrtBin;$env:PATH"
    $gcc = Join-Path $ucrtBin 'gcc.exe'
    $platformOutput = Join-Path $output 'windows-amd64'
} else {
    $settings.GOOS = 'android'
    $settings.GOARCH = 'arm64'
    $clang = (Resolve-Path -LiteralPath (Join-Path $AndroidNdk 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe')).Path
    $settings.CC = '"' + $clang + '" --target=aarch64-linux-android21'
    $settings.CGO_LDFLAGS = '-Wl,-z,max-page-size=16384'
    $library = 'libtailcat.so'
    $linkerOptions = @('-ldflags', '-extldflags=-Wl,-soname,libtailcat.so')
    $platformOutput = Join-Path $output 'android/arm64-v8a'
}

New-Item -ItemType Directory -Force -Path $platformOutput, $settings.GOCACHE, $settings.GOMODCACHE, $settings.GOTMPDIR | Out-Null
$overlay = Join-Path $platformOutput 'tailcat-overlay.json'
$replacement = @{}
if ($Target -eq 'Android') {
    $replacement[(Join-Path $source 'cmd/libtailcat/moonlight_network_android.go')] = Join-Path $PSScriptRoot 'android/network.go'
} else {
    foreach ($file in 'host.go', 'managed.go', 'managed_api.go') {
        $replacement[(Join-Path $source "cmd/libtailcat/sunshine_$file")] = Join-Path $PSScriptRoot $file
    }
}
[System.IO.File]::WriteAllText($overlay, (@{Replace = $replacement} | ConvertTo-Json))
$sourceOptions = @('-overlay', $overlay)
$original = @{}
Push-Location -LiteralPath $source
try {
    foreach ($name in $settings.Keys) {
        $original[$name] = [Environment]::GetEnvironmentVariable($name)
        [Environment]::SetEnvironmentVariable($name, $settings[$name])
    }
    $tags = ((Get-Content -Raw -LiteralPath 'build-tags.txt').Trim() -split '\s+') -join ','
    $binary = Join-Path $platformOutput $library
    Invoke-Checked $Go (@('build', '-trimpath', '-buildvcs=false', '-mod=readonly', '-tags', $tags, '-buildmode=c-shared', '-o', $binary) + $linkerOptions + $sourceOptions + @('./cmd/libtailcat'))
    if ($Target -eq 'Windows') {
        Copy-Item -LiteralPath (Join-Path $source 'LICENSE') -Destination (Join-Path $platformOutput 'LICENSE.tailcat')
        $qrcode = Invoke-Checked $Go @('list', '-mod=readonly', '-m', '-f', '{{.Dir}}', 'github.com/skip2/go-qrcode')
        Copy-Item -LiteralPath (Join-Path $qrcode 'LICENSE') -Destination (Join-Path $platformOutput 'LICENSE.go-qrcode')
        $hostSource = Join-Path $PSScriptRoot 'host.go'
        Invoke-Checked $Go @('build', '-trimpath', '-buildvcs=false', '-mod=readonly', '-tags', $tags, '-o',
            (Join-Path $platformOutput 'tailcat-sunshine-host.exe'), $hostSource, (Join-Path $PSScriptRoot 'host_cli.go'))
    }
    if ($Test) {
        $smokeSource = Join-Path $source 'cmd/libtailcat/testdata/smoke.c'
        $include = Join-Path $source 'cmd/libtailcat'
        if ($Target -eq 'Windows') {
            $smoke = Join-Path $platformOutput 'tailcat-abi-smoke.exe'
            Invoke-Checked $gcc @('-Wall', '-Wextra', '-Werror', '-I', $include, '-o', $smoke, $smokeSource, $binary)
            Invoke-Checked $smoke @()
            # Upstream runs integration tests with full dependencies. Release
            # tags omit features needed by the Tailscale test harness.
            Invoke-Checked $Go @('test', '-count=1', '-timeout=120s', '-buildvcs=false', '-mod=readonly', './internal/capi')
            Invoke-Checked $Go @('test', '-count=1', '-timeout=60s', '-buildvcs=false', '-mod=readonly', $hostSource,
                (Join-Path $PSScriptRoot 'host_test.go'), (Join-Path $PSScriptRoot 'sunshine_live_test.go'),
                (Join-Path $PSScriptRoot 'managed.go'), (Join-Path $PSScriptRoot 'managed_test.go'))
        } else {
            $smoke = Join-Path $platformOutput 'tailcat-abi-smoke'
            Invoke-Checked $clang @('--target=aarch64-linux-android21', '-fPIE', '-pie', '-Wl,-z,max-page-size=16384', '-Wall', '-Wextra', '-Werror', '-I', $include, '-o', $smoke, $smokeSource, $binary)
        }
    }
    Write-Output $binary
} finally {
    Pop-Location
    foreach ($name in $original.Keys) {
        [Environment]::SetEnvironmentVariable($name, $original[$name])
    }
}
