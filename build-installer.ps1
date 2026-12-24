<#
Builds the installer: dist\GameMonitorSetup-<version>.exe

  .\build-installer.ps1                   build with the version in the VERSION file
  .\build-installer.ps1 -Version 0.4.0    set a new version first, then build
  .\build-installer.ps1 -Install          build, then start the installer

Needs Visual Studio 2022 with C++. The finished installer needs nothing.
#>
param([string]$Version, [switch]$Install)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$build = Join-Path $root 'build'
$logs = Join-Path $root 'logs'
$versionFile = Join-Path $root 'VERSION'

function Write-Step($text) { Write-Host "`n== $text" -ForegroundColor Cyan }

function Invoke-Tool($exe, [string[]]$arguments, $what) {
    # Out-Host keeps the output on screen and in build.log.
    & $exe @arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit code $LASTEXITCODE). See the messages above." }
}

function Find-BuildTools {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $found = $null
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -products * -version '[17.0,)' -format json `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 | ConvertFrom-Json | Select-Object -First 1
    }
    if (-not $found) {
        throw "Visual Studio 2022 or later with 'Desktop development with C++' is needed. Install it with:`n" +
              "  winget install Microsoft.VisualStudio.2022.BuildTools --override `"--passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended`""
    }
    $cmake = Join-Path $found.installationPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    if (-not (Test-Path $cmake)) {
        $command = Get-Command cmake -ErrorAction SilentlyContinue
        if (-not $command) { throw "CMake is missing. Install it with:  winget install Kitware.CMake" }
        $cmake = $command.Source
    }
    $generators = @{ '17' = 'Visual Studio 17 2022'; '18' = 'Visual Studio 18 2026' }
    $major = $found.installationVersion.Split('.')[0]
    if (-not $generators[$major]) { throw "This script does not know Visual Studio version $major yet." }
    [pscustomobject]@{ Path = $found.installationPath; Name = $found.displayName; CMake = $cmake; Generator = $generators[$major] }
}

New-Item -ItemType Directory -Force $logs | Out-Null
Start-Transcript -Path (Join-Path $logs 'build.log') -Force | Out-Null
try {
    if ($Version) {
        if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw "A version looks like 1.2.3, not '$Version'." }
        Set-Content $versionFile $Version -Encoding ASCII
    }
    $Version = (Get-Content $versionFile -TotalCount 1).Trim()
    $setup = Join-Path $root "dist\GameMonitorSetup-$Version.exe"
    Write-Host "Game Monitor $Version"

    Write-Step 'Looking for build tools'
    $tools = Find-BuildTools
    Write-Host "$($tools.Name): $($tools.Path)"

    Write-Step 'Building'
    Invoke-Tool $tools.CMake @('-S', $root, '-B', $build, '-G', $tools.Generator, '-A', 'x64',
        "-DCMAKE_GENERATOR_INSTANCE=$($tools.Path)") 'Preparing the build'
    Invoke-Tool $tools.CMake @('--build', $build, '--config', 'Release', '--parallel') 'The build'

    Write-Step 'Running unit tests'
    $release = Join-Path $build 'Release'
    Invoke-Tool (Join-Path $release 'UnitTests.exe') @() 'Unit tests'
    $built = (Get-Item $setup).VersionInfo.ProductVersion
    if ($built -ne $Version) { throw "The setup file says version $built instead of $Version." }

    Write-Host "`nInstaller ready: $setup" -ForegroundColor Green
    if ($Install) { Start-Process $setup "/logs `"$logs`"" }
}
catch {
    Write-Host "`nFAILED: $_" -ForegroundColor Red
    Write-Host "The full output is in $(Join-Path $logs 'build.log')"
    exit 1
}
finally {
    Stop-Transcript | Out-Null
}
