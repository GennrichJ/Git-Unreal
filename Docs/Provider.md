# Git-Unreal in the editor

How the Git-Unreal revision control provider behaves in Unreal, and how it's built. It's for designers first, then programmers. For the git and lock machinery underneath, see `Core.md`.

## Using it

Choose **Git-Unreal** as the provider in Revision Control settings.

- **Check Out** locks the asset on the server (a Git LFS lock), so nobody else can change it while you work. It then checks the server for a newer version: if a teammate pushed one, the checkout is refused with "sync before checking out" and the lock is given back. Editing an old version of a binary asset would mean redoing the work.
- **If a checkout fails,** Unreal's own message only names the assets. A notification after it says why, with a button to open the message log.
- **Assets locked by someone else** show the "checked out by other user" icon, with their name in the tooltip. You can't check them out or delete them.
- **Check In** commits the files listed in the submit window, pushes, and only then releases your locks. It asks the server who holds the locks first, and commits nothing if it can't. If the server has newer commits, yours is merged with them on the server, and your other files stay as they are until you sync. If that fails, your commit stays local and **you keep your locks**; check in again once the problem is fixed. With **Keep Files Checked Out** ticked, the locks stay after the push as well, and new assets are locked for you; a new asset that can't be locked is named in the log. Locks on deleted files are released either way. The push sends the whole branch, so commits you made outside the editor and haven't pushed go with it.
- **View Changes** lists one default changelist: every file you have added, changed, deleted or checked out, or committed without pushing, anywhere in the repository. Untracked files, and files only a teammate has locked, aren't in it.
  - **Submit Changelist** submits all of it, and **Submit Selected Files** only the files you selected. The submit window itself has no checkboxes: Unreal removes them for providers with changelists. **Submit Content** (in the Tools and revision control menus) offers everything Unreal finds to submit.
  - One file that can't be checked in (conflicted, or changed without being checked out) refuses the whole submit, with a message naming it. Submit Content instead leaves such files out.
  - **Revert Files** reverts the selected files, or the whole changelist if none are selected.
  - **Revert Unchanged** releases the locks on the selected files, or the whole changelist, but only on files without changes. Files with changes, unpushed commits or unsaved edits in the editor stay as they are.
