<#
.SYNOPSIS
Runs the GitUnreal tests that create commits: the core tests (CMake build) and the editor automation tests.

.DESCRIPTION
The GitUnreal.Commit.* tests make commits in throwaway repositories under Saved/GitUnrealTests/<id>,
and push only to throwaway bare repositories next to them. Every repository is deleted when its test
ends. Nothing touches this repository, your projects or any real server.

The tests only run when GITUNREAL_TEST_COMMITS=1 is set, and only this script (and CI on its throwaway
runners) sets it. In other runs they skip. That keeps commits a step a person starts: agents working in
this project may not create commits. On top of that, the test helper refuses to commit or push outside
the tests folder.

First the core tests run (build\Release\GitUnrealTests.exe, built with CMake), then the editor tests.

.PARAMETER Filter
The tests to run. The default is GitUnreal.Commit; use GitUnreal to run the whole suite with commits allowed.

.PARAMETER NoBuild
Skip the CMake build and the build of GitUnrealDevEditor.

.PARAMETER SkipCore
Don't run the core tests.

.PARAMETER SkipEditor
Don't run the editor tests.

.PARAMETER TimeoutMinutes
Stop the test editor if it runs longer than this (default 20). The tests that finished are still reported.

.PARAMETER EngineDir
The engine folder. The default is the UE 5.7 launcher install.

.EXAMPLE
powershell -ExecutionPolicy Bypass -File Tools/RunCommitTests.ps1
#>
param(
    [string]$Filter = "GitUnreal.Commit",
    [switch]$NoBuild,
    [switch]$SkipCore,
    [switch]$SkipEditor,
    [int]$TimeoutMinutes = 20,
    [string]$EngineDir = "C:\Program Files\Epic Games\UE_5.7\Engine"
)

$ErrorActionPreference = "Stop"
$TimedOut = $false
$ProjectDir = Split-Path -Parent $PSScriptRoot
$Project = Join-Path $ProjectDir "GitUnrealDev.uproject"
$Log = Join-Path $ProjectDir "Saved\Logs\GitUnrealDev.log"
$TestRoot = Join-Path $ProjectDir "Saved\GitUnrealTests"
$CoreFailed = $false

function Remove-TestRepositories {
    # A stopped test can't delete its throwaway repositories; do it here (lockable files may be read-only).
    if (Test-Path $TestRoot) {
        foreach ($Folder in Get-ChildItem $TestRoot -Directory -Force) {
            Get-ChildItem $Folder.FullName -Recurse -File -Force | ForEach-Object { $_.IsReadOnly = $false }
            Remove-Item -LiteralPath $Folder.FullName -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

if (-not $SkipCore) {
    $BuildDir = Join-Path $ProjectDir "build"
    if (-not $NoBuild) {
        $CMake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
        if (-not $CMake) {
            $VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
            $Vs = & $VsWhere -latest -property installationPath
            $CMake = Join-Path $Vs "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        }
        Write-Host "Building the core tests (CMake)..."
        if (-not (Test-Path (Join-Path $BuildDir "CMakeCache.txt"))) {
            & $CMake -S $ProjectDir -B $BuildDir -A x64 | Out-Null
        }
        & $CMake --build $BuildDir --config Release --target GitUnrealTests | Select-String -Pattern "error" | ForEach-Object { Write-Host $_ }
        if ($LASTEXITCODE -ne 0) {
            Write-Host "Core build failed." -ForegroundColor Red
            exit 1
        }
    }
    $TestsExe = Join-Path $BuildDir "Release\GitUnrealTests.exe"
    $Matching = @(& $TestsExe --list $Filter)
}
if (-not $SkipCore -and $Matching.Count -eq 0) {
    Write-Host "No core tests match $Filter."
}
elseif (-not $SkipCore) {
    Write-Host "Running core tests matching $Filter with commits allowed (throwaway repositories only)..."
    $env:GITUNREAL_TEST_COMMITS = "1"
    $env:GITUNREAL_TEST_ROOT = $TestRoot
    try {
        & $TestsExe $Filter
        $CoreFailed = $LASTEXITCODE -ne 0
    }
    finally {
        Remove-Item Env:GITUNREAL_TEST_COMMITS -ErrorAction SilentlyContinue
        Remove-Item Env:GITUNREAL_TEST_ROOT -ErrorAction SilentlyContinue
    }
}
if ($SkipEditor) {
    if ($CoreFailed) { exit 1 }
    exit 0
}

if (-not $NoBuild) {
    Write-Host "Building GitUnrealDevEditor..."
    # Not UnrealBuildTool.exe directly: that needs .NET 8 installed, while Build.bat uses the engine's own copy.
    $BuildBat = Join-Path $EngineDir "Build\BatchFiles\Build.bat"
    & $BuildBat GitUnrealDevEditor Win64 Development $Project -rocket | Select-String -Pattern "error|Result:" | ForEach-Object { Write-Host $_ }
    if ($LASTEXITCODE -ne 0) {
        Write-Host "Build failed." -ForegroundColor Red
        exit 1
    }
}

Write-Host "Running $Filter with commits allowed (throwaway repositories only)..."
$env:GITUNREAL_TEST_COMMITS = "1"
try {
    $Editor = Join-Path $EngineDir "Binaries\Win64\UnrealEditor-Cmd.exe"
    $Arguments = "`"$Project`" `"-ExecCmds=Automation RunTests $Filter`" `"-TestExit=Automation Test Queue Empty`" -unattended -nullrhi -nosplash -log"
    $Process = Start-Process -FilePath $Editor -ArgumentList $Arguments -PassThru -WindowStyle Hidden
    if (-not $Process.WaitForExit($TimeoutMinutes * 60 * 1000)) {
        Stop-Process -Id $Process.Id -Force
        Write-Host "The tests ran longer than $TimeoutMinutes minutes; the editor was stopped. Results so far:" -ForegroundColor Red
        $TimedOut = $true
    }
}
finally {
    Remove-Item Env:GITUNREAL_TEST_COMMITS -ErrorAction SilentlyContinue
}

if ($TimedOut) {
    Remove-TestRepositories
}

if (-not (Test-Path $Log)) {
    Write-Host "No log at $Log; the editor may not have started." -ForegroundColor Red
    exit 1
}

$Lines = Get-Content $Log
$Results = $Lines | Select-String -Pattern "Test Completed\. Result=\{(\w+)\}.*Path=\{([^}]+)\}"
$Problems = $Lines | Select-String -Pattern "LogAutomationController: (Error|Warning): "

if ($Results.Count -eq 0) {
    Write-Host "No tests ran. Check the filter, or look in $Log." -ForegroundColor Red
    exit 1
}

$Failed = 0
if ($TimedOut) { $Failed++ }
foreach ($Result in $Results) {
    $Outcome = $Result.Matches[0].Groups[1].Value
    $Name = $Result.Matches[0].Groups[2].Value
    if ($Outcome -eq "Success") {
        Write-Host ("  pass  " + $Name) -ForegroundColor Green
    }
    else {
        Write-Host ("  FAIL  " + $Name) -ForegroundColor Red
        $Failed++
    }
}
foreach ($Problem in $Problems) {
    Write-Host ("  " + ($Problem.Line -replace "^.*LogAutomationController: ", "")) -ForegroundColor Yellow
}

Write-Host ("Editor: {0} passed, {1} failed. Full log: {2}" -f ($Results.Count - $Failed), $Failed, $Log)
if ($CoreFailed) { Write-Host "Core tests failed (see above)." -ForegroundColor Red }
if ($Failed -gt 0 -or $CoreFailed) { exit 1 }
exit 0
