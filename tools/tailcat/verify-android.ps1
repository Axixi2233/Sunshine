[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Device,
    [string] $MoonlightSource = 'E:/project/github/moonlight-android',
    [string] $TailcatSource = 'E:/project/github/tailcat',
    [string] $Go = 'G:/codexTools/go1.27.4/go/bin/go.exe',
    [string] $ToolCache = 'G:/codexTools/tailcat-build',
    [string] $JavaHome = 'D:/Program Files/Android/Android Studio/jbr',
    [string] $AndroidSdk = 'D:/Android/SDK',
    [string] $Msys2 = 'D:/Program Files/msys64',
    [string] $OutputRoot = (Join-Path $PSScriptRoot '../../cmake-build-tailcat/bridge-device')
)

$ErrorActionPreference = 'Stop'
$output = [IO.Path]::GetFullPath($OutputRoot)
New-Item -ItemType Directory -Force -Path $output | Out-Null

function Invoke-Checked {
    param([string] $Program, [string[]] $Arguments)
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program exited with status $LASTEXITCODE" }
}

$environment = @{
    JAVA_HOME = $JavaHome
    PATH = "$(Join-Path $JavaHome 'bin');$(Join-Path $AndroidSdk 'platform-tools');$(Join-Path $Msys2 'ucrt64/bin');$env:PATH"
    TAILCAT_SMOKE_DEVICE = $Device
    TAILCAT_SMOKE_FILES = $output
    CGO_ENABLED = '1'
    GOTOOLCHAIN = 'local'
    GOCACHE = Join-Path $ToolCache 'cache'
    GOMODCACHE = Join-Path $ToolCache 'modules'
    GOTMPDIR = Join-Path $ToolCache 'tmp'
}
$original = @{}
try {
    foreach ($name in $environment.Keys) {
        $original[$name] = [Environment]::GetEnvironmentVariable($name)
        [Environment]::SetEnvironmentVariable($name, $environment[$name])
    }
    $nvstream = Join-Path $MoonlightSource 'app/src/main/java/com/limelight/nvstream'
    $androidJar = Join-Path $AndroidSdk 'platforms/android-36/android.jar'
    Invoke-Checked (Join-Path $JavaHome 'bin/javac.exe') @('--release', '8', '-Xlint:-options', '-cp', $androidJar, '-d', $output,
        (Join-Path $nvstream 'jni/TailcatNative.java'), (Join-Path $nvstream 'RemotePlayBridge.java'),
        (Join-Path $nvstream 'StreamNetworkPath.java'),
        (Join-Path $PSScriptRoot 'RemotePlayBridgeSmoke.java'))
    Invoke-Checked (Join-Path $AndroidSdk 'build-tools/36.0.0/d8.bat') @('--min-api', '21', '--lib',
        $androidJar, '--output', (Join-Path $output 'smoke.jar'),
        (Join-Path $output 'com/limelight/nvstream/RemotePlayBridgeSmoke.class'),
        (Join-Path $output 'com/limelight/nvstream/jni/TailcatNative.class'),
        (Join-Path $output 'com/limelight/nvstream/RemotePlayBridge.class'),
        (Join-Path $output 'com/limelight/nvstream/StreamNetworkPath.class'),
        (Join-Path $output 'com/limelight/nvstream/StreamNetworkPath$Observation.class'))
    $apk = Join-Path $MoonlightSource 'app/build/outputs/apk/nonRoot/debug/app-nonRoot-debug.apk'
    $zip = [IO.Compression.ZipFile]::OpenRead($apk)
    try {
        foreach ($library in @('libmoonlight-core.so', 'libtailcat.so')) {
            $entry = $zip.GetEntry("lib/arm64-v8a/$library")
            if (!$entry) { throw "Missing $library in the arm64 APK" }
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $output $library), $true)
        }
    } finally {
        $zip.Dispose()
    }
    Push-Location -LiteralPath $TailcatSource
    try {
        Invoke-Checked $Go @('test', '-count=1', '-v', '-timeout=75s', '-buildvcs=false', '-mod=readonly',
            (Join-Path $PSScriptRoot 'host.go'), (Join-Path $PSScriptRoot 'device_bridge_test.go'))
    } finally {
        Pop-Location
    }
} finally {
    foreach ($name in $original.Keys) {
        [Environment]::SetEnvironmentVariable($name, $original[$name])
    }
}
