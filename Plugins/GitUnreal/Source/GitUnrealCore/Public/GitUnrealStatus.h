#pragma once

#include "GitUnrealCommon.h"

#include <string>
#include <vector>

/** Kind of entry in `git status --porcelain=v2`. */
enum class EGitStatusEntryKind : uint8_t
{
	Changed,   // "1": ordinary change
	Renamed,   // "2": rename or copy (OriginalPath is set)
	Unmerged,  // "u": merge conflict
	Untracked, // "?"
	Ignored,   // "!"
};

/** One file from `git status --porcelain=v2 -z`. */
struct FGitStatusEntry
{
	EGitStatusEntryKind Kind = EGitStatusEntryKind::Changed;

	/** Repository-relative path with '/' separators, exactly as git printed it (case preserved). */
	std::string Path;

	/** For renames and copies: the path the file came from. */
	std::string OriginalPath;

	/**
	 * Index (staged) and worktree states, one character each, as in `git status`:
	 * '.' unmodified, 'M' modified, 'T' type changed, 'A' added, 'D' deleted, 'R' renamed, 'C' copied,
	 * 'U' updated but unmerged. Untracked and ignored entries use '?' and '!' for both.
	 */
	char IndexState = '.';
	char WorktreeState = '.';

	/** True when the entry is a submodule (the <sub> field does not start with 'N'). */
	bool bSubmodule = false;

	bool IsConflicted() const { return Kind == EGitStatusEntryKind::Unmerged; }
	bool IsStaged() const { return IndexState != '.' && IndexState != '?' && IndexState != '!'; }
	bool IsModifiedInWorktree() const { return WorktreeState != '.' && WorktreeState != '?' && WorktreeState != '!'; }
};

/** Branch information from the `# branch.*` headers (needs --branch). */
struct FGitBranchStatus
{
	/** Commit id of HEAD, empty before the first commit. */
	std::string HeadCommit;

	/** Current branch name, empty when HEAD is detached. */
	std::string Branch;
	bool bDetached = false;

	/** Upstream, for example "origin/main". Empty when the branch has none. */
	std::string Upstream;

	/** Commits ahead of / behind the upstream. Only valid when bHasAheadBehind. */
	int Ahead = 0;
	int Behind = 0;
	bool bHasAheadBehind = false;
};

struct FGitStatusSnapshot
{
	FGitBranchStatus Branch;
	std::vector<FGitStatusEntry> Entries;
};

class GITUNREALCORE_API FGitStatusParser
{
public:
	/**
	 * Parses the raw stdout of `git status --porcelain=v2 -z [--branch]`.
	 * Fails on anything it does not understand rather than guessing, so a format surprise can never be
	 * mistaken for "nothing changed".
	 */
	static bool Parse(const std::vector<uint8_t>& Output, FGitStatusSnapshot& OutSnapshot, std::string& OutError);
};
