#pragma once

#include "CoreMinimal.h"
#include "GitUnrealRepository.h"
#include <atomic>
#include <memory>

class FGitLfsLockClient;
class FGitLockManager;
class FGitWorkflow;
class FGitUnrealRevision;

DECLARE_LOG_CATEGORY_EXTERN(LogGitUnrealEditor, Log, All);

using FGitUnrealRevisionRef = TSharedRef<FGitUnrealRevision, ESPMode::ThreadSafe>;

/** What git says about a file in the working tree. */
enum class EGitUnrealWorkingState : uint8
{
	Unknown,
	Unchanged,
	Added,
	Modified,
	Deleted,
	Renamed,
	Conflicted,
	Untracked,
	Ignored,
};

/** Everything the editor needs to know about one file. Computed on a worker thread, copied into the cache on the game thread. */
struct FGitUnrealFileData
{
	/** Absolute path, '/' separators. */
	FString Filename;

	EGitUnrealWorkingState State = EGitUnrealWorkingState::Unknown;

	/** Has the `lockable` attribute: read-only until locked, must be checked out before editing. */
	bool bLockable = false;
	bool bLockedByUs = false;
	/** Someone else holds the lock (empty when nobody does). */
	FString LockOwner;

	/** The server has a newer version (as of the last fetch). */
	bool bNotAtHead = false;
	/** In a local commit that hasn't been pushed (a check-in whose push failed). Checking it in pushes it. */
	bool bUnpushed = false;

	/** History, newest first. Only filled when the update asked for it. */
	bool bHasHistory = false;
	TArray<FGitUnrealRevisionRef> History;

	bool IsChanged() const
	{
		return State == EGitUnrealWorkingState::Added || State == EGitUnrealWorkingState::Modified || State == EGitUnrealWorkingState::Deleted
			|| State == EGitUnrealWorkingState::Renamed || State == EGitUnrealWorkingState::Conflicted;
	}
	bool IsTracked() const
	{
		return State != EGitUnrealWorkingState::Unknown && State != EGitUnrealWorkingState::Untracked && State != EGitUnrealWorkingState::Ignored;
	}
	/** Ours to check in or revert: listed in the default changelist. */
	bool BelongsInChangelist() const
	{
		return IsTracked() && (IsChanged() || bLockedByUs || bUnpushed);
	}
};

/** Repository-wide facts from the last status update. */
struct FGitUnrealSummary
{
	bool bValid = false;
	FString Branch;
	FString HeadCommit;
	/** Commits on the server we don't have (as of the last fetch); -1 when unknown (no upstream). */
	int32 Behind = -1;
	int32 Ahead = 0;
	int32 LocalChanges = 0;
	bool bLocksKnown = false;
	int32 OurLocks = 0;
};

/**
 * The open repository and its services. Created by Connect, shared (read-only after creation) with every
 * command, so commands never touch the provider's own members from a worker thread.
 */
struct FGitUnrealConnection
{
	std::shared_ptr<FGitRepository> Repository;
	std::shared_ptr<FGitLfsLockClient> LockClient;
	/** Null when the repository has no LFS endpoint (no locking). */
	std::shared_ptr<FGitLockManager> LockManager;
	std::shared_ptr<FGitWorkflow> Workflow;

	FGitVersion GitVersion;
	FGitVersion LfsVersion;
	/** For display: credentials are removed from both URLs. */
	FString LfsEndpoint;
	FString RemoteUrl;
	FString UserName;

	/** FPlatformTime::Seconds() of the last lock refresh and fetch (0 = never). */
	std::atomic<double> LastLockRefresh { 0.0 };
	std::atomic<double> LastFetch { 0.0 };
	/** Last lock refresh failed: lock states are a guess. */
	std::atomic<bool> bLockRefreshFailed { false };
};

using FGitUnrealConnectionPtr = TSharedPtr<FGitUnrealConnection, ESPMode::ThreadSafe>;
