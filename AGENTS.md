# AGENTS.md

Guide for coding agents and contributors working on Git-Unreal, a Git and Git LFS revision control plugin for Unreal Engine. `README.md` covers installation and use.

## Rules

- **Commit tests:** agents may run `Tools/RunCommitTests.ps1`, which commits and pushes only to throwaway repositories. Don't set `GITUNREAL_TEST_COMMITS` any other way, and never commit or push in this repository.
- **Never weaken a guard that protects the user's work.** When state is unknown, refuse the operation and keep the locks. `Docs/Core.md` lists the guards under `FGitWorkflow` and `FGitLockManager`.
- **Never run `gitunreal bench` against a real project.** It takes real locks on the server.
- Read `Docs/Core.md` before changing the core, and `Docs/Provider.md` before changing the editor module. Update them when behavior changes.

## Names

The project is Git-Unreal. Text people see uses that name, including the provider name in the editor. In code, where a dash isn't allowed, it is `GitUnreal`: the plugin, its modules and the test names. The command-line tool is `gitunreal`.

## Layout

- `Plugins/GitUnreal/`: the plugin, and the only part that ships to Unreal users.
  - `Source/GitUnrealCore/`: runs git, reads status, and handles LFS locks, credentials and the check-in/sync/revert workflow. Plain C++ with no Unreal dependency, except `GitUnrealCoreModule.cpp` and `GitUnrealCore.h`.
  - `Source/GitUnrealEditor/`: the editor's revision control provider and its automation tests. `Private/Tests/` also holds the test helpers the core tests use. Releases leave that folder out, so nothing outside it may include from it.
- `CMakeLists.txt`: builds the core, its tests and the command-line tool without Unreal.
- `Tests/Core/`: core tests.
- `Tools/Cli/`: the `gitunreal` command-line tool.
- `GitUnrealDev.uproject`, `Source/`, `Config/`: a minimal host project for building and testing the plugin. Not shipped.
- `Docs/`: how the core works (`Core.md`) and how the provider behaves and is built (`Provider.md`).

## Build and test the core

Needs Windows, Visual Studio 2022 or 2026 (C++ workload), CMake 3.20 or newer (Visual Studio's bundled copy works), git 2.38 or newer and git-lfs 3.0 or newer. The CMake build stops with an error on other platforms.

```
cmake -S . -B build -A x64
cmake --build build --config Release
build\Release\GitUnrealTests.exe
```

Pass part of a test name to filter. `--list` lists tests and `--verbose` prints more output.

The tests run real git in throwaway repositories under `%TEMP%/GitUnrealTests` (or `$GITUNREAL_TEST_ROOT`) and use an in-process mock of the LFS locking API. They never contact a real server.

## Build and test the plugin

Needs Unreal Engine 5.7 and the MSVC 14.44 build tools. Visual Studio 2026 doesn't install those by default: add the component `Microsoft.VisualStudio.Component.VC.14.44.17.14.x86.x64`. Unreal then picks them by itself; the build log's `Compiler:` line shows which version it used. `GitUnrealEditor.Build.cs` refuses 14.52: a plugin built with it crashes the editor in `RegisterModularFeature`, because that compiler converts the provider to its empty base class `IModularFeature` at a different offset than the engine expects.

From the repository root, in a Command Prompt:

```
"C:\Program Files\Epic Games\UE_5.7\Engine\Build\BatchFiles\Build.bat" GitUnrealDevEditor Win64 Development "%CD%\GitUnrealDev.uproject" -rocket
"C:\Program Files\Epic Games\UE_5.7\Engine\Binaries\Win64\UnrealEditor-Cmd.exe" "%CD%\GitUnrealDev.uproject" -ExecCmds="Automation RunTests GitUnreal" -TestExit="Automation Test Queue Empty" -unattended -nullrhi
```

`Build.bat` uses the .NET that comes with the engine. Running `UnrealBuildTool.exe` directly needs .NET 8 installed.

Results are written to `Saved/Logs/GitUnrealDev.log`; look for `Test Completed`.

A core change must pass both builds: CMake treats warnings as errors, and Unreal compiles the same files with exceptions off.

## Commit tests

The `GitUnreal.Commit.*` tests commit and push, to throwaway repositories only. They skip unless `GITUNREAL_TEST_COMMITS=1`, so a normal run doesn't cover them. Run them with:

```
powershell -ExecutionPolicy Bypass -File Tools/RunCommitTests.ps1
```

The script builds and runs both the core and editor tests, then prints a summary. Options:

- `-NoBuild` skips the builds.
- `-SkipCore` or `-SkipEditor` skips one half.
- `-Filter GitUnreal` runs the whole suite instead of only the commit tests.

To try Sync and Restart Editor by hand, a person runs `Tools/SyncTrial.ps1`. It sets up a throwaway project under `Saved/SyncTrial`, and commits there.

Put any test that needs history (check-in, sync, revert) under `GitUnreal.Commit` and start it with `SkipUnlessCommitsAllowed`. If you change check-in, sync or revert, run these tests, or say that they still need to be run.

In GitHub Actions the core half always runs, for every push, pull request and release, and a skipped test fails the job. The editor half needs Unreal, so only the script runs it.

## Core conventions

- C++20 and std types only. Convert to and from `FString` in the editor module (`GitUnrealConversions.h`).
- Strings are UTF-8 `std::string`, and paths use `/`. Convert to UTF-16 only at Windows API calls.
- Never throw. Use the standard library's non-throwing forms, such as the `std::error_code` overloads in `<filesystem>`, and `ParseInt` instead of `std::stoi`.
- Compare repository paths with `FGitPathSet` and `TGitPathMap`, which ignore case. Lock paths are case-sensitive on the server.
- Pass file paths to git through stdin (`--pathspec-from-file`) wherever the command supports it.
- Judge git by its exit code, not by whether it wrote to stderr.
- Core calls block. Keep them off the game thread.

## Releases

1. Set `VersionName` in `Plugins/GitUnreal/GitUnreal.uplugin`.
2. A person runs `Tools/RunCommitTests.ps1 -Filter GitUnreal` on Windows, on the commit to be released, and every test passes. GitHub Actions can't build or test the editor module.
3. A person pushes a matching tag, `v<version>`.

`.github/workflows/release.yml` then checks the version, builds and tests the core (commit tests included), and publishes a GitHub release with `Git-Unreal-<version>-Plugin.zip` (plugin source, without its automation tests) and `gitunreal-<version>-win64.zip` (command-line tool).

`README.md` is copied into the plugin zip, so its links must be absolute URLs.
