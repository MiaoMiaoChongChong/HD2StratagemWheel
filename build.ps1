#Requires -Version 5.1
param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [switch]$Asan
)

$ErrorActionPreference = "Stop"
$RootDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $RootDir $(if ($Asan) { "build-asan" } else { "build" })
$ThirdPartyDir = Join-Path $RootDir "third_party"

# 1. Ensure pinned third-party dependencies are present
$JsonPath = Join-Path $ThirdPartyDir "nlohmann\json.hpp"
if (-not (Test-Path $JsonPath)) {
    Write-Host "[deps] Downloading nlohmann/json v3.11.3..."
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $JsonPath) | Out-Null
    Invoke-WebRequest -Uri "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp" -OutFile $JsonPath -UseBasicParsing -TimeoutSec 30
}

$Wv2Dir = Join-Path $ThirdPartyDir "webview2"
$Wv2Header = Join-Path $Wv2Dir "build\native\include\WebView2.h"
$Wv2Lib = Join-Path $Wv2Dir "build\native\x64\WebView2LoaderStatic.lib"
if (-not ((Test-Path $Wv2Header) -and (Test-Path $Wv2Lib))) {
    Write-Host "[deps] Downloading Microsoft.Web.WebView2 1.0.2903.40..."
    New-Item -ItemType Directory -Force -Path $Wv2Dir | Out-Null
    $zipPath = Join-Path $Wv2Dir "webview2.zip"
    Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.2903.40" -OutFile $zipPath -UseBasicParsing -TimeoutSec 60
    Expand-Archive -Path $zipPath -DestinationPath $Wv2Dir -Force
    Remove-Item $zipPath -Force -ErrorAction SilentlyContinue
}

# 2. Locate Visual Studio vcvars64.bat (vswhere first, then common install paths)
$vcvars = $null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsRoot = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($vsRoot) {
        $cand = Join-Path $vsRoot "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $cand) { $vcvars = $cand }
    }
}
if (-not $vcvars) {
    $vcvarsCandidates = @(
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        "D:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "D:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    )
    $vcvars = $vcvarsCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
}
if (-not $vcvars) {
    throw "vcvars64.bat not found. Install Visual Studio 2022 Desktop development with C++."
}

# 3. Locate Windows 10/11 SDK
$sdkRoots = @(
    "C:\Program Files (x86)\Windows Kits\10",
    "D:\Windows Kits\10"
)
$sdkRoot = $null
$sdkVer = $null
foreach ($root in $sdkRoots) {
    $incBase = Join-Path $root "Include"
    if (Test-Path $incBase) {
        $latest = Get-ChildItem $incBase -Directory | Sort-Object Name -Descending | Select-Object -First 1
        if ($latest -and (Test-Path (Join-Path $root "Lib\$($latest.Name)\um\x64\user32.lib"))) {
            $sdkRoot = $root
            $sdkVer = $latest.Name
            break
        }
    }
}
if (-not $sdkRoot) {
    throw "Windows 10/11 SDK (um/x64/user32.lib) not found."
}

$incAdd = "$sdkRoot\Include\$sdkVer\ucrt;$sdkRoot\Include\$sdkVer\um;$sdkRoot\Include\$sdkVer\shared;$sdkRoot\Include\$sdkVer\winrt"
$libAdd = "$sdkRoot\Lib\$sdkVer\ucrt\x64;$sdkRoot\Lib\$sdkVer\um\x64"
$binAdd = "$sdkRoot\bin\$sdkVer\x64"

Write-Host "[build] vcvars : $vcvars"
Write-Host "[build] WinSDK : $sdkRoot ($sdkVer)"
Write-Host "[build] Config : $Config$(if ($Asan) { ' (ASan Regression Suite)' } else { '' })"

$acp = [System.Text.Encoding]::Default.CodePage
if ($Asan) {
    $swBuild = [System.Diagnostics.Stopwatch]::StartNew()
    $cmdBuild = "chcp $acp >nul && call `"$vcvars`" >nul && set `"INCLUDE=!INCLUDE!;$incAdd`" && set `"LIB=!LIB!;$libAdd`" && set `"PATH=!PATH!;$binAdd`" && cmake -S `"$RootDir`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Config -DHD2_ENABLE_ASAN=ON && cmake --build `"$BuildDir`" --target HD2RegressionTests"
    cmd /v:on /c $cmdBuild
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
    $swBuild.Stop()
    Write-Host ("[asan] Build OK in {0:F2}s -> {1}" -f $swBuild.Elapsed.TotalSeconds, (Join-Path $BuildDir "HD2RegressionTests.exe"))

    $swRun = [System.Diagnostics.Stopwatch]::StartNew()
    $cmdRun = "chcp $acp >nul && call `"$vcvars`" >nul && `"$BuildDir\HD2RegressionTests.exe`""
    cmd /v:on /c $cmdRun
    $runExit = $LASTEXITCODE
    $swRun.Stop()
    Write-Host ("[asan] Tests finished in {0:F2}s (exit={1})" -f $swRun.Elapsed.TotalSeconds, $runExit)
    exit $runExit
}

$cmd = "chcp $acp >nul && call `"$vcvars`" >nul && set `"INCLUDE=!INCLUDE!;$incAdd`" && set `"LIB=!LIB!;$libAdd`" && set `"PATH=!PATH!;$binAdd`" && cmake -S `"$RootDir`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Config && cmake --build `"$BuildDir`""

cmd /v:on /c $cmd
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

$exe = Join-Path $BuildDir "HD2StratagemWheel.exe"
Write-Host "[build] OK -> $exe"
