#include "GitUnrealWorkers.h"

#include "GitUnrealConversions.h"
#include "GitUnrealLockManager.h"
#include "GitUnrealProvider.h"
#include "GitUnrealStatus.h"
#include "GitUnrealStatusQuery.h"
#include "GitUnrealWorkflow.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/PackageName.h"
#include "SourceControlOperations.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "GitUnreal"

using GitUnrealUe::ToStd;
using GitUnrealUe::ToUe;

namespace GitUnrealWorkersPrivate
{
	bool WorkerRequireConnection(FGitUnrealCommand& Command)
	{
		if (!Command.Connection.IsValid() || !Command.Connection->Repository)
		{
			Command.ErrorMessages.Add(TEXT("Git-Unreal is not connected to a repository."));
			return false;
		}
		return true;
	}
}

// ---------------------------------------------------------------------------------------------------------
// Shared

bool FGitUnrealWorkerBase::UpdateStates() const
{
	return Provider.ApplyStates(States, Summary);
}

bool FGitUnrealWorkerBase::RefreshStates(FGitUnrealCommand& Command, bool bHistory, bool bForceLockRefresh, bool bIncludeIncoming)
{
	FGitUnrealStatusRequest Request;
	Request.Files = Command.Files;
	Request.AlsoRefresh = Command.PreviouslyInteresting;
	Request.bHistory = bHistory;
	Request.bForceLockRefresh = bForceLockRefresh;
	Request.bIncludeIncoming = bIncludeIncoming;
	return GitUnrealQueryStates(*Command.Connection, Request, States, Summary, Command.ErrorMessages);
}

void FGitUnrealWorkerBase::ReportWorkflowResult(FGitUnrealCommand& Command, const FGitWorkflowResult& Result)
{
	Command.InfoMessages.Append(GitUnrealUe::ToUeArray(Result.Messages));
	if (!Result.bSucceeded)
	{
		Command.ErrorMessages.Add(ToUe(Result.Error));
	}
}

bool FGitUnrealWorkerBase::ToRelative(FGitUnrealCommand& Command, std::vector<std::string>& OutRelative)
{
	OutRelative.clear();
	const FGitRepository& Repository = *Command.Connection->Repository;
	bool bOk = true;
	for (const FString& File : Command.Files)
	{
		std::string Path = Repository.ToRelativePath(ToStd(File));
		if (Path.empty())
		{
			Command.ErrorMessages.Add(FString::Printf(TEXT("%s is not a file in the repository at %s; nothing was done."), *File, *ToUe(Repository.GetRoot())));
			bOk = false;
			continue;
		}
		OutRelative.push_back(std::move(Path));
	}
	return bOk;
}

namespace GitUnrealWorkersPrivate
{
	bool WorkerContains(const std::vector<std::string>& Paths, const std::string& Path)
	{
		for (const std::string& Item : Paths)
		{
			if (GitUnreal::EqualsIgnoreCaseAscii(Item, Path))
			{
				return true;
			}
		}
		return false;
	}
}

// ---------------------------------------------------------------------------------------------------------
// Connect

bool FGitUnrealConnectWorker::Execute(FGitUnrealCommand& Command)
{
	if (!Command.Connection.IsValid())
	{
		FString Error;
		NewConnection = Provider.CreateConnection(Error);
		if (!NewConnection.IsValid())
		{
			Command.ErrorMessages.Add(Error);
			return false;
		}
		Command.Connection = NewConnection;
	}

	// Read the locks now, so a broken sign-in shows up here rather than at the first checkout.
	FGitUnrealConnection& Connection = *Command.Connection;
	if (Connection.LockManager)
	{
		std::string Error;
		Connection.LastLockRefresh = FPlatformTime::Seconds();
		const bool bRefreshed = Connection.LockManager->Refresh(Error);
		Connection.bLockRefreshFailed = !bRefreshed;
		if (!bRefreshed)
		{
			// Still connected: git works offline. Checkouts will fail until the server answers.
			Command.InfoMessages.Add(FString::Printf(TEXT("Could not read file locks from %s: %s"), *Connection.LfsEndpoint, *ToUe(Error)));
		}
	}
	RefreshStates(Command);
	return true;
}

bool FGitUnrealConnectWorker::UpdateStates() const
{
	Provider.SetConnection(NewConnection);
	return FGitUnrealWorkerBase::UpdateStates();
}

// ---------------------------------------------------------------------------------------------------------
// UpdateStatus

bool FGitUnrealUpdateStatusWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	const TSharedRef<FUpdateStatus> Operation = StaticCastSharedRef<FUpdateStatus>(Command.Operation);
	return RefreshStates(Command, Operation->ShouldUpdateHistory(), Operation->ShouldForceUpdate());
}

// ---------------------------------------------------------------------------------------------------------
// UpdateChangelistsStatus

bool FGitUnrealUpdateChangelistsWorker::Execute(FGitUnrealCommand& Command)
{
	// Every changed, locked and unpushed file is reported whatever was asked, and that is all the changelist holds.
	return GitUnrealWorkersPrivate::WorkerRequireConnection(Command) && RefreshStates(Command);
}

// ---------------------------------------------------------------------------------------------------------
// BackgroundRefresh

bool FGitUnrealBackgroundRefreshWorker::Execute(FGitUnrealCommand& Command)
{
	FGitUnrealConnection& Connection = *Command.Connection;
	std::string Error;
	if (Connection.Repository->HasRemotes())
	{
		bReachedServer = Connection.Workflow->Fetch(Error, /*bUnattended*/ true);
		if (bReachedServer)
		{
			Connection.LastFetch = FPlatformTime::Seconds();
		}
		else
		{
			UE_LOG(LogGitUnrealEditor, Verbose, TEXT("Background refresh: %s"), *ToUe(Error));
		}
	}

	FGitUnrealStatusRequest Request;
	Request.AlsoRefresh = Command.PreviouslyInteresting;
	Request.bIncludeIncoming = true;
	// Reading locks can open a sign-in window. Only do it when the last read worked, so that needs no sign-in.
	const bool bReadBefore = Connection.LockManager && (Connection.LockManager->HasRefreshed() || Connection.LockManager->IsForOtherBranch());
	const bool bReadLocks = bReachedServer && bReadBefore && !Connection.bLockRefreshFailed.load();
	Request.bForceLockRefresh = bReadLocks;
	Request.bSkipLockRefresh = !bReadLocks;
	TArray<FString> Errors; // nobody asked for this refresh, so its errors only go to the log
	const bool bOk = GitUnrealQueryStates(Connection, Request, States, Summary, Errors);
	for (const FString& Message : Errors)
	{
		UE_LOG(LogGitUnrealEditor, Verbose, TEXT("Background refresh: %s"), *Message);
	}
	return bOk;
}

bool FGitUnrealBackgroundRefreshWorker::UpdateStates() const
{
	Provider.OnBackgroundRefreshDone(bReachedServer);
	return FGitUnrealWorkerBase::UpdateStates();
}

// ---------------------------------------------------------------------------------------------------------
// CheckOut (lock)

bool FGitUnrealCheckOutWorker::Execute(FGitUnrealCommand& Command)
{
	using namespace GitUnrealWorkersPrivate;
	if (!WorkerRequireConnection(Command))
	{
		return false;
	}
	// Always fetch first: a teammate may have pushed a newer version a moment ago, and editing an old version
	// of a binary asset means redoing the work. It costs one round trip.
	FGitUnrealConnection& Connection = *Command.Connection;
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}
	const FGitWorkflowResult Result = Connection.Workflow->CheckOut(Paths, true);
	Connection.LastFetch = FPlatformTime::Seconds();
	ReportWorkflowResult(Command, Result);
	RefreshStates(Command);
	return Result.bSucceeded;
}

// ---------------------------------------------------------------------------------------------------------
// CheckIn (commit, push, unlock)

bool FGitUnrealCheckInWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}
	const TSharedRef<FCheckIn> Operation = StaticCastSharedRef<FCheckIn>(Command.Operation);
	const FGitWorkflowResult Result = Command.Connection->Workflow->CheckIn(Paths, ToStd(Operation->GetDescription().ToString()), Operation->GetKeepCheckedOut());
	ReportWorkflowResult(Command, Result);
	Command.bMergedOnServer = Result.bSucceeded && Result.bServerHasNewer;
	if (Result.bSucceeded)
	{
		Operation->SetSuccessMessage(FText::Format(LOCTEXT("CheckedIn", "Checked in as {0}."), FText::FromString(ToUe(Result.CommitId.substr(0, 10)))));
	}
	else if (!Result.CommitId.empty())
	{
		Command.ErrorMessages.Add(FString::Printf(TEXT("Commit %s was made but is not on the server yet. Your locks are kept. Check in again after fixing the problem above."), *ToUe(Result.CommitId.substr(0, 10))));
	}
	if (Result.bPushed)
	{
		Command.Connection->LastFetch = FPlatformTime::Seconds();
	}
	RefreshStates(Command, false, false, Result.bServerHasNewer);
	return Result.bSucceeded;
}

