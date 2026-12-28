#include "GitUnrealLockManager.h"

#include "GitUnrealRepository.h"

#include <set>

using namespace GitUnreal;

FGitLockManager::FGitLockManager(std::shared_ptr<const FGitRepository> InRepository, std::shared_ptr<FGitLfsLockClient> InClient)
	: Repository(std::move(InRepository))
	, Client(std::move(InClient))
{
}

bool FGitLockManager::Refresh(std::string& OutError)
{
	std::vector<FGitLfsLock> Ours;
	std::vector<FGitLfsLock> Theirs;
	const std::string Ref = UpdateClientRef();
	if (!Client->VerifyLocks(Ours, Theirs, OutError))
	{
		return false;
	}

	std::lock_guard<std::mutex> Lock(Mutex);
	Locks.clear();
	LowercaseIndex.clear();
	bHasRefreshed = true;
	LocksRef = Ref;
	for (const FGitLfsLock& Entry : Ours)
	{
		SetCachedLock(Entry, true);
	}
	for (const FGitLfsLock& Entry : Theirs)
	{
		SetCachedLock(Entry, false);
	}
	return true;
}

bool FGitLockManager::HasRefreshed() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	return bHasRefreshed && CurrentRef() == LocksRef;
}

bool FGitLockManager::IsForOtherBranch() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	return bHasRefreshed && CurrentRef() != LocksRef;
}

std::string FGitLockManager::CurrentRef() const
{
	const std::string Ref = Repository->GetLockRefName();
	return Ref.empty() ? LocksRef : Ref;
}

std::string FGitLockManager::UpdateClientRef()
{
	std::string Ref;
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		Ref = CurrentRef();
	}
	Client->SetRefName(Ref);
	return Ref;
}

void FGitLockManager::SetCachedLock(const FGitLfsLock& Entry, bool bOurs)
{
	// Caller holds Mutex.
	FGitLockState State;
	State.bLocked = true;
	State.bOurs = bOurs;
	State.Lock = Entry;
	Locks[Entry.Path] = State;
	LowercaseIndex[ToLowerAscii(Entry.Path)] = Entry.Path;
}

void FGitLockManager::RemoveCachedLock(const std::string& RelativePath, const std::string& LockId)
{
	std::lock_guard<std::mutex> Lock(Mutex);
	ReleasedIds.insert(LockId);
	if (Locks.erase(RelativePath) > 0)
	{
		LowercaseIndex.erase(ToLowerAscii(RelativePath));
	}
}

FGitLockState FGitLockManager::GetState(const std::string& RelativePath) const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	const auto Found = Locks.find(RelativePath);
	if (Found != Locks.end())
	{
		return Found->second;
	}
	const auto Exact = LowercaseIndex.find(ToLowerAscii(RelativePath));
	if (Exact != LowercaseIndex.end())
	{
		const auto FoundExact = Locks.find(Exact->second);
		if (FoundExact != Locks.end())
		{
			FGitLockState State = FoundExact->second;
			State.bCaseMismatch = true;
			return State;
		}
	}
	return FGitLockState();
}

std::vector<FGitLfsLock> FGitLockManager::GetOurLocks() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	std::vector<FGitLfsLock> Out;
	for (const auto& Pair : Locks)
	{
		if (Pair.second.bOurs)
		{
			Out.push_back(Pair.second.Lock);
		}
	}
	return Out;
}

std::vector<FGitLockState> FGitLockManager::GetAllLocks() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	std::vector<FGitLockState> Out;
	Out.reserve(Locks.size());
	for (const auto& Pair : Locks)
	{
		Out.push_back(Pair.second);
	}
	return Out;
}

void FGitLockManager::ApplyReadOnly(const std::vector<std::string>& RelativePaths, bool bReadOnly) const
{
	if (RelativePaths.empty())
	{
		return;
	}
	FGitPathSet Lockable;
	std::string Error;
	if (!Repository->GetLockablePaths(RelativePaths, Lockable, Error))
	{
		// Without the attribute check we can't tell which files git-lfs manages, so change nothing.
		Log(ELogLevel::Warning, "Read-only flags not updated: " + Error);
		return;
	}
	std::lock_guard<std::mutex> FlagLock(FlagMutex);
	for (const std::string& Path : Lockable)
	{
		const std::string Absolute = Repository->ToAbsolutePath(Path);
		if (FileExists(Absolute) && IsReadOnly(Absolute) != bReadOnly)
		{
			if (!SetReadOnly(Absolute, bReadOnly))
			{
				Log(ELogLevel::Warning, "Could not make " + Path + (bReadOnly ? " read-only." : " writable."));
			}
		}
	}
}

