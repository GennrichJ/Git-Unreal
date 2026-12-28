#include "GitUnrealStatusQuery.h"

#include "GitUnrealConversions.h"
#include "GitUnrealLockManager.h"
#include "GitUnrealRevision.h"
#include "GitUnrealStatus.h"
#include "GitUnrealWorkflow.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/Paths.h"
#include "Tasks/Task.h"

#include <algorithm>

using GitUnrealUe::ToStd;
using GitUnrealUe::ToUe;

namespace GitUnrealStatusQueryPrivate
{
	EGitUnrealWorkingState StatusQueryStateFromEntry(const FGitStatusEntry& Entry)
	{
		switch (Entry.Kind)
		{
		case EGitStatusEntryKind::Untracked: return EGitUnrealWorkingState::Untracked;
		case EGitStatusEntryKind::Ignored: return EGitUnrealWorkingState::Ignored;
		case EGitStatusEntryKind::Unmerged: return EGitUnrealWorkingState::Conflicted;
		case EGitStatusEntryKind::Renamed: return EGitUnrealWorkingState::Renamed;
		default: break;
		}
		if (Entry.IndexState == 'A')
		{
			return EGitUnrealWorkingState::Added;
		}
		if (Entry.IndexState == 'D' || Entry.WorktreeState == 'D')
		{
			return EGitUnrealWorkingState::Deleted;
		}
		return EGitUnrealWorkingState::Modified;
	}

	/**
	 * Which of Paths are tracked, read from the index. For a file git status doesn't list, the index, HEAD and
	 * the working tree agree, so this is "unchanged and tracked". The index is about twice as fast to ask as
	 * HEAD (0.13 s against 0.32 s for 300 files) and works before the first commit.
	 */
	bool StatusQueryPathsInIndex(const FGitRepository& Repository, const std::vector<std::string>& Paths, FGitPathSet& OutTracked, TGitPathMap<int64_t>& OutSizes)
	{
		OutTracked.clear();
		if (Paths.empty())
		{
			return true;
		}
		// cat-file --batch-check reads one ":0:<path>" per line (stage 0 = a merged index entry). A path
		// containing a newline can't be asked this way; such files are left out (reported as unknown).
		std::string Input;
		std::vector<std::string> Asked;
		for (const std::string& Path : Paths)
		{
			if (Path.find('\n') == std::string::npos)
			{
				Input += ":0:" + Path + "\n";
				Asked.push_back(Path);
			}
		}
		const FGitProcessResult Result = Repository.RunGitWithStdIn({ "--no-optional-locks", "cat-file", "--batch-check=%(objecttype) %(objectsize)" }, GitUnreal::ToBytes(Input));
		if (!Result.Succeeded())
		{
			return false;
		}
		// One answer line per question, in order: "<type> <size>" or ":0:<path> missing". Split keeping
		// empty lines, so answers stay in step with the questions.
		const std::vector<std::string> Lines = GitUnreal::Split(Result.StdOutString(), '\n', false);
		for (size_t Index = 0; Index < Asked.size() && Index < Lines.size(); ++Index)
		{
			if (GitUnreal::StartsWith(Lines[Index], "blob "))
			{
				OutTracked.insert(Asked[Index]);
				OutSizes[Asked[Index]] = GitUnreal::ParseInt(Lines[Index].substr(5), 0);
			}
		}
		return true;
	}

	constexpr int32 StatusQueryHistoryMax = 100;

	/** The path the file had before CommitId renamed it to Path, or empty if that commit didn't rename it. */
	std::string StatusQueryRenameSource(const FGitRepository& Repository, const std::string& CommitId, const std::string& Path)
	{
		// Rename detection on one commit. --root also covers the first commit (where nothing can be renamed,
		// but it avoids a special case). -z output: "R095\0old\0new\0" for a rename, "M\0path\0" otherwise.
		const FGitProcessResult Result = Repository.RunGit({ "diff-tree", "-r", "-M", "--root", "--no-commit-id", "--name-status", "-z", CommitId });
		if (!Result.Succeeded())
		{
			return std::string();
		}
		const std::vector<std::string> Fields = FGitRepository::SplitNulSeparated(Result.StdOut);
		for (size_t Index = 0; Index < Fields.size(); )
		{
			const std::string& Code = Fields[Index];
			const bool bTwoPaths = GitUnreal::StartsWith(Code, "R") || GitUnreal::StartsWith(Code, "C");
			if (bTwoPaths && GitUnreal::StartsWith(Code, "R") && Index + 2 < Fields.size() && Fields[Index + 2] == Path)
			{
				// Git LFS files are stored as short pointer files that all have the same structure, so a partial
				// match between two of them says nothing about the assets. Only an exact rename of an LFS file is
				// followed: less history is better than a diff against an unrelated asset.
				if (Code != "R100")
				{
					const FGitProcessResult Filter = Repository.RunGit({ "--literal-pathspecs", "check-attr", "filter", "--", Path });
					if (!Filter.Succeeded() || GitUnreal::EndsWith(GitUnreal::TrimEnd(Filter.StdOutString()), ": lfs"))
					{
						return std::string();
					}
				}
				return Fields[Index + 1];
			}
			Index += bTwoPaths ? 3 : 2;
		}
		return std::string();
	}

