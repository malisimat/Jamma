# Build and Test Guide

For versioned unzip-and-run distribution folders, see [Portable Windows releases](publishing.md).

## Environment

- Windows
- Visual Studio 2026 (version 18) or its Build Tools with the Desktop development with C++ workload and the `v145` toolset. The native projects select `v145` and use `stdcpplatest` for the Debug and Release x64 builds below. [Microsoft C++ toolset reference](https://learn.microsoft.com/en-us/cpp/overview/what-s-new-for-msvc)
- Windows SDK 10.0

## Fresh Setup

Before building, install dependencies with vcpkg from the repository root:

```powershell
vcpkg integrate install
vcpkg install
```

This project uses `vcpkg.json` manifest mode to install dependencies (including Google Test).

Windows builds also compile VST3 hosting support by default via the `vst3sdk` vcpkg dependency declared in `vcpkg.json`.

## Build Rules

1. Use incremental `Build` by default. Avoid `Clean` and `Rebuild` unless necessary.
2. Build only affected projects:
   - `Jamma\src` changes -> `Jamma\Jamma.vcxproj`
   - `JammaLib\src` or `JammaLib\include` changes -> `JammaLib\JammaLib.vcxproj`, then dependents as needed
   - `test\JammaLib_Tests\src` changes -> `test\JammaLib_Tests\JammaLib_Tests.vcxproj`
3. Use solution builds only when project targeting is unclear.
4. For direct `.vcxproj` builds, pass absolute paths and `/p:SolutionDir=<repo-root>\` with exactly one trailing backslash.
5. If you hit `C1041` PDB contention, apply `/FS` and a project-specific `ProgramDataBaseFileName` in the affected project.

Release configurations enable compiler whole-program optimization (`/GL`) for the native projects, and their executable Release link steps are also to use `/LTCG` (Debug unchanged).

`Directory.Build.props` backfills `SolutionDir` and the vcpkg manifest properties when they are unset, but direct project builds should still pass `SolutionDir` explicitly so `.tlog` state stays stable.

Before each build or native test run, read the local `.vscode\tasks.json`. Use the applicable task's absolute MSBuild executable and arguments. The local file records this machine's installation and settings.

## Preferred PowerShell Build Snippet

Set `$msbuild` from the local task once per PowerShell session. Run the line for the project you need with the arguments from that task.

```powershell
$msbuild = "C:\path\to\MSBuild.exe" # Substitute the absolute path from the local task.

$repoRoot = (Get-Location).Path
while (-not (Test-Path (Join-Path $repoRoot "Jamma.sln"))) {
    $parent = Split-Path $repoRoot -Parent
    if ($parent -eq $repoRoot) {
        throw "Could not find Jamma.sln. Start in this repository or set `$repoRoot explicitly."
    }
    $repoRoot = $parent
}

$solutionDirArg = "/p:SolutionDir=$($repoRoot.TrimEnd('\'))\"

& $msbuild (Join-Path $repoRoot "JammaLib\JammaLib.vcxproj") /m /t:Build /p:Configuration=Debug /p:Platform=x64 $solutionDirArg
& $msbuild (Join-Path $repoRoot "Jamma\Jamma.vcxproj") /m /t:Build /p:Configuration=Debug /p:Platform=x64 $solutionDirArg
& $msbuild (Join-Path $repoRoot "test\JammaLib_Tests\JammaLib_Tests.vcxproj") /m /t:Build /p:Configuration=Debug /p:Platform=x64 $solutionDirArg

# Optional: use the solution only when target selection is unclear.
# & $msbuild (Join-Path $repoRoot "Jamma.sln") /m /t:Build /p:Configuration=Debug /p:Platform=x64 /p:VcpkgEnableManifest=true
```

## Running Tests

Use the local test task or build and run the native tests with `$msbuild` set from that task.

```powershell
$repoRoot = (Get-Location).Path
while (-not (Test-Path (Join-Path $repoRoot "Jamma.sln"))) {
    $parent = Split-Path $repoRoot -Parent
    if ($parent -eq $repoRoot) {
        throw "Could not find Jamma.sln. Start in this repository or set `$repoRoot explicitly."
    }
    $repoRoot = $parent
}

$solutionDirArg = "/p:SolutionDir=$($repoRoot.TrimEnd('\'))\"

& $msbuild (Join-Path $repoRoot "test\JammaLib_Tests\JammaLib_Tests.vcxproj") /m /t:Build /p:Configuration=Debug /p:Platform=x64 $solutionDirArg
& (Join-Path $repoRoot "test\JammaLib_Tests\bin\x64\Debug\JammaLib_Tests.exe")
```

You can run a specific test by passing its GoogleTest filter.

```powershell
$repoRoot = (Get-Location).Path
while (-not (Test-Path (Join-Path $repoRoot "Jamma.sln"))) {
    $parent = Split-Path $repoRoot -Parent
    if ($parent -eq $repoRoot) {
        throw "Could not find Jamma.sln. Start in this repository or set `$repoRoot explicitly."
    }
    $repoRoot = $parent
}

& (Join-Path $repoRoot "test\JammaLib_Tests\bin\x64\Debug\JammaLib_Tests.exe") --gtest_filter="SuiteName.TestName"
```

## VS Code Tasks

The default F5 configuration, `Launch Jamma (Debug x64)`, runs the incremental
`Build Solution (Debug x64)` task first. This keeps the x64 Debug `Jamma.exe`
current with all source and library changes before debugging.

`.vscode\tasks.json` is ignored by git so each developer can keep local tweaks. To bootstrap a local copy from the tracked starter:

```powershell
New-Item -ItemType Directory -Force .vscode | Out-Null
Copy-Item doc\vscode-tasks.example.json .vscode\tasks.json
```

Starter content lives in [vscode-tasks.example.json](vscode-tasks.example.json). Replace its `C:\path\to\MSBuild.exe` placeholders with the MSBuild executable installed on that machine.

## Runtime files

The app and native test builds copy resources and the x64 configuration's vcpkg runtime DLLs to their executable output directories. The native test build also copies GoogleTest DLLs. [Shared runtime targets](../Jamma.Runtime.targets)

## Troubleshooting

- **Google Test missing headers/libraries**: Verify `vcpkg integrate install`, `vcpkg install`, and that `vcpkg_installed\` contains `gtest`.
- **`MSB6001` says `Path` and `PATH` were both added**: The invoking process has duplicate case-insensitive environment-variable names. MSBuild may start normally, then fail while launching `CL.exe`. Run this preflight and the task's direct absolute-MSBuild command together in one PowerShell command. It changes only that process and its children; do not edit the user or machine environment, or wrap the build with `cmd.exe /c`, `Start-Process`, or an outer `ProcessStartInfo` launch:

```powershell
$pathKeys = @([Environment]::GetEnvironmentVariables('Process').Keys |
    Where-Object { $_ -ieq 'PATH' })
if ($pathKeys.Count -gt 1) {
    $env:PATH = $null
}
if ((@([Environment]::GetEnvironmentVariables('Process').Keys |
    Where-Object { $_ -ieq 'PATH' })).Count -ne 1) {
    throw "Expected exactly one process Path variable before building."
}

# Invoke the applicable task's absolute MSBuild executable directly here.
```

- **`C1902` or `LNK1101` reports a PDB mismatch**: Check that MSBuild and the selected C++ toolset come from the expected Visual Studio installation. For a temporary Debug x64 workaround, build in a fresh PowerShell process with `$env:_CL_ = '/Z7'` and `$env:_LINK_ = '/DEBUG:NONE'`. For direct project builds, append `/p:IntDir=obj\pdb-fallback\` for fresh intermediates. Close that process afterward to restore normal debug settings.

- **Silent test failures or crash on startup** can come from stale GoogleTest DLLs in the Debug output folder. Run the Debug x64 test build to refresh the runtime files. You can also copy the Debug DLLs from `vcpkg_installed`.

```powershell
$src = ".\vcpkg_installed\x64-windows\debug\bin"
$dst = ".\test\JammaLib_Tests\bin\x64\Debug"
Copy-Item "$src\gtest.dll"      "$dst\gtest.dll"      -Force
Copy-Item "$src\gtest_main.dll" "$dst\gtest_main.dll" -Force
```