void FGitLockManager::ApplyReadOnlyFlags(const std::vector<std::string>& RelativePaths) const
{
	std::vector<std::string> Ours;
	std::vector<std::string> NotOurs;
	for (const std::string& Path : RelativePaths)
	{
		const FGitLockState State = GetState(Path);
		(State.bLocked && State.bOurs ? Ours : NotOurs).push_back(Path);
	}
	ApplyReadOnly(Ours, false);
	ApplyReadOnly(NotOurs, true);
}

void FGitLockManager::RestoreWritable(const std::vector<std::string>& NewFiles) const
{
	if (IsForOtherBranch())
	{
		return;
	}
	// Nearly always there is nothing to do, so look at the flags before starting git.
	std::vector<std::string> Candidates;
	auto AddIfReadOnly = [this, &Candidates](const std::string& Path)
	{
		if (IsReadOnly(Repository->ToAbsolutePath(Path)))
		{
			Candidates.push_back(Path);
		}
	};
	for (const FGitLfsLock& Held : GetOurLocks())
	{
		AddIfReadOnly(Held.Path);
	}
	for (const std::string& Path : NewFiles)
	{
		AddIfReadOnly(Path);
	}
	if (Candidates.empty())
	{
		return;
	}
	FGitPathSet Lockable;
	std::string Error;
	if (!Repository->GetLockablePaths(Candidates, Lockable, Error))
	{
		Log(ELogLevel::Warning, "Read-only flags not updated: " + Error);
		return;
	}
	const FGitPathSet New(NewFiles.begin(), NewFiles.end());

	std::lock_guard<std::mutex> FlagLock(FlagMutex);
	for (const std::string& Path : Lockable)
	{
		// The lock may have been released since the list was made.
		const FGitLockState State = GetState(Path);
		bool bMayEdit = !State.bLocked && New.count(Path) > 0;
		if (State.bLocked && State.bOurs)
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			bMayEdit = ReleasedIds.count(State.Lock.Id) == 0;
		}
		if (bMayEdit && !SetReadOnly(Repository->ToAbsolutePath(Path), false))
		{
			Log(ELogLevel::Warning, "Could not make " + Path + " writable.");
		}
	}
}

std::vector<FGitLockOpResult> FGitLockManager::Lock(const std::vector<std::string>& RelativePaths)
{
	std::vector<FGitLockOpResult> Results(RelativePaths.size());
	UpdateClientRef();
	const std::vector<FGitLfsLockResult> Created = Client->CreateLocks(RelativePaths);

	bool bNeedRefresh = false;
	std::vector<std::string> NowOurs;
	for (size_t Index = 0; Index < RelativePaths.size(); ++Index)
	{
		const FGitLfsLockResult& Reply = Created[Index];
		FGitLockOpResult& Result = Results[Index];
		Result.Path = RelativePaths[Index];
		Result.Message = Reply.Message;

		switch (Reply.Outcome)
		{
		case EGitLfsLockOutcome::Succeeded:
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			SetCachedLock(Reply.Lock, true);
			ReleasedIds.erase(Reply.Lock.Id); // in case a server uses ids again
			Result.Outcome = EGitLockOpOutcome::Succeeded;
			NowOurs.push_back(Result.Path);
			break;
		}
		case EGitLfsLockOutcome::AlreadyLocked:
		{
			const FGitLockState Cached = GetState(Result.Path);
			if (Cached.bLocked && Cached.Lock.Id == Reply.Lock.Id)
			{
				Result.Outcome = Cached.bOurs ? EGitLockOpOutcome::AlreadyOurs : EGitLockOpOutcome::LockedByOther;
				Result.OwnerName = Cached.Lock.OwnerName;
				if (Cached.bOurs)
				{
					NowOurs.push_back(Result.Path);
				}
			}
			else
			{
				// We don't know this lock: ask the server who owns it before deciding.
				Result.Outcome = EGitLockOpOutcome::Failed; // replaced below after the refresh
				bNeedRefresh = true;
			}
			break;
		}
		default:
			Result.Outcome = EGitLockOpOutcome::Failed;
			break;
		}
	}

	if (bNeedRefresh)
	{
		std::string Error;
		const bool bRefreshed = Refresh(Error);
		for (size_t Index = 0; Index < RelativePaths.size(); ++Index)
		{
			FGitLockOpResult& Result = Results[Index];
			if (Created[Index].Outcome != EGitLfsLockOutcome::AlreadyLocked || Result.Outcome != EGitLockOpOutcome::Failed)
			{
				continue;
			}
			if (!bRefreshed)
			{
				Result.Message = "already locked, and the owner could not be checked: " + Error;
				continue;
			}
			const FGitLockState Fresh = GetState(Result.Path);
			const bool bOurs = Fresh.bLocked && Fresh.bOurs;
			Result.Outcome = bOurs ? EGitLockOpOutcome::AlreadyOurs : EGitLockOpOutcome::LockedByOther;
			Result.OwnerName = Fresh.bLocked ? Fresh.Lock.OwnerName : Created[Index].Lock.OwnerName;
			if (bOurs)
			{
				NowOurs.push_back(Result.Path);
			}
		}
	}

	ApplyReadOnly(NowOurs, /*bReadOnly*/ false);
	return Results;
}

