#pragma once

#include "CoreMinimal.h"
#include "GitUnrealEditorTypes.h"

struct FGitUnrealStatusRequest
{
	/** Absolute paths the editor asked about. Folders stand for "everything interesting under it". */
	TArray<FString> Files;

	/** More absolute paths to re-check: files the cache last saw as changed or locked, so they go back to clean. */
	TArray<FString> AlsoRefresh;

	bool bHistory = false;

	/** Re-read locks from the server even if the cache is fresh. */
	bool bForceLockRefresh = false;

	/** Use the lock cache as it is, however old. */
	bool bSkipLockRefresh = false;

	/** Also report the files the server has newer versions of (as of the last fetch). */
	bool bIncludeIncoming = false;
};

/**
 * Computes file states: one `git status` for the whole repository, the lock cache (refreshed from the server
 * when older than LockRefreshSeconds), the files the server has newer versions of, and the `lockable`
 * attribute. Every changed and every locked file is always included, plus the requested ones.
 * Worker thread only.
 */
bool GitUnrealQueryStates(FGitUnrealConnection& Connection, const FGitUnrealStatusRequest& Request,
	TArray<FGitUnrealFileData>& OutFiles, FGitUnrealSummary& OutSummary, TArray<FString>& OutErrors);

/** How old the lock cache may get before a status update re-reads it from the server. */
constexpr double GitUnrealLockRefreshSeconds = 30.0;