// ---------------------------------------------------------------------------------------------------------
// MarkForAdd

bool FGitUnrealMarkForAddWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}
	bool bOk = true;
	if (!Paths.empty())
	{
		const FGitProcessResult Result = Command.Connection->Repository->RunGitWithPaths({ "add" }, Paths, true);
		if (!Result.Succeeded())
		{
			Command.ErrorMessages.Add(FString::Printf(TEXT("Mark for add failed (%s)"), *ToUe(Result.Describe())));
			bOk = false;
		}
	}
	RefreshStates(Command);
	return bOk;
}

// ---------------------------------------------------------------------------------------------------------
// Delete

bool FGitUnrealDeleteWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	FGitUnrealConnection& Connection = *Command.Connection;
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}

	// Deleting a lockable file is a change like any other: it needs our lock, so nobody edits it meanwhile.
	if (Connection.LockManager && !Paths.empty())
	{
		FGitPathSet Lockable;
		std::string Error;
		if (!Connection.Repository->GetLockablePaths(Paths, Lockable, Error))
		{
			Command.ErrorMessages.Add(ToUe(Error));
			return false;
		}
		std::vector<std::string> ToLock;
		for (const std::string& Path : Paths)
		{
			const FGitLockState State = Connection.LockManager->GetState(Path);
			if (Lockable.count(Path) > 0 && !(State.bLocked && State.bOurs))
			{
				ToLock.push_back(Path);
			}
		}
		if (!ToLock.empty())
		{
			const FGitWorkflowResult Locked = Connection.Workflow->CheckOut(ToLock, false);
			if (!Locked.bSucceeded)
			{
				ReportWorkflowResult(Command, Locked);
				RefreshStates(Command);
				return false;
			}
		}
	}

	bool bOk = true;
	if (!Paths.empty())
	{
		// git rm refuses files with uncommitted changes, which is what we want: revert them first.
		const FGitProcessResult Result = Connection.Repository->RunGitWithPaths({ "rm", "-q", "--ignore-unmatch" }, Paths, true);
		if (!Result.Succeeded())
		{
			Command.ErrorMessages.Add(FString::Printf(TEXT("Delete failed (%s)"), *ToUe(Result.Describe())));
			bOk = false;
		}
	}
	RefreshStates(Command);
	return bOk;
}

// ---------------------------------------------------------------------------------------------------------
// Revert

bool FGitUnrealRevertWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	FGitUnrealConnection& Connection = *Command.Connection;
	const TSharedRef<FRevert> Operation = StaticCastSharedRef<FRevert>(Command.Operation);
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}

	if (Operation->IsSoftRevert())
	{
		// Keep the file as it is; only give up the checkout.
		bool bOk = true;
		if (Connection.LockManager)
		{
			for (const FGitLockOpResult& Result : Connection.LockManager->Unlock(Paths))
			{
				if (!Result.Succeeded())
				{
					Command.ErrorMessages.Add(FString::Printf(TEXT("%s is still checked out: %s"), *ToUe(Result.Path), *ToUe(Result.Message)));
					bOk = false;
				}
			}
		}
		RefreshStates(Command);
		return bOk;
	}

	// New files stay on disk after a revert unless the editor preference says to delete them.
	std::vector<std::string> AddedFiles;
	if (Operation->ShouldDeleteNewFiles())
	{
		FGitStatusSnapshot Status;
		std::string Error;
		if (Connection.Repository->GetStatus(Status, Error))
		{
			for (const FGitStatusEntry& Entry : Status.Entries)
			{
				if (Entry.Kind == EGitStatusEntryKind::Changed && Entry.IndexState == 'A' && GitUnrealWorkersPrivate::WorkerContains(Paths, Entry.Path))
				{
					AddedFiles.push_back(Entry.Path);
				}
			}
		}
	}

	const FGitWorkflowResult Result = Connection.Workflow->Revert(Paths);
	ReportWorkflowResult(Command, Result);
	if (Result.bSucceeded)
	{
		for (const std::string& Path : AddedFiles)
		{
			IFileManager::Get().Delete(*ToUe(Connection.Repository->ToAbsolutePath(Path)), false, true, true); // backed up by Revert
		}
	}
	RefreshStates(Command);
	return Result.bSucceeded;
}

// ---------------------------------------------------------------------------------------------------------
// RevertUnchanged

bool FGitUnrealRevertUnchangedWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	FGitUnrealConnection& Connection = *Command.Connection;
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}
	if (!Connection.LockManager || Paths.empty())
	{
		RefreshStates(Command);
		return true; // without locks, a file without changes isn't checked out
	}

	// An asset that is changed but not saved looks unchanged to git. It still needs its lock.
	std::vector<std::string> Unsaved;
	const FGitRepository& Repository = *Connection.Repository;
	const bool bRan = Provider.RunOnGameThreadAndWait([&Command, &Repository, &Unsaved]()
	{
		for (const FString& File : Command.Files)
		{
			FString PackageName;
			const UPackage* Package = FPackageName::TryConvertFilenameToLongPackageName(File, PackageName) ? FindPackage(nullptr, *PackageName) : nullptr;
			if (Package && Package->IsDirty())
			{
				Unsaved.push_back(Repository.ToRelativePath(ToStd(File)));
			}
		}
	});
	if (!bRan)
	{
		Command.ErrorMessages.Add(TEXT("The editor did not respond while checking for unsaved assets; nothing was reverted."));
		return false;
	}
	for (const std::string& Path : Unsaved)
	{
		Command.InfoMessages.Add(FString::Printf(TEXT("%s stays checked out: it has unsaved changes."), *ToUe(Path)));
	}
	std::erase_if(Paths, [&Unsaved](const std::string& Path) { return GitUnrealWorkersPrivate::WorkerContains(Unsaved, Path); });

	// Unlock itself refuses files with uncommitted or unpushed changes: those aren't unchanged, so they just stay.
	bool bOk = true;
	int32 Released = 0;
	for (const FGitLockOpResult& Result : Connection.LockManager->Unlock(Paths))
	{
		Released += Result.Outcome == EGitLockOpOutcome::Succeeded ? 1 : 0;
		if (Result.Outcome == EGitLockOpOutcome::Failed)
		{
			Command.ErrorMessages.Add(FString::Printf(TEXT("%s is still checked out: %s"), *ToUe(Result.Path), *ToUe(Result.Message)));
			bOk = false;
		}
	}
	Command.InfoMessages.Add(FString::Printf(TEXT("Reverted %d unchanged file(s)."), Released));
	RefreshStates(Command);
	return bOk;
}

// ---------------------------------------------------------------------------------------------------------
// Sync

bool FGitUnrealSyncWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	const TSharedRef<FSync> Operation = StaticCastSharedRef<FSync>(Command.Operation);
	if (!Operation->GetRevision().IsEmpty())
	{
		Command.ErrorMessages.Add(TEXT("Syncing to a specific revision isn't supported; Git-Unreal syncs the whole branch to the latest."));
		return false;
	}
	// git updates the whole branch: the files the editor named are not a filter.
	const FGitWorkflowResult Result = Command.Connection->Workflow->Sync({});
	Command.Connection->LastFetch = FPlatformTime::Seconds();
	ReportWorkflowResult(Command, Result);
	RefreshStates(Command);
	return Result.bSucceeded;
}

// ---------------------------------------------------------------------------------------------------------
// Resolve

bool FGitUnrealResolveWorker::Execute(FGitUnrealCommand& Command)
{
	if (!GitUnrealWorkersPrivate::WorkerRequireConnection(Command))
	{
		return false;
	}
	FGitStatusSnapshot Status;
	std::string Error;
	if (!Command.Connection->Repository->GetStatus(Status, Error))
	{
		Command.ErrorMessages.Add(ToUe(Error));
		return false;
	}
	std::vector<std::string> Paths;
	if (!ToRelative(Command, Paths))
	{
		return false;
	}
	std::vector<std::string> Conflicted;
	for (const FGitStatusEntry& Entry : Status.Entries)
	{
		if (Entry.IsConflicted() && GitUnrealWorkersPrivate::WorkerContains(Paths, Entry.Path))
		{
			Conflicted.push_back(Entry.Path);
		}
	}
	bool bOk = true;
	if (!Conflicted.empty())
	{
		// Marks the files as resolved with their current content (what the merge tool saved).
		const FGitProcessResult Result = Command.Connection->Repository->RunGitWithPaths({ "add" }, Conflicted, true);
		if (!Result.Succeeded())
		{
			Command.ErrorMessages.Add(FString::Printf(TEXT("Resolve failed (%s)"), *ToUe(Result.Describe())));
			bOk = false;
		}
	}
	RefreshStates(Command);
	return bOk;
}

#undef LOCTEXT_NAMESPACE