std::vector<FGitLockOpResult> FGitLockManager::ReleaseJustTaken(const std::vector<std::string>& RelativePaths)
{
	std::vector<FGitLockOpResult> Results(RelativePaths.size());
	std::vector<std::string> Ids;
	std::vector<size_t> IdToResult;
	for (size_t Index = 0; Index < RelativePaths.size(); ++Index)
	{
		Results[Index].Path = RelativePaths[Index];
		const FGitLockState State = GetState(RelativePaths[Index]);
		if (State.bLocked && State.bOurs)
		{
			Ids.push_back(State.Lock.Id);
			IdToResult.push_back(Index);
		}
		else
		{
			Results[Index].Outcome = EGitLockOpOutcome::NotLocked;
		}
	}
	std::vector<std::string> Released;
	const std::vector<FGitLfsLockResult> Replies = Client->UnlockByIds(Ids);
	for (size_t Index = 0; Index < Replies.size(); ++Index)
	{
		FGitLockOpResult& Result = Results[IdToResult[Index]];
		Result.Message = Replies[Index].Message;
		if (Replies[Index].Outcome == EGitLfsLockOutcome::Succeeded || Replies[Index].Outcome == EGitLfsLockOutcome::NotFound)
		{
			Result.Outcome = EGitLockOpOutcome::Succeeded;
			RemoveCachedLock(Result.Path, Ids[Index]);
			Released.push_back(Result.Path);
		}
	}

	// A file with changes stays writable: it was before the lock.
	FGitStatusSnapshot Status;
	std::string Error;
	if (!Released.empty() && Repository->GetStatus(Status, Error))
	{
		FGitPathSet Modified;
		for (const FGitStatusEntry& Entry : Status.Entries)
		{
			if (Entry.Kind != EGitStatusEntryKind::Ignored)
			{
				Modified.insert(Entry.Path);
			}
		}
		std::vector<std::string> Clean;
		for (const std::string& Path : Released)
		{
			if (Modified.count(Path) == 0)
			{
				Clean.push_back(Path);
			}
		}
		ApplyReadOnly(Clean, /*bReadOnly*/ true);
	}
	return Results;
}