- **Data validation blocks a submit.** If Unreal's asset validation reports errors, the Submit button is disabled. The console variable `RevisionControl.FilesValidation.Require 0` turns that into a warning for Submit Content and Submit Selected Files, but not for Submit Changelist.
- **Sync Content** (in the Tools and revision control menus) brings in everything new on the server (git can't sync single files). It refuses if an incoming file has local changes, or is an asset with unsaved changes in the editor. It never overwrites your work and never stashes. Assets the sync updates are reloaded. If a loaded Blueprint (or user-defined struct or enum) is among them, you're asked first: **Sync and Restart Editor** syncs and then restarts the editor, because reloading Blueprints can crash it. Cancel changes nothing. During a play session, or while a lighting or other build is running, a sync that needs a restart or has to reload the open map is refused, and a notification says why. If the editor stays open after such a sync, the replaced assets can't be checked out, added or checked in until you restart it.
- **Revert** copies your version to `Saved/GitUnreal/Backup/<date-time>` before discarding it. New files are deleted or kept according to the editor's "Delete new files on revert" preference; they're backed up either way. Backups are never deleted automatically; delete old ones yourself when the folder gets large.
- Files without the `lockable` attribute (config files, for example) don't need a checkout, as in plain git.
- **Teammates' changes show up on their own.** Every 5 minutes the provider fetches and re-reads the locks in the background, starting shortly after you connect. It never changes your files. If the server can't be reached it tries less often, up to once an hour. **Background Fetch Interval** in **Editor Preferences > Plugins > Git-Unreal** changes the interval, and 0 turns it off. When it's off, newer versions show up only after a check out or a sync.
- **Without a lock server** (no `lfs.url` and no remote to derive one from), lockable files are treated as ordinary files too: no checkout is offered. A checkout that arrives anyway fails, rather than claiming a lock it didn't take.
- **With read-only access** to the repository over SSH, you see who holds which lock, but can't check anything out.
- **If the server has no file locking** but does have an LFS endpoint, checkouts fail with "the server has no Git LFS file locking". The same message can mean your account can't access the repository. If the server really doesn't support locks, remove `lockable` from `.gitattributes`.

## Speed

Measured through the editor provider, against a throwaway repository on Azure DevOps:

| Files | Check out | Revert |
|---|---|---|
| 20 | 0.68 s | 0.66 s |
| 100 | 1.15 s | 1.01 s |
| 300 | 1.71 s | 1.67 s |

In a project with a remote, check out also fetches (about 1 s in a large repository). In that repository: status 0.7 s, history of one asset 0.9 s, check out and revert of one asset 2.6 s and 3.0 s.

## When things fail midway

Covered by the `GitUnreal.Commit.Fault.*` tests (git killed, or the lock server failing, in the middle of an operation):

- **Push fails after the commit:** the commit stays local and you keep your locks. The files show as checked out with no changes ("committed locally but not on the server yet"). Check them in again to push and release the locks. Revert won't release them while the work isn't on the server.
- **The push reached the server but the answer was lost:** reported as failed and the locks are kept (the safe side). Revert then releases them; nothing is lost.
- **Unlocking fails after a successful push:** the check-in succeeds and says which files are still locked. Revert releases them once the server answers.
- **A commit needs a passphrase nobody can type** (signed with an SSH key that isn't in `ssh-agent`): the check-in fails with a message saying to load the key. Nothing is committed and the locks are kept.
- **The fetch during a check out fails:** the checkout is refused, and the locks it took are released.
- **Only some locks were taken:** exactly the locked files are writable; checking out again takes the rest.
- **Sync, revert or commit killed:** local edits are kept, no merge is left half done, a revert's backup is already written, and running the operation again completes it.
- **A leftover `.git/index.lock`** (a crash in the middle of a git command): the error says so. It's never deleted automatically, because a git command elsewhere may be using it; delete it yourself if no git is running.

## Pitfalls

- **Sync covers the whole branch.** When you sync a few assets from the Content Browser, git still updates every file that changed on the server. The provider reloads any loaded asset whose file changed, and refuses the sync if one of them has unsaved changes. If the open map changed, or one of its sublevels, level instances or actors saved as separate files, the whole map is reloaded, so unsaved changes anywhere in it refuse the sync. If an incoming file is itself unsaved, the refusal names it; otherwise it says the map has unsaved changes. If the LFS content of the map or of such an actor is missing, the map isn't reloaded, because the actor would drop out of it; the synced map and actors can't be checked out until you restart the editor. The same goes for any other loaded asset whose content is missing.
- **A check-in while you're behind makes a merge commit** on the server, and leaves you behind, so every further check-in makes another one until you sync. A notification says so each time and offers **Sync Content**, which like the menu entry doesn't sync during a play session. If you click it then, the notification stays open for afterwards.
- **A sync with local unpushed commits makes a merge commit.** You have those after a check-in whose push failed, or after committing outside the editor without pushing.
- **A sync that can't download an LFS file** fails and names it. If that asset is loaded, the editor keeps showing the old version and a warning says so. Run `git lfs pull` and restart the editor before changing it.
- **A renamed asset is two files:** the new one and the deleted one. Check in both.
- **Files outside the repository** can't be checked out, added or checked in. If one is included, the whole operation is refused. The same happens if the project was opened through a path git resolves differently, such as a `subst` drive.
- **Syncing to a specific revision isn't supported.**
- **Changelists:** there is only the default one. The View Changes window still offers New Changelist, Edit Changelist, Move Files and Shelve Files, because a provider can't hide them. They fail with "is not supported by Git-Unreal" and change nothing. So does **Save** in the submit window, which would store the description.
- **Moving files to an uncontrolled changelist** is done by the editor, not the provider. It asks for the lock to be released, which is refused for a file with changes. The file is then listed in both places and stays checked out.

## How it's built (programmers)

- `FGitUnrealProvider` (`GitUnrealProvider.h`) implements `ISourceControlProvider` under the name `Git-Unreal`, which the editor shows in its provider list and saves in each project's settings. Don't change it: projects using it would lose their provider. The editor module registers it as a modular feature.
- Every operation becomes an `FGitUnrealCommand` with a worker (`GitUnrealWorkers.h`). Status reads run on their own thread, `GitUnrealRead`; everything that writes runs in order on `GitUnrealWrite`. A long push therefore never holds up the Content Browser's status updates. Synchronous operations wait in a loop that keeps ticking the provider.
- Workers never touch the provider's cache. They compute `FGitUnrealFileData` (`GitUnrealStatusQuery.cpp`), and `UpdateStates` copies it into the cache on the game thread.
- **The default changelist** (`GitUnrealChangelist.h`) is built from the cache in `Tick`, before the editor is told that states changed. `BelongsInChangelist` decides what's in it.
  - Submit opens a dialog listing the contents, and afterwards calls `Execute` with the changelist but no files. `Execute` then uses the contents as they are, without asking git again. So that this is what the user saw, the contents don't change while a modal dialog is open or a synchronous operation runs; they catch up in the next `Tick`.
  - An unknown changelist, an empty one, or one whose files haven't been read yet is refused. Only check in, revert and revert unchanged accept a changelist without files.
  - The provider keeps a single state object, because the window finds its selection again by the object's address.
- **Menus** (`GitUnrealMenus.cpp`): Unreal only lists changelists if `UsesChangelists` is true, and then hides Submit Content and the submit window's checkboxes. Unreal also has a Sync Content command that no menu lists (5.7), and shows its other sync buttons only to providers with file revisions or snapshots. The plugin adds its own Submit Content and Sync Content entries, and Submit Selected Files in the View Changes window.
- **Status** runs `git status` for the repository, with the commands that don't depend on it running at the same time: the branch refresh, ahead/behind, and the tracked and lockable checks for locked and requested files. In a large repository that's 0.7 s whatever the file count. Files `git status` doesn't list are checked against the index, which is about twice as fast as HEAD and gives the same answer for them. It also reads the lock cache, refreshing it from the server when it's older than 30 s. It also reads the "incoming" files since the last fetch, and the `lockable` attribute. Every changed or locked file is always reported, as well as any file the cache last saw as changed, locked or out of date, so it can go back to clean. A requested folder means "the interesting files under it"; unchanged files aren't listed one by one.
- **Background refresh** (`FGitUnrealBackgroundRefreshWorker`) starts from `Tick` when no other operation is queued or running. It runs on `GitUnrealWrite`, because two fetches at once can fail on each other's ref locks, so a check out started during one waits for it to finish. It also reports the incoming files, which a normal status update doesn't list. It re-reads locks only if the last read worked, so it doesn't open a sign-in window, and its errors go to the log only. The interval comes from `UGitUnrealSettings`, read on every tick, so a change applies at once. It's off for commandlets, unattended runs and tests.
- **The connection** (`FGitUnrealConnection`) holds the repository, lock client, lock manager and workflow. It's created locally in `Init`, with no network access. `Connect` then reads the locks, so a broken sign-in shows up there.
- **Releasing loaded assets during sync:** `FGitWorkflow` calls `BeforeIncomingUpdate` once it knows the incoming files and before it writes anything. The provider then runs on the game thread:
  - Loaded packages among those files that have unsaved changes are returned as "in use", which refuses the sync.
  - Otherwise, if the sync would reload the open map and anything else in it has unsaved changes, the sync is refused with a message that says so, in the log and as a notification. The incoming files have no unsaved changes then, so listing them as "in use" wouldn't say what to save.
  - If a clean one defines types (`ProviderDefinesTypes`), the user is asked to restart. `UPackageTools::ReloadPackages` replaces the class and recompiles everything that uses it, which crashed the editor in 5.7.4 (null read while updating bytecode references). Unattended runs refuse the sync instead.
  - The editor won't restart or change maps during a lighting or other build, and either would end a play session, so a sync that needs one is refused first (`IsEditorBuildRunning`, `IsPlaying`). That covers the Content Browser's Sync, which the editor doesn't disable during play. If a build or play session starts during the sync, the old versions stay loaded, their files count as stale, and a notification explains it.
  - Clean ones are fully loaded and their loaders reset, so Windows lets git replace the files.
  - After the sync, `AfterIncomingUpdate` queues the reload, or the restart, for a later frame, outside the editor's own sync flow. Each sync takes its own list of released packages along: leftovers of a failed sync are never reloaded by the next one. It skips a package whose file is still an LFS pointer. Deleted packages are kept as weak pointers, because reloading collects garbage.
  - A level instance's map and actors are loaded under generated names (`/Temp/...`), so the open map's levels are matched by the file they were loaded from (`GetLoadedPath`). They hold those files open, and `BeforeIncomingUpdate` releases them with the engine's `ResetLoadersForWorldAsset`. It waits for background loading first: otherwise the engine (5.7.4) loads each file again before releasing it, under its own name, and that second copy keeps the file open.
  - A map finds its separately saved actors through the asset registry, which learns of new and deleted files only later. So `AfterIncomingUpdate` rescans the synced actor files before it reloads the map; without that, added actors were missing. The rescan keeps deleted actors that are still loaded, so those are reported with `PackageDeleted`: the engine crashes (5.7.4) if a map lists an actor whose file is gone.
  - Until a restart happens (the user can still cancel it when asked to save), `StaleFiles` holds the replaced files, and `CheckNotStale` refuses to check them out, add them or check them in.
  - **Sync Content reloads packages itself**, even after a refused sync: those named by `FSyncPreview`, or every loaded asset if the provider doesn't support that operation. So the provider supports it and names none. The Content Browser's own Sync entry also reloads, but only shows for providers with `UsesFileRevisions`.
- **History** (up to 100 commits) doesn't use `git log --follow`. In a large repository, `--follow` took 12 s per asset, because it runs rename detection on every commit in the repository. It's also unreliable for LFS files: git compares their short pointer files, which all have the same structure, so it can name an unrelated asset as the origin. Instead, the provider reads the plain history (0.1 s). Where that starts with the file being added, it checks only that commit for a rename and carries on under the old name. An LFS file's rename is followed only when the content is identical (`R100`). Plain history uses git's default simplification, like `git log -- <file>`: it includes merges that changed the file, and leaves out side branches whose change didn't survive the merge.
- **Revert Unchanged** relies on `FGitLockManager::Unlock`, which refuses files with uncommitted or unpushed changes. Git can't see unsaved edits, so the worker first asks the game thread which packages are dirty, and does nothing if it gets no answer.
- **Get** writes a revision with `git cat-file --filters`, so LFS files come out as content rather than pointers. The output streams to disk, because maps can be gigabytes.
- Tests: `GitUnreal.Provider.*` (no commits) and `GitUnreal.Commit.Provider.*` (through `Tools/RunCommitTests.ps1`).
