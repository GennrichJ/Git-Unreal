# Git-Unreal

Git and Git LFS revision control for Unreal Engine, with fast file locking. Check out, check in, sync and revert assets from the Unreal Editor, with LFS locks to stop two people from editing the same binary asset.

- **Fast locking.** Lock requests are sent in parallel. Checking out 300 files took under 2 seconds in our tests against Azure DevOps.
- **Safe check-ins.** Only the files you submit are committed, and locks are released only after the push succeeds.
- **Safe syncs.** A sync that would overwrite local changes or unsaved assets is refused. Nothing is ever stashed.
- **Reverts you can undo.** Your version of each file is backed up before it is discarded.
- **Uses your existing Git setup.** It runs your installed `git` and `git-lfs`, and signs in through your Git credential helper.

## Requirements

- Windows 64-bit
- Unreal Engine 5.7
- Visual Studio 2022 or 2026 with the C++ workload (the plugin is distributed as source). Visual Studio 2026 also needs the **MSVC v143 14.44** C++ x64/x86 build tools, from **Individual components** in its installer. The plugin refuses to build with Visual Studio 2026's default compiler (14.52), because the editor would crash at startup.
- [Git](https://git-scm.com/) 2.38 or newer and [Git LFS](https://git-lfs.com/) 3.0 or newer
- For locking, a Git server that supports the [Git LFS locking API](https://github.com/git-lfs/git-lfs/blob/main/docs/api/locking.md)

## Installation

1. Download `Git-Unreal-<version>-Plugin.zip` from the [Releases page](https://github.com/GennrichJ/Git-Unreal/releases) and extract it into your project's `Plugins` folder, so that you have `Plugins/GitUnreal/GitUnreal.uplugin`. You can also copy `Plugins/GitUnreal` from this repository.
2. Open the project and let Unreal build the plugin if it asks. If it can't, build the project from Visual Studio.
3. Open the **Revision Control** menu, choose **Connect to Revision Control**, and select **Git-Unreal** as the provider.

The plugin is enabled by default, but does nothing to your repository until you select it as the provider. To turn it off for a project, disable **Git-Unreal** under **Edit > Plugins**.

## Setting up your repository

Your project must be in a Git repository, on a branch that tracks a remote branch. Run this once on each machine:

```
git lfs install
```

Mark the file types that need a lock as `lockable` in `.gitattributes`, and commit the file:

```
*.uasset filter=lfs diff=lfs merge=lfs -text lockable
*.umap   filter=lfs diff=lfs merge=lfs -text lockable
```

Files without the `lockable` attribute, such as source code and config files, can be edited without a checkout.

Locking works with both HTTPS and SSH remotes. With SSH, Git-Unreal signs in the way Git LFS does, using your SSH key. If the server doesn't support that, it uses your Git credential helper instead.

## Using it

| Action | What it does |
|---|---|
| **Check Out** | Locks the asset on the server. Refused if someone else holds the lock or the server has a newer version. |
| **Check In** | Commits the files listed in the submit window, pushes, then releases your locks (unless you tick **Keep Files Checked Out**). If the push fails, the commit stays local and you keep the locks. The push includes any commits you made outside the editor and haven't pushed yet. |
| **Sync Content** | Updates the whole branch and reloads any assets that changed. If a Blueprint you have loaded changed, it offers to sync and restart the editor instead. In the **Tools** and revision control menus. |
| **Revert** | Backs up your version to `Saved/GitUnreal/Backup/`, discards your changes and releases your locks. Backups are never deleted automatically, so clear out that folder now and then. |
| **Revert Unchanged** | Releases your locks on files you checked out but didn't change. In **View Changes**. |

Assets locked by a teammate are marked in the Content Browser, with the owner's name in the tooltip. Locks and newer versions on the server are checked every 5 minutes in the background. To change the interval or turn this off, go to **Edit > Editor Preferences > Plugins > Git-Unreal**.

The [editor guide](https://github.com/GennrichJ/Git-Unreal/blob/main/Docs/Provider.md) covers each action in detail, including how to recover when something fails partway.

### Limitations

- Locking has been tested against GitHub and Azure DevOps. Other servers with the Git LFS locking API should work, but haven't been tested yet.
- The check for newer versions only covers the branch you're on. If a teammate changed an asset on another branch, you aren't warned.
- Lock requests use the proxy and certificates set up in Windows. Git's own `http.*` settings, such as `http.proxy` and `http.sslCAInfo`, don't apply to them.
- If your SSH key has a passphrase, load the key into `ssh-agent` first. Git-Unreal can't ask for the passphrase, so fetching, pushing and signing commits with that key fail until you do.
- Syncing to a specific revision isn't supported.
- There is one default changelist, listing everything you have changed or checked out. Named changelists, moving files between changelists and shelving aren't supported, although the **View Changes** window still shows those commands.
- The submit window has no checkboxes. To submit only some files, select them in **View Changes** and choose **Submit Selected Files**.

## Command-line tool

`gitunreal` checks a repository and its lock server without starting Unreal. Download `gitunreal-<version>-win64.zip` from the [Releases page](https://github.com/GennrichJ/Git-Unreal/releases).

```
gitunreal status --repo <path>           # summarize and time git status
gitunreal locks  --repo <path> --list    # list LFS locks, yours and other people's
gitunreal bench  --repo <path>           # time locking and unlocking 300 files
```

`status` and `locks` don't change anything. `bench` creates and releases real locks on the server, so use it only with a throwaway repository. Run `gitunreal --help` for all options, or `gitunreal --version` for its version.

## Contributing

Bug reports and pull requests are welcome on [GitHub](https://github.com/GennrichJ/Git-Unreal/issues). For bugs, include your Git server, your git and git-lfs versions, and the relevant part of the editor log.

The core library and command-line tool build with CMake, without Unreal:

```
cmake -S . -B build -A x64
cmake --build build --config Release
build\Release\GitUnrealTests.exe
```

[AGENTS.md](https://github.com/GennrichJ/Git-Unreal/blob/main/AGENTS.md) describes the repository layout, plugin builds, tests and code conventions, for both people and coding agents.

## License

[MIT](https://github.com/GennrichJ/Git-Unreal/blob/main/LICENSE)