std::vector<FGitLockOpResult> FGitLockManager::Unlock(const std::vector<std::string>& RelativePaths, bool bForce)
{
	std::vector<FGitLockOpResult> Results(RelativePaths.size());
	for (size_t Index = 0; Index < RelativePaths.size(); ++Index)
	{
		Results[Index].Path = RelativePaths[Index];
	}

	// Files with uncommitted changes (staged or not) keep their lock unless forced. Compared ignoring case,
	// as the file system does on Windows and Mac: a refusal too many is safe, one too few is not.
	std::set<std::string> Modified;
	{
		FGitStatusSnapshot Status;
		std::string Error;
		if (!Repository->GetStatus(Status, Error))
		{
			for (FGitLockOpResult& Result : Results)
			{
				Result.Outcome = EGitLockOpOutcome::Failed;
				Result.Message = "could not check for local changes: " + Error;
			}
			return Results;
		}
		for (const FGitStatusEntry& Entry : Status.Entries)
		{
			if (Entry.Kind != EGitStatusEntryKind::Ignored)
			{
				Modified.insert(ToLowerAscii(Entry.Path));
				if (!Entry.OriginalPath.empty())
				{
					Modified.insert(ToLowerAscii(Entry.OriginalPath));
				}
			}
		}
	}

	// Files in commits that haven't reached the server keep their lock too.
	std::set<std::string> Unpushed;
	if (!bForce)
	{
		FGitPathSet Paths;
		std::string Error;
		if (!Repository->GetUnpushedPaths(Paths, Error))
		{
			for (FGitLockOpResult& Result : Results)
			{
				Result.Outcome = EGitLockOpOutcome::Failed;
				Result.Message = "could not check for unpushed commits: " + Error;
			}
			return Results;
		}
		for (const std::string& Path : Paths)
		{
			Unpushed.insert(ToLowerAscii(Path));
		}
	}

	if (!HasRefreshed())
	{
		std::string Error;
		Refresh(Error); // best effort; unknown locks are handled below
	}
	UpdateClientRef();

	std::vector<std::string> Ids;
	std::vector<size_t> IdToResult;
	std::vector<std::string> IdToLockPath; // the path as the lock has it, which may differ in case
	for (size_t Index = 0; Index < RelativePaths.size(); ++Index)
	{
		FGitLockOpResult& Result = Results[Index];
		const std::string Lower = ToLowerAscii(Result.Path);
		if (!bForce && Modified.count(Lower))
		{
			Result.Outcome = EGitLockOpOutcome::RefusedModified;
			Result.Message = "the file has uncommitted changes";
			continue;
		}
		if (!bForce && Unpushed.count(Lower))
		{
			Result.Outcome = EGitLockOpOutcome::RefusedUnpushed;
			Result.Message = "the file is changed in commits that aren't pushed yet";
			continue;
		}
		const FGitLockState State = GetState(Result.Path);
		if (!State.bLocked)
		{
			Result.Outcome = EGitLockOpOutcome::NotLocked;
			continue;
		}
		if (!State.bOurs && !bForce)
		{
			Result.Outcome = EGitLockOpOutcome::NotOurs;
			Result.OwnerName = State.Lock.OwnerName;
			continue;
		}
		Ids.push_back(State.Lock.Id);
		IdToResult.push_back(Index);
		IdToLockPath.push_back(State.Lock.Path);
	}

	std::vector<std::string> NowUnlocked;
	for (const FGitLockOpResult& Result : Results)
	{
		if (Result.Outcome == EGitLockOpOutcome::NotLocked && !Modified.count(ToLowerAscii(Result.Path)))
		{
			NowUnlocked.push_back(Result.Path);
		}
	}

	const std::vector<FGitLfsLockResult> Released = Client->UnlockByIds(Ids, bForce);
	for (size_t Index = 0; Index < Released.size(); ++Index)
	{
		FGitLockOpResult& Result = Results[IdToResult[Index]];
		const FGitLfsLockResult& Reply = Released[Index];
		Result.Message = Reply.Message;
		switch (Reply.Outcome)
		{
		case EGitLfsLockOutcome::Succeeded:
		case EGitLfsLockOutcome::NotFound:
			RemoveCachedLock(IdToLockPath[Index], Ids[Index]);
			Result.Outcome = Reply.Outcome == EGitLfsLockOutcome::Succeeded ? EGitLockOpOutcome::Succeeded : EGitLockOpOutcome::NotLocked;
			if (!Modified.count(ToLowerAscii(Result.Path)))
			{
				NowUnlocked.push_back(Result.Path);
			}
			break;
		case EGitLfsLockOutcome::Forbidden:
			Result.Outcome = EGitLockOpOutcome::NotOurs;
			break;
		default:
			Result.Outcome = EGitLockOpOutcome::Failed;
			break;
		}
	}

	ApplyReadOnly(NowUnlocked, /*bReadOnly*/ true);
	return Results;
}