	/**
	 * Up to 100 commits that touched the file, newest first, following renames. git log --follow would do it
	 * in one call, but it runs rename detection on every commit in the repository (11.8 s against 0.11 s for
	 * one asset in a large repository), and on LFS files it can report false origins (see StatusQueryRenameSource). Instead the
	 * plain history is read, and where it starts with the file being added, that one commit is checked for a
	 * rename, and the history continues under the old name. The plain history uses git's default
	 * simplification, as git log -- <file> does: it includes merges that changed the file, and leaves out side
	 * branches whose change to the file didn't survive the merge (--follow differs on both counts).
	 */
	void StatusQueryHistory(const std::shared_ptr<FGitRepository>& Repository, const std::string& RelativePath, const FString& AbsolutePath, TArray<FGitUnrealRevisionRef>& OutHistory)
	{
		OutHistory.Reset();
		std::string Path = RelativePath;
		std::string Start = "HEAD";
		for (int32 Hop = 0; Hop < 50 && OutHistory.Num() < StatusQueryHistoryMax; ++Hop)
		{
			// Records start with 0x1e, fields end with 0x1f; --name-status lines follow each record.
			const FGitProcessResult Result = Repository->RunGit({
				"--literal-pathspecs", "log", "--max-count=" + std::to_string(StatusQueryHistoryMax - OutHistory.Num()),
				"--no-renames", "--name-status", "--format=%x1e%H%x1f%h%x1f%an%x1f%at%x1f%B%x1f", Start, "--", Path });
			if (!Result.Succeeded())
			{
				break; // also: no commits yet
			}
			const std::vector<std::string> Records = GitUnreal::Split(Result.StdOutString(), '\x1e', true);
			const int32 Before = OutHistory.Num();
			for (const std::string& Record : Records)
			{
				const std::vector<std::string> Fields = GitUnreal::Split(Record, '\x1f', false);
				if (Fields.size() < 6)
				{
					continue;
				}
				const FGitUnrealRevisionRef Revision = MakeShared<FGitUnrealRevision, ESPMode::ThreadSafe>();
				Revision->Repository = Repository;
				Revision->Filename = AbsolutePath;
				Revision->CommitId = ToUe(Fields[0]);
				Revision->ShortId = ToUe(Fields[1]);
				Revision->UserName = ToUe(Fields[2]);
				Revision->Date = FDateTime::FromUnixTimestamp(GitUnreal::ParseInt(Fields[3], 0));
				Revision->Description = ToUe(GitUnreal::Trim(Fields[4]));
				Revision->PathInCommit = ToUe(Path);
				Revision->Action = TEXT("edit");

				// The name-status line: "M\tpath", "A\tpath" or "D\tpath" (renames are off).
				for (const std::string& Line : GitUnreal::SplitLines(Fields[5]))
				{
					const std::vector<std::string> Parts = GitUnreal::Split(Line, '\t', false);
					if (Parts.size() >= 2 && !Parts[0].empty())
					{
						const char Code = Parts[0][0];
						Revision->Action = Code == 'A' ? TEXT("add") : Code == 'D' ? TEXT("delete") : TEXT("edit");
						break;
					}
				}
				OutHistory.Add(Revision);
			}
			if (OutHistory.Num() == Before || OutHistory.Num() >= StatusQueryHistoryMax || OutHistory.Last()->Action != TEXT("add"))
			{
				break;
			}
			// The oldest commit so far added the file. If it was a rename, carry on under the old name.
			const FGitUnrealRevisionRef Added = OutHistory.Last();
			const std::string AddedCommit = ToStd(Added->CommitId);
			const std::string OldPath = StatusQueryRenameSource(*Repository, AddedCommit, Path);
			if (OldPath.empty())
			{
				break;
			}
			Added->Action = TEXT("branch"); // what the editor calls a rename/move in history
			Path = OldPath;
			Start = AddedCommit + "^";
		}
		for (int32 Index = 0; Index < OutHistory.Num(); ++Index)
		{
			OutHistory[Index]->RevisionNumber = OutHistory.Num() - Index;
		}
	}
}

