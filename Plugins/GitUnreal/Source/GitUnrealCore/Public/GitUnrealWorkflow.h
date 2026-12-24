#pragma once

#include "GitUnrealCommon.h"
#include "GitUnrealLockManager.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

class FGitRepository;

/**
 * Called by Sync after the incoming files are known and before anything is written, unless local changes already
 * refuse the sync. It may ask the user something: local changes are checked again afterwards.
 * The editor uses it to release file handles of loaded assets about to change, and returns the files that
 * must not be overwritten (assets with unsaved changes) in OutInUse. Returning false cancels the sync.
 * Runs on the calling (worker) thread; marshal to the UI thread inside if needed.
 */
using FGitBeforeIncomingUpdate = std::function<bool(const std::vector<std::string>& IncomingPaths, std::vector<std::string>& OutInUse, std::string& OutError)>;

/**
 * Called after a sync wrote incoming files (for example to reload assets), also if the sync then failed. After a
 * failure some of them may lack their LFS content: check with IsLfsPointerFile before loading one. Worker thread.
 */
using FGitAfterIncomingUpdate = std::function<void(const std::vector<std::string>& UpdatedPaths)>;

struct FGitWorkflowSettings
{
	/** Revert copies files here before touching them, one timestamped folder per revert. Required for Revert. */
	std::string BackupRoot;

	/** Time limit for fetch and push. 0 = none (large LFS uploads can take a long time). */
	double NetworkTimeoutSeconds = 0.0;

	/** Optional, see FGitBeforeIncomingUpdate. */
	FGitBeforeIncomingUpdate BeforeIncomingUpdate;

	/** Optional, see FGitAfterIncomingUpdate. */
	FGitAfterIncomingUpdate AfterIncomingUpdate;
};

struct FGitWorkflowResult
{
	bool bSucceeded = false;

	/** Why it stopped or what went wrong. Empty on success. */
	std::string Error;

	/** The files that caused a refusal (dirty, locked by someone else, not at head, ...). */
	std::vector<std::string> BlockingPaths;

	/** Notes for the user about what happened, in order. */
	std::vector<std::string> Messages;

	/** Lock or unlock results, when the operation locked or unlocked. */
	std::vector<FGitLockOpResult> LockResults;

	/** Revert: the folder holding the backups. */
	std::string BackupFolder;

	/** Check-in: the commit made (full id). Set as soon as it exists, even if the push then fails. */
	std::string CommitId;

	/** Check-in: true once the commit is on the server. */
	bool bPushed = false;

	/** Check-in: the server had newer commits, which our files on disk don't have yet. A sync brings them. */
	bool bServerHasNewer = false;
};

/**
 * The multi-step operations, with the guards that keep them from losing work:
 *
 * - CheckOut locks, then refuses files changed on the server since our copy and gives their locks back.
 * - Revert backs files up before restoring them, keeps reverted new files on disk, then unlocks.
 * - CheckIn commits only the given files (git's own temporary index, `commit --only`), refuses lockable
 *   files we don't hold (asking the server first), refuses to push without the git-lfs pre-push hook, and unlocks only after the
 *   push succeeded (or keeps the locks, if asked to). It never changes files on disk, even when the server moved on.
 * - Sync never stashes and never overwrites: it refuses when an incoming file is changed locally or in use,
 *   and checks afterwards that no LFS pointer file was left in place of content.
 *
 * Every call blocks and runs git; call them off any UI thread. LockManager may be null when the
 * repository doesn't use locking. Paths are compared ignoring case (see FGitPathSet).
 */
class GITUNREALCORE_API FGitWorkflow
{
public:
	FGitWorkflow(std::shared_ptr<FGitRepository> InRepository, std::shared_ptr<FGitLockManager> InLockManager, const FGitWorkflowSettings& InSettings);

	/**
	 * Locks files for editing. With bFetchFirst, fetches and refuses (BlockingPaths) files whose server
	 * version differs from ours, because editing an old version of a binary file means redoing the work.
	 * Without it, the check uses the last fetch. The fetch comes after locking: nobody can push a new version of a
	 * file we hold the lock on, so what it finds stays true. If the checkout is refused, or the fetch fails, the
	 * locks it took are given back.
	 */
	FGitWorkflowResult CheckOut(const std::vector<std::string>& RelativePaths, bool bFetchFirst);

	/**
	 * Discards local changes to the files, after copying every affected file into a new folder under
	 * BackupRoot. Modified, deleted and renamed files go back to HEAD. Added files are unstaged and stay on
	 * disk. Untracked files are left alone. Then our locks on the files are released.
	 */
	FGitWorkflowResult Revert(const std::vector<std::string>& RelativePaths);

	/**
	 * Commits exactly these files with Message (a rename is two files: the new one and the deleted one), pushes to the upstream
	 * branch, then releases our locks on them. If the push is rejected because the server moved on, it merges
	 * with the server's commits without touching our branch, index or files, and pushes that merge; our branch
	 * is then behind until the next Sync. If the push fails, or the merge conflicts, the commit stays local
	 * and every lock is kept.
	 *
	 * With bKeepCheckedOut, our locks stay after the push too, and new lockable files are locked. Files the
	 * check-in deleted are released either way. A new file that can't be locked is reported in Messages; the
	 * check-in still succeeded.
	 */
	FGitWorkflowResult CheckIn(const std::vector<std::string>& RelativePaths, const std::string& Message, bool bKeepCheckedOut = false);

	/**
	 * Fetches and brings the branch up to date with its upstream: fast-forward, or a merge when there are
	 * local commits. Refuses, changing nothing, when an incoming file has local changes or is in PathsInUse
	 * (files the editor has loaded and modified). A conflict aborts the merge and leaves everything as it was.
	 */
	FGitWorkflowResult Sync(const std::vector<std::string>& PathsInUse);

	/**
	 * `git fetch <upstream remote>`. With bUnattended (a fetch nobody asked for), git shows no sign-in window
	 * and stops after 30 seconds.
	 */
	bool Fetch(std::string& OutError, bool bUnattended = false);

	/** Files that differ between our merge base and the upstream branch (as of the last fetch). */
	bool GetIncomingPaths(FGitPathSet& OutPaths, std::string& OutError) const;

	/** The file on disk is a Git LFS pointer: its content hasn't been downloaded. */
	bool IsLfsPointerFile(const std::string& RelativePath) const;

private:
	bool CheckUpstream(std::string& OutError) const;
	bool CheckLfsPrePushHook(std::string& OutError) const;
	/** Pushes Commit (HEAD or a commit id) to the upstream branch. */
	bool Push(std::string& OutError, bool& bOutRejectedAsStale, const std::string& Commit = "HEAD");
	/**
	 * Makes a commit that merges HEAD with the upstream (as of the last fetch). Only adds objects to the repository:
	 * HEAD, the index and the working tree stay as they are. On a conflict, OutConflicts names the files.
	 */
	bool CreateUpstreamMerge(std::string& OutCommitId, std::vector<std::string>& OutConflicts, std::string& OutError);
	/**
	 * Merges the upstream while files are staged, which `git merge` refuses. The merge commit is built without
	 * the index or working tree, then fast-forwarded to, which keeps staged and local changes to other files.
	 */
	bool MergeUpstreamKeepingStaged(std::vector<std::string>& OutConflicts, std::string& OutError);

	std::shared_ptr<FGitRepository> Repository;
	std::shared_ptr<FGitLockManager> LockManager;
	FGitWorkflowSettings Settings;
};
