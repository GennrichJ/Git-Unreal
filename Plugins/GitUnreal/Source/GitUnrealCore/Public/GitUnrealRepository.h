#pragma once

#include "GitUnrealCommon.h"
#include "GitUnrealProcess.h"
#include "GitUnrealStatus.h"

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

struct FGitLfsSshEndpoint;

/** A git or git-lfs version, compared numerically. */
struct GITUNREALCORE_API FGitVersion
{
	int Major = 0;
	int Minor = 0;
	int Patch = 0;

	/** Accepts "git version 2.56.1.windows.2", "git-lfs/3.8.1 (GitHub; ...)" or a bare "2.56.1". */
	static bool Parse(const std::string& Text, FGitVersion& Out);
	bool IsAtLeast(int InMajor, int InMinor, int InPatch = 0) const;
	std::string ToString() const { return GitUnreal::Format("%d.%d.%d", Major, Minor, Patch); }
};

/** Finds git and checks the installed versions. */
class GITUNREALCORE_API FGitLocator
{
public:
	/** Oldest git GitUnreal supports: merge-tree --write-tree needs 2.38. */
	static constexpr int MinGitMajor = 2;
	static constexpr int MinGitMinor = 38;

	/** Oldest git-lfs: the locking API and `git lfs env` output we parse. */
	static constexpr int MinLfsMajor = 3;
	static constexpr int MinLfsMinor = 0;

	/**
	 * PreferredPath if it exists, then git on PATH, then the usual install folders. Empty when not found.
	 */
	static std::string FindGit(const std::string& PreferredPath = std::string());

	/**
	 * Mac and Linux: apps started from the Dock or a desktop launcher get a minimal PATH without Homebrew,
	 * so git-lfs (which git looks up on PATH) can't be found. Adds the usual folders. Windows: does nothing.
	 */
	static void AddKnownToolFoldersToPath();

	static bool CheckVersions(const std::string& GitPath, FGitVersion& OutGit, FGitVersion& OutLfs, std::string& OutError);
};

/**
 * One working copy. Thread-safe: commands run from several threads at once. Commands that write the index
 * are serialized (bWritesIndex), since git refuses to run two of them at the same time.
 */
class GITUNREALCORE_API FGitRepository
{
public:
	/** Opens the repository containing AnyPathInRepo (a file or folder). */
	static std::shared_ptr<FGitRepository> Open(const std::string& GitPath, const std::string& AnyPathInRepo, std::string& OutError);

	/** Absolute working-tree root, '/' separators, no trailing slash. */
	const std::string& GetRoot() const { return Root; }
	/** Absolute .git folder (for a linked worktree, its own git dir). */
	const std::string& GetGitDir() const { return GitDir; }
	const std::string& GetGitPath() const { return GitPath; }

	/** Current branch, empty when HEAD is detached. */
	std::string GetBranch() const;

	/** Re-reads the branch and its upstream (after a checkout outside the editor, for example). */
	bool RefreshBranch(std::string& OutError);

	/**
	 * Runs git in the repository root. Adds `-c core.quotepath=false` so non-ASCII paths come back as UTF-8.
	 * bWritesIndex serializes the command with the other index writers.
	 */
	FGitProcessResult RunGit(const std::vector<std::string>& Arguments, bool bWritesIndex = false, double TimeoutSeconds = 0.0) const;

	/**
	 * Runs a git command on many paths without command-line limits: the paths go through stdin
	 * (--pathspec-from-file=- --pathspec-file-nul) and are matched literally (--literal-pathspecs).
	 * Arguments[0] is the subcommand; it must support --pathspec-from-file.
	 */
	FGitProcessResult RunGitWithPaths(const std::vector<std::string>& Arguments, const std::vector<std::string>& RelativePaths, bool bWritesIndex, double TimeoutSeconds = 0.0) const;

	/** Runs git with stdout streamed into OutputFile. */
	FGitProcessResult RunGitToFile(const std::vector<std::string>& Arguments, const std::string& OutputFile, double TimeoutSeconds = 0.0) const;

	FGitProcessResult RunGitWithStdIn(const std::vector<std::string>& Arguments, std::vector<uint8_t> Input, bool bWritesIndex = false, double TimeoutSeconds = 0.0) const;

	/**
	 * `git status` for the whole working copy, untracked files listed one by one. Uses --no-optional-locks so
	 * it never takes the index lock (it can run beside a commit).
	 */
	bool GetStatus(FGitStatusSnapshot& OutSnapshot, std::string& OutError) const;

	/** Of RelativePaths, those with the `lockable` attribute (from .gitattributes). */
	bool GetLockablePaths(const std::vector<std::string>& RelativePaths, FGitPathSet& OutLockable, std::string& OutError) const;

	/**
	 * The LFS API endpoint git-lfs would use (`git lfs env`), honouring lfs.url, remote.*.lfsurl and the
	 * remote's URL. The URL can carry a user name ("https://user@host/..."), which is kept. When it was
	 * derived from an SSH URL, OutSsh says where git-lfs would ask for access; otherwise OutSsh is cleared.
	 */
	bool GetLfsEndpoint(std::string& OutUrl, std::string& OutError, FGitLfsSshEndpoint* OutSsh = nullptr) const;

	/**
	 * The ref locks are created on, as git-lfs does: the upstream's merge ref, else refs/heads/<branch>.
	 * Empty when HEAD is detached.
	 */
	std::string GetLockRefName() const;

	/** branch.<current>.remote and .merge, empty when the branch has no upstream. */
	std::string GetUpstreamRemote() const;
	std::string GetUpstreamMergeRef() const;

	/** HEAD points at a commit (false in a fresh repository). */
	bool HasCommits() const;

	/** At least one remote is configured. */
	bool HasRemotes() const;

	/**
	 * A merge, rebase, cherry-pick or revert is in progress; OutWhat names it ("a merge"). GitUnreal refuses to
	 * commit or sync then, so it never finishes someone's half-done operation by accident.
	 */
	bool IsOperationInProgress(std::string& OutWhat) const;

	/**
	 * Files changed by commits that are on HEAD but on no remote branch: committed locally, not pushed.
	 * Empty without commits or remotes.
	 */
	bool GetUnpushedPaths(FGitPathSet& OutPaths, std::string& OutError) const;

	/** Splits NUL-separated output. Empty items are dropped; nothing is trimmed. */
	static std::vector<std::string> SplitNulSeparated(const std::vector<uint8_t>& Bytes);

	/** `git config --get-urlmatch Key Url`. False when unset. */
	bool GetConfigUrlMatch(const std::string& Key, const std::string& Url, std::string& OutValue) const;

	/** Repository-relative path ('/' separators), empty when AbsolutePath is outside the working copy. */
	std::string ToRelativePath(const std::string& AbsolutePath) const;
	std::string ToAbsolutePath(const std::string& RelativePath) const;

private:
	FGitRepository() = default;

	/** The port in the configured ssh:// URL for this host and path. Empty when there is none. */
	std::string FindSshPort(const std::string& UserAndHost, const std::string& Path) const;

	std::string GitPath;
	std::string Root;
	std::string GitDir;
	std::string Branch;
	std::string UpstreamMergeRef;
	std::string UpstreamRemote;

	mutable std::mutex IndexWriteLock;
	mutable std::mutex BranchLock;
};