bool GitUnrealQueryStates(FGitUnrealConnection& Connection, const FGitUnrealStatusRequest& Request,
	TArray<FGitUnrealFileData>& OutFiles, FGitUnrealSummary& OutSummary, TArray<FString>& OutErrors)
{
	using namespace GitUnrealStatusQueryPrivate;

	const std::shared_ptr<FGitRepository> Repository = Connection.Repository;
	std::string Error;

	// Locks: re-read from the server when the cache is old. Offline is not an error here (it would show on
	// every refresh); the states then say what the cache says, and Connect reports the problem.
	if (Connection.LockManager && !Request.bSkipLockRefresh)
	{
		const double Now = FPlatformTime::Seconds();
		if (Request.bForceLockRefresh || Connection.LockManager->IsForOtherBranch() || Now - Connection.LastLockRefresh.load() > GitUnrealLockRefreshSeconds)
		{
			Connection.LastLockRefresh = Now;
			const bool bRefreshed = Connection.LockManager->Refresh(Error);
			if (!bRefreshed && !Connection.bLockRefreshFailed.load())
			{
				UE_LOG(LogGitUnrealEditor, Warning, TEXT("Could not read locks from the server: %s"), *ToUe(Error));
			}
			Connection.bLockRefreshFailed = !bRefreshed;
		}
	}

	OutSummary = FGitUnrealSummary();

	// The set of files to report: everything changed, everything locked, plus what was asked. The locked and
	// requested files are known before git status runs, so their checks run alongside it. Paths compare with
	// case ignored, as the core does.
	std::vector<std::string> Candidates;
	FGitPathSet CandidateSet;
	auto AddCandidate = [&Candidates, &CandidateSet](const std::string& Path)
	{
		if (CandidateSet.insert(Path).second)
		{
			Candidates.push_back(Path);
		}
	};
	if (Connection.LockManager)
	{
		OutSummary.bLocksKnown = Connection.LockManager->HasRefreshed() && !Connection.bLockRefreshFailed.load();
		for (const FGitLockState& Lock : Connection.LockManager->GetAllLocks())
		{
			AddCandidate(Lock.Lock.Path);
			OutSummary.OurLocks += Lock.bOurs ? 1 : 0;
		}
	}
	FGitPathSet RequestedFiles;   // relative, not folders: these get history
	TArray<FString> Outside;      // absolute paths outside the repository
	auto AddRequested = [&](const FString& Absolute, bool bForHistory)
	{
		const std::string Relative = Repository->ToRelativePath(ToStd(Absolute));
		if (Relative.empty() && !FPaths::IsSamePath(Absolute, ToUe(Repository->GetRoot())))
		{
			Outside.Add(Absolute);
			return;
		}
		if (Relative.empty() || IFileManager::Get().DirectoryExists(*Absolute))
		{
			return; // a folder: its changed and locked files are candidates anyway
		}
		AddCandidate(Relative);
		if (bForHistory)
		{
			RequestedFiles.insert(Relative);
		}
	};
	for (const FString& File : Request.Files)
	{
		AddRequested(File, true);
	}
	for (const FString& File : Request.AlsoRefresh)
	{
		AddRequested(File, false);
	}
	const std::vector<std::string> EarlyCandidates = Candidates;

	// Each git command costs a process start (about 80 ms on Windows), and status on a large repository about
	// 0.35 s, so the independent ones run at the same time: about 0.4 s in all instead of 1.2 s.
	using namespace UE::Tasks;
	std::string BranchError;
	const FTask BranchTask = Launch(UE_SOURCE_LOCATION, [&Repository, &BranchError]()
	{
		Repository->RefreshBranch(BranchError); // branches can change outside the editor
	}, ETaskPriority::BackgroundNormal);

	// What the server has that we don't (as of the last fetch). Fails harmlessly without an upstream or commits.
	FGitPathSet Incoming;
	const FTask IncomingTask = Launch(UE_SOURCE_LOCATION, [&Repository, &Connection, &OutSummary, &Incoming]()
	{
		const FGitProcessResult Counts = Repository->RunGit({ "rev-list", "--left-right", "--count", "HEAD...@{upstream}" });
		const std::vector<std::string> Parts = GitUnreal::SplitWhitespace(GitUnreal::Trim(Counts.StdOutString()));
		if (Counts.Succeeded() && Parts.size() == 2)
		{
			OutSummary.Ahead = static_cast<int32>(GitUnreal::ParseInt(Parts[0], 0));
			OutSummary.Behind = static_cast<int32>(GitUnreal::ParseInt(Parts[1], 0));
			if (OutSummary.Behind > 0 && Connection.Workflow)
			{
				std::string IncomingError;
				Connection.Workflow->GetIncomingPaths(Incoming, IncomingError);
			}
		}
	}, ETaskPriority::BackgroundNormal);

	// Files in local commits that never reached the server (a check-in whose push failed).
	FGitPathSet Unpushed;
	const FTask UnpushedTask = Launch(UE_SOURCE_LOCATION, [&Repository, &Unpushed]()
	{
		std::string UnpushedError;
		Repository->GetUnpushedPaths(Unpushed, UnpushedError);
	}, ETaskPriority::BackgroundNormal);

	FGitPathSet Tracked;
	TGitPathMap<int64_t> Sizes;
	bool bTrackedOk = true;
	const FTask TrackedTask = Launch(UE_SOURCE_LOCATION, [&Repository, &EarlyCandidates, &Tracked, &Sizes, &bTrackedOk]()
	{
		bTrackedOk = StatusQueryPathsInIndex(*Repository, EarlyCandidates, Tracked, Sizes);
	}, ETaskPriority::BackgroundNormal);

	FGitPathSet Lockable;
	std::string LockableError;
	bool bLockableOk = true;
	const FTask LockableTask = Launch(UE_SOURCE_LOCATION, [&Repository, &EarlyCandidates, &Lockable, &LockableError, &bLockableOk]()
	{
		bLockableOk = EarlyCandidates.empty() || Repository->GetLockablePaths(EarlyCandidates, Lockable, LockableError);
	}, ETaskPriority::BackgroundNormal);

	FGitStatusSnapshot Status;
	const bool bStatusOk = Repository->GetStatus(Status, Error);
	Wait(TArray<FTask>{ BranchTask, IncomingTask, UnpushedTask, TrackedTask, LockableTask }); // the tasks use locals: always wait
	if (!bStatusOk)
	{
		OutErrors.Add(ToUe(Error));
		return false;
	}
	if (!bTrackedOk)
	{
		OutErrors.Add(TEXT("could not read file states from the index"));
		return false;
	}
	if (!bLockableOk)
	{
		OutErrors.Add(ToUe(LockableError));
		return false;
	}

	// A pull, commit or branch switch outside the editor runs git-lfs's hooks, which make files we hold read-only.
	// They would show as checked out and refuse to save. The branch is known by now, so these are its locks.
	if (OutSummary.bLocksKnown && Connection.LockManager->HasRefreshed())
	{
		Connection.LockManager->RestoreWritable();
	}

	OutSummary.bValid = true;
	OutSummary.Branch = ToUe(Repository->GetBranch());
	OutSummary.HeadCommit = ToUe(Status.Branch.HeadCommit);

	TGitPathMap<const FGitStatusEntry*> StatusByPath;
	FGitPathSet RenameSources;
	for (const FGitStatusEntry& Entry : Status.Entries)
	{
		if (Entry.Kind == EGitStatusEntryKind::Ignored)
		{
			continue;
		}
		StatusByPath[Entry.Path] = &Entry;
		AddCandidate(Entry.Path);
		++OutSummary.LocalChanges;
		if (!Entry.OriginalPath.empty())
		{
			RenameSources.insert(Entry.OriginalPath);
			AddCandidate(Entry.OriginalPath);
		}
	}

	for (const std::string& Path : Unpushed)
	{
		AddCandidate(Path);
	}

	if (Request.bIncludeIncoming)
	{
		for (const std::string& Path : Incoming)
		{
			AddCandidate(Path); // files that are new on the server aren't in our index, and are left out below
		}
	}

	// Changed and unpushed files that weren't locked or requested still need the lockable attribute, and
	// unpushed ones that git status doesn't list need the tracked check (deleted in that commit: left out).
	std::vector<std::string> LateCandidates;
	std::vector<std::string> LateUnmentioned;
	for (size_t Index = EarlyCandidates.size(); Index < Candidates.size(); ++Index)
	{
		LateCandidates.push_back(Candidates[Index]);
		if (StatusByPath.count(Candidates[Index]) == 0 && RenameSources.count(Candidates[Index]) == 0)
		{
			LateUnmentioned.push_back(Candidates[Index]);
		}
	}
	if (!LateUnmentioned.empty())
	{
		FGitPathSet LateTracked;
		if (!StatusQueryPathsInIndex(*Repository, LateUnmentioned, LateTracked, Sizes))
		{
			OutErrors.Add(TEXT("could not read file states from the index"));
			return false;
		}
		Tracked.insert(LateTracked.begin(), LateTracked.end());
		FGitPathSet Dropped;
		for (const std::string& Path : LateUnmentioned)
		{
			if (LateTracked.count(Path) == 0)
			{
				Dropped.insert(Path);
			}
		}
		auto IsDropped = [&Dropped](const std::string& Path) { return Dropped.count(Path) > 0; };
		Candidates.erase(std::remove_if(Candidates.begin(), Candidates.end(), IsDropped), Candidates.end());
		LateCandidates.erase(std::remove_if(LateCandidates.begin(), LateCandidates.end(), IsDropped), LateCandidates.end());
	}
	if (!LateCandidates.empty())
	{
		FGitPathSet LateLockable;
		if (!Repository->GetLockablePaths(LateCandidates, LateLockable, Error))
		{
			OutErrors.Add(ToUe(Error));
			return false;
		}
		Lockable.insert(LateLockable.begin(), LateLockable.end());
	}

	OutFiles.Reserve(static_cast<int32>(Candidates.size()) + Outside.Num());
	for (const std::string& Path : Candidates)
	{
		FGitUnrealFileData& Data = OutFiles.AddDefaulted_GetRef();
		Data.Filename = ToUe(Repository->ToAbsolutePath(Path));
		const auto Entry = StatusByPath.find(Path);
		if (Entry != StatusByPath.end())
		{
			Data.State = StatusQueryStateFromEntry(*Entry->second);
		}
		else if (RenameSources.count(Path) > 0)
		{
			Data.State = EGitUnrealWorkingState::Deleted; // the old half of a rename
		}
		else if (Tracked.count(Path) > 0)
		{
			Data.State = EGitUnrealWorkingState::Unchanged;
		}
		else if (Path.find('\n') != std::string::npos)
		{
			Data.State = EGitUnrealWorkingState::Unknown;
		}
		else
		{
			// Not in the index and not listed by status: untracked files are listed unless ignored.
			Data.State = IFileManager::Get().FileExists(*Data.Filename) ? EGitUnrealWorkingState::Ignored : EGitUnrealWorkingState::Untracked;
		}
		// Without a lock server a lockable file can't be checked out, so it's treated as an ordinary file
		// (offering a checkout that can't lock would be worse).
		Data.bLockable = Lockable.count(Path) > 0 && Connection.LockManager;
		Data.bNotAtHead = Incoming.count(Path) > 0;
		Data.bUnpushed = Unpushed.count(Path) > 0;
		if (Connection.LockManager)
		{
			const FGitLockState Lock = Connection.LockManager->GetState(Path);
			if (Lock.bLocked)
			{
				Data.bLockedByUs = Lock.bOurs;
				Data.LockOwner = Lock.bOurs ? FString() : (Lock.Lock.OwnerName.empty() ? FString(TEXT("someone else")) : ToUe(Lock.Lock.OwnerName));
			}
		}
		if (Request.bHistory && RequestedFiles.count(Path) > 0)
		{
			Data.bHasHistory = true;
			StatusQueryHistory(Repository, Path, Data.Filename, Data.History);
			if (Data.History.Num() > 0)
			{
				const auto Size = Sizes.find(Path);
				Data.History[0]->FileSize = Size == Sizes.end() ? 0 : static_cast<int32>(FMath::Min<int64>(Size->second, MAX_int32));
			}
		}
	}
	for (const FString& Absolute : Outside)
	{
		FGitUnrealFileData& Data = OutFiles.AddDefaulted_GetRef();
		Data.Filename = Absolute;
		Data.State = EGitUnrealWorkingState::Unknown;
	}
	return true;
}
