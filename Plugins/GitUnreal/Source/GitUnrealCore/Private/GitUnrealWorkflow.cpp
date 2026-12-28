#include "GitUnrealWorkflow.h"

#include "GitUnrealRepository.h"
#include "GitUnrealStatus.h"

#include <algorithm>
#include <cstring>

using namespace GitUnreal;

namespace
{
	std::string WorkflowJoin(const std::vector<std::string>& Items, size_t MaxItems = 10)
	{
		std::string Text;
		for (size_t Index = 0; Index < Items.size() && Index < MaxItems; ++Index)
		{
			Text += (Index > 0 ? ", " : "") + Items[Index];
		}
		if (Items.size() > MaxItems)
		{
			Text += Format(" and %d more", static_cast<int>(Items.size() - MaxItems));
		}
		return Text;
	}

	/** Appends Path unless it's already there (case ignored, as everywhere in the workflow). */
	void WorkflowAddUnique(std::vector<std::string>& Items, const std::string& Path)
	{
		for (const std::string& Item : Items)
		{
			if (EqualsIgnoreCaseAscii(Item, Path))
			{
				return;
			}
		}
		Items.push_back(Path);
	}

	/** Every path git reports as changed, untracked or conflicted (ignored files excluded). */
	TGitPathMap<FGitStatusEntry> WorkflowIndexStatus(const FGitStatusSnapshot& Snapshot)
	{
		TGitPathMap<FGitStatusEntry> ByPath;
		for (const FGitStatusEntry& Entry : Snapshot.Entries)
		{
			if (Entry.Kind != EGitStatusEntryKind::Ignored)
			{
				ByPath[Entry.Path] = Entry;
			}
		}
		return ByPath;
	}

	const FGitStatusEntry* WorkflowFind(const TGitPathMap<FGitStatusEntry>& ByPath, const std::string& Path)
	{
		const auto Found = ByPath.find(Path);
		return Found == ByPath.end() ? nullptr : &Found->second;
	}

	/** A file that isn't in HEAD: untracked, or staged as new. */
	bool WorkflowIsNewFile(const FGitStatusEntry& Entry)
	{
		return Entry.Kind == EGitStatusEntryKind::Untracked || (Entry.Kind == EGitStatusEntryKind::Changed && Entry.IndexState == 'A');
	}

	/** Which of Paths have `filter=lfs`. */
	bool WorkflowGetLfsPaths(const FGitRepository& Repository, const std::vector<std::string>& Paths, FGitPathSet& OutLfs, std::string& OutError)
	{
		OutLfs.clear();
		if (Paths.empty())
		{
			return true;
		}
		std::vector<uint8_t> Input;
		for (const std::string& Path : Paths)
		{
			Input.insert(Input.end(), Path.begin(), Path.end());
			Input.push_back(0);
		}
		const FGitProcessResult Result = Repository.RunGitWithStdIn({ "check-attr", "-z", "--stdin", "filter" }, std::move(Input));
		if (!Result.Succeeded())
		{
			OutError = "git check-attr filter failed (" + Result.Describe() + ")";
			return false;
		}
		// -z output: <path> NUL <attribute> NUL <value> NUL, repeated.
		const std::vector<std::string> Fields = FGitRepository::SplitNulSeparated(Result.StdOut);
		for (size_t Index = 0; Index + 2 < Fields.size(); Index += 3)
		{
			if (Fields[Index + 2] == "lfs")
			{
				OutLfs.insert(Fields[Index]);
			}
		}
		return true;
	}

	/** What to do about a passphrase prompt, which the core never shows (see RepositoryNoPromptEnvironment). */
	std::string WorkflowPassphraseHint(const FGitProcessResult& Result)
	{
		const std::string StdErr = Result.StdErrString();
		const bool bHostKey = Contains(StdErr, "Host key verification failed"); // the other thing ssh asks about
		return !bHostKey && (Contains(StdErr, "ssh_askpass") || Contains(StdErr, "incorrect passphrase"))
			? ". Your SSH key needs a passphrase, which can't be asked for here: load the key into ssh-agent (ssh-add) and try again"
			: "";
	}

	std::vector<std::string> WorkflowToVector(const FGitPathSet& Paths)
	{
		return std::vector<std::string>(Paths.begin(), Paths.end());
	}
}

FGitWorkflow::FGitWorkflow(std::shared_ptr<FGitRepository> InRepository, std::shared_ptr<FGitLockManager> InLockManager, const FGitWorkflowSettings& InSettings)
	: Repository(std::move(InRepository))
	, LockManager(std::move(InLockManager))
	, Settings(InSettings)
{
}

bool FGitWorkflow::CheckUpstream(std::string& OutError) const
{
	std::string Error;
	if (!Repository->RefreshBranch(Error))
	{
		OutError = Error;
		return false;
	}
	if (Repository->GetBranch().empty())
	{
		OutError = "HEAD is detached; switch to a branch first";
		return false;
	}
	if (Repository->GetUpstreamRemote().empty() || Repository->GetUpstreamMergeRef().empty())
	{
		OutError = "branch '" + Repository->GetBranch() + "' has no upstream; push it once with `git push -u` first";
		return false;
	}
	return true;
}

bool FGitWorkflow::Fetch(std::string& OutError, bool bUnattended)
{
	if (!CheckUpstream(OutError))
	{
		return false;
	}
	const FGitProcessResult Result = bUnattended
		? Repository->RunGit({ "-c", "credential.interactive=false", "fetch", "-q", "--no-auto-maintenance", Repository->GetUpstreamRemote() }, false, 30.0)
		: Repository->RunGit({ "fetch", "-q", Repository->GetUpstreamRemote() }, false, Settings.NetworkTimeoutSeconds);
	if (!Result.Succeeded())
	{
		OutError = "git fetch failed (" + Result.Describe() + ")" + WorkflowPassphraseHint(Result);
		return false;
	}
	return true;
}

bool FGitWorkflow::GetIncomingPaths(FGitPathSet& OutPaths, std::string& OutError) const
{
	OutPaths.clear();
	FGitProcessResult Result;
	if (Repository->HasCommits())
	{
		// Three dots: from the merge base to the upstream, so our own commits don't count as incoming.
		Result = Repository->RunGit({ "diff", "--name-only", "-z", "--no-renames", "HEAD...@{upstream}" });
	}
	else
	{
		Result = Repository->RunGit({ "ls-tree", "-r", "--name-only", "-z", "@{upstream}" });
	}
	if (!Result.Succeeded())
	{
		OutError = "listing incoming changes failed (" + Result.Describe() + ")";
		return false;
	}
	for (const std::string& Path : FGitRepository::SplitNulSeparated(Result.StdOut))
	{
		OutPaths.insert(Path);
	}
	return true;
}

bool FGitWorkflow::CheckLfsPrePushHook(std::string& OutError) const
{
	// --git-path honours core.hooksPath.
	const FGitProcessResult Result = Repository->RunGit({ "rev-parse", "--git-path", "hooks/pre-push" });
	std::string HookPath = Result.Succeeded() ? Trim(Result.StdOutString()) : std::string();
	if (!HookPath.empty())
	{
		// Relative paths are relative to the working-tree root; JoinPath keeps an absolute one as it is.
		const bool bAbsolute = HookPath[0] == '/' || (HookPath.size() > 1 && HookPath[1] == ':');
		HookPath = bAbsolute ? HookPath : JoinPath(Repository->GetRoot(), HookPath);
	}
	std::string Hook;
	if (HookPath.empty() || !ReadFileText(HookPath, Hook) || !(Contains(Hook, "git lfs pre-push") || Contains(Hook, "git-lfs pre-push")))
	{
		OutError = "the git-lfs pre-push hook isn't installed, so a push could reach the server without its LFS files; run `git lfs install` in the repository";
		return false;
	}
	return true;
}

bool FGitWorkflow::IsLfsPointerFile(const std::string& RelativePath) const
{
	const std::string Absolute = Repository->ToAbsolutePath(RelativePath);
	const int64_t Size = FileSize(Absolute);
	if (Size <= 0 || Size > 1024)
	{
		return false; // pointer files are about 130 bytes
	}
	std::vector<uint8_t> Bytes;
	if (!ReadFileBytes(Absolute, Bytes))
	{
		return false;
	}
	static const char Prefix[] = "version https://git-lfs.github.com/spec/v1";
	const size_t PrefixLength = sizeof(Prefix) - 1;
	return Bytes.size() >= PrefixLength && std::memcmp(Bytes.data(), Prefix, PrefixLength) == 0;
}

bool FGitWorkflow::Push(std::string& OutError, bool& bOutRejectedAsStale, const std::string& Commit)
{
	bOutRejectedAsStale = false;
	const FGitProcessResult Result = Repository->RunGit(
		{ "push", "--porcelain", Repository->GetUpstreamRemote(), Commit + ":" + Repository->GetUpstreamMergeRef() },
		false, Settings.NetworkTimeoutSeconds);
	if (Result.Succeeded())
	{
		return true;
	}
	// Porcelain: a rejected ref is a line starting with "!", with the reason in parentheses.
	for (const std::string& Line : SplitLines(Result.StdOutString()))
	{
		if (StartsWith(Line, "!") && (Contains(Line, "fetch first") || Contains(Line, "non-fast-forward")))
		{
			bOutRejectedAsStale = true;
		}
	}
	OutError = "git push failed (" + Result.Describe() + ")" + WorkflowPassphraseHint(Result);
	return false;
}

bool FGitWorkflow::CreateUpstreamMerge(std::string& OutCommitId, std::vector<std::string>& OutConflicts, std::string& OutError)
{
	OutCommitId.clear();
	const std::vector<std::string> Commits = SplitLines(Repository->RunGit({ "rev-parse", "HEAD", "@{upstream}" }).StdOutString());
	if (Commits.size() != 2)
	{
		OutError = "could not read the commits to merge";
		return false;
	}
	// Exit code 0: merged cleanly, 1: conflicts, anything else: failed. Output: the tree, then the conflicted files.
	const FGitProcessResult Merged = Repository->RunGit({ "merge-tree", "--write-tree", "-z", "--name-only", "--no-messages", Commits[0], Commits[1] });
	const std::vector<std::string> Fields = FGitRepository::SplitNulSeparated(Merged.StdOut);
	if (Merged.bLaunched && !Merged.bTimedOut && Merged.ExitCode == 1 && Fields.size() > 1)
	{
		OutConflicts.assign(Fields.begin() + 1, Fields.end());
		OutError = "your unpushed commits conflict with the server in " + WorkflowJoin(OutConflicts) + "; no files were changed";
		return false;
	}
	if (!Merged.Succeeded() || Fields.empty())
	{
		OutError = "merging failed (" + Merged.Describe() + ")";
		return false;
	}
	std::vector<std::string> Arguments = { "commit-tree", Fields[0], "-p", Commits[0], "-p", Commits[1], "-m",
		"Merge branch '" + Repository->GetBranch() + "' of " + Repository->GetUpstreamRemote() };
	// commit-tree ignores commit.gpgsign, but a server that requires signed commits would reject the merge.
	if (Trim(Repository->RunGit({ "config", "--type=bool", "commit.gpgsign" }).StdOutString()) == "true")
	{
		Arguments.push_back("-S");
	}
	const FGitProcessResult Commit = Repository->RunGit(Arguments);
	OutCommitId = Trim(Commit.StdOutString());
	if (!Commit.Succeeded() || OutCommitId.empty())
	{
		OutCommitId.clear();
		OutError = "creating the merge commit failed (" + Commit.Describe() + ")" + WorkflowPassphraseHint(Commit);
		return false;
	}
	return true;
}

bool FGitWorkflow::MergeUpstreamKeepingStaged(std::vector<std::string>& OutConflicts, std::string& OutError)
{
	std::string CommitId;
	if (!CreateUpstreamMerge(CommitId, OutConflicts, OutError))
	{
		return false;
	}
	const FGitProcessResult Updated = Repository->RunGit({ "merge", "--ff-only", "-q", CommitId }, true, Settings.NetworkTimeoutSeconds);
	if (!Updated.Succeeded())
	{
		OutError = "updating failed (" + Updated.Describe() + ")";
		return false;
	}
	return true;
}

FGitWorkflowResult FGitWorkflow::CheckOut(const std::vector<std::string>& RelativePaths, bool bFetchFirst)
{
	FGitWorkflowResult Out;
	std::string Error;

	std::string UpstreamError;
	const bool bHasUpstream = CheckUpstream(UpstreamError);
	auto RefuseIncoming = [&]()
	{
		FGitPathSet Incoming;
		if (!GetIncomingPaths(Incoming, Error))
		{
			Out.Error = Error;
			return true;
		}
		for (const std::string& Path : RelativePaths)
		{
			if (Incoming.count(Path))
			{
				Out.BlockingPaths.push_back(Path);
			}
		}
		if (!Out.BlockingPaths.empty())
		{
			Out.Error = "changed on the server since your copy; sync before checking out: " + WorkflowJoin(Out.BlockingPaths);
			return true;
		}
		return false;
	};
	if (bHasUpstream)
	{
		if (!LockManager && bFetchFirst && !Fetch(Error))
		{
			Out.Error = Error;
			return Out;
		}
		// With locks, this first look uses the last fetch: it saves locking files already known to be old.
		if (RefuseIncoming())
		{
			return Out;
		}
	}
	else
	{
		Out.Messages.push_back("Not checked against the server: " + UpstreamError + ".");
	}

	if (!LockManager)
	{
		// A checkout of a lockable file must never look done without a lock.
		FGitPathSet Lockable;
		if (!Repository->GetLockablePaths(RelativePaths, Lockable, Error))
		{
			Out.Error = Error;
			return Out;
		}
		if (!Lockable.empty())
		{
			Out.BlockingPaths = WorkflowToVector(Lockable);
			Out.Error = "can't lock: this repository has no Git LFS lock server (no lfs.url and no remote): " + WorkflowJoin(Out.BlockingPaths);
			return Out;
		}
		Out.Messages.push_back("This repository doesn't use locking.");
		Out.bSucceeded = true;
		return Out;
	}

	Out.LockResults = LockManager->Lock(RelativePaths);
	std::vector<std::string> Taken;
	bool bAnyHeld = false;
	for (const FGitLockOpResult& Result : Out.LockResults)
	{
		bAnyHeld |= Result.Succeeded();
		if (Result.Outcome == EGitLockOpOutcome::Succeeded)
		{
			Taken.push_back(Result.Path);
		}
	}
	if (bHasUpstream && bFetchFirst && bAnyHeld)
	{
		const bool bFetched = Fetch(Error);
		if (!bFetched)
		{
			Out.Error = Error;
		}
		if (!bFetched || RefuseIncoming())
		{
			for (const FGitLockOpResult& Result : LockManager->ReleaseJustTaken(Taken))
			{
				if (!Result.Succeeded())
				{
					Out.Messages.push_back("Still locked: " + Result.Path + " (" + (Result.Message.empty() ? std::string("not released") : Result.Message) + ").");
				}
			}
			Out.LockResults.clear();
			return Out;
		}
	}
	std::vector<std::string> Failed;
	std::string Reason; // the first one: when the server refuses many files, it's nearly always the same
	for (const FGitLockOpResult& Result : Out.LockResults)
	{
		if (!Result.Succeeded())
		{
			if (Reason.empty() && Result.Outcome == EGitLockOpOutcome::Failed)
			{
				Reason = Result.Message;
			}
			Failed.push_back(Result.OwnerName.empty() ? Result.Path : Result.Path + " (locked by " + Result.OwnerName + ")");
			Out.BlockingPaths.push_back(Result.Path);
		}
	}
	Out.bSucceeded = Failed.empty();
	if (!Out.bSucceeded)
	{
		Out.Error = "could not lock: " + WorkflowJoin(Failed) + (Reason.empty() ? "" : ": " + Reason);
	}
	return Out;
}

FGitWorkflowResult FGitWorkflow::Revert(const std::vector<std::string>& RelativePaths)
{
	FGitWorkflowResult Out;
	if (Settings.BackupRoot.empty())
	{
		Out.Error = "no backup folder configured; refusing to revert";
		return Out;
	}

	FGitStatusSnapshot Status;
	std::string Error;
	if (!Repository->GetStatus(Status, Error))
	{
		Out.Error = Error;
		return Out;
	}
	const TGitPathMap<FGitStatusEntry> ByPath = WorkflowIndexStatus(Status);
	const bool bHasHead = Repository->HasCommits();

	std::vector<std::string> ToRestore; // back to HEAD, index and working tree
	std::vector<std::string> ToUnstage; // new in the index: remove from the index, keep the file
	std::vector<std::string> Touched;   // everything whose lock may be released
	for (const std::string& Path : RelativePaths)
	{
		WorkflowAddUnique(Touched, Path);
		const FGitStatusEntry* Entry = WorkflowFind(ByPath, Path);
		if (!Entry)
		{
			continue; // unchanged
		}
		if (Entry->Kind == EGitStatusEntryKind::Untracked)
		{
			Out.Messages.push_back(Path + " isn't under revision control; left as it is.");
		}
		else if (WorkflowIsNewFile(*Entry))
		{
			WorkflowAddUnique(ToUnstage, Entry->Path);
		}
		else if (Entry->Kind == EGitStatusEntryKind::Renamed)
		{
			WorkflowAddUnique(ToUnstage, Entry->Path);
			WorkflowAddUnique(ToRestore, Entry->OriginalPath);
			WorkflowAddUnique(Touched, Entry->OriginalPath);
		}
		else
		{
			WorkflowAddUnique(ToRestore, Entry->Path);
		}
	}
	if (!bHasHead && !ToRestore.empty())
	{
		Out.Error = "the repository has no commits to revert to";
		return Out;
	}

	// Back up every file we are about to change before changing any of them.
	if (!ToRestore.empty() || !ToUnstage.empty())
	{
		Out.BackupFolder = JoinPath(Settings.BackupRoot, LocalTimestamp() + "-" + RandomId().substr(0, 8));
		std::vector<std::string> ToBackUp = ToRestore;
		ToBackUp.insert(ToBackUp.end(), ToUnstage.begin(), ToUnstage.end());
		for (const std::string& Path : ToBackUp)
		{
			const std::string Source = Repository->ToAbsolutePath(Path);
			if (!FileExists(Source))
			{
				continue; // deleted locally: nothing to save
			}
			const std::string Target = JoinPath(Out.BackupFolder, Path);
			if (!CopyFileTo(Source, Target))
			{
				Out.Error = "could not back up " + Path + " to " + Target + "; nothing was reverted";
				Out.BlockingPaths.push_back(Path);
				return Out;
			}
		}
		Out.Messages.push_back("Backed up to " + Out.BackupFolder + ".");
	}

	if (!ToUnstage.empty())
	{
		// -f: without it git refuses a file saved again after it was staged. --cached never touches the file on
		// disk, and it's backed up above.
		const FGitProcessResult Result = Repository->RunGitWithPaths({ "rm", "--cached", "-f", "-q", "--ignore-unmatch" }, ToUnstage, true);
		if (!Result.Succeeded())
		{
			Out.Error = "unstaging new files failed (" + Result.Describe() + ")";
			return Out;
		}
	}
	if (!ToRestore.empty())
	{
		const FGitProcessResult Result = Repository->RunGitWithPaths({ "restore", "--source=HEAD", "--staged", "--worktree" }, ToRestore, true);
		if (!Result.Succeeded())
		{
			Out.Error = "restoring files failed (" + Result.Describe() + ")";
			return Out;
		}
	}

	if (LockManager)
	{
		std::string RefreshError;
		if (!LockManager->HasRefreshed() && !LockManager->Refresh(RefreshError))
		{
			Out.Messages.push_back("Reverted, but locks could not be read, so none were released: " + RefreshError);
		}
		std::vector<std::string> ToUnlock;
		for (const std::string& Path : Touched)
		{
			const FGitLockState State = LockManager->GetState(Path);
			if (State.bLocked && State.bOurs)
			{
				ToUnlock.push_back(Path);
			}
		}
		Out.LockResults = LockManager->Unlock(ToUnlock);
		for (const FGitLockOpResult& Result : Out.LockResults)
		{
			if (!Result.Succeeded())
			{
				Out.Messages.push_back("Still locked: " + Result.Path + " (" + (Result.Message.empty() ? std::string("not released") : Result.Message) + ").");
			}
		}
		// Restored files now match HEAD: lockable ones we don't hold go back to read-only.
		LockManager->ApplyReadOnlyFlags(ToRestore);
	}
	Out.bSucceeded = true;
	return Out;
}

FGitWorkflowResult FGitWorkflow::CheckIn(const std::vector<std::string>& RelativePaths, const std::string& Message, bool bKeepCheckedOut)
{
	FGitWorkflowResult Out;
	std::string Error;
	if (Trim(Message).empty())
	{
		Out.Error = "a check-in needs a description";
		return Out;
	}
	if (!CheckUpstream(Error))
	{
		Out.Error = Error;
		return Out;
	}
	std::string InProgress;
	if (Repository->IsOperationInProgress(InProgress))
	{
		Out.Error = InProgress + " is in progress; finish or abort it first";
		return Out;
	}

	FGitStatusSnapshot Status;
	if (!Repository->GetStatus(Status, Error))
	{
		Out.Error = Error;
		return Out;
	}
	const TGitPathMap<FGitStatusEntry> ByPath = WorkflowIndexStatus(Status);

	std::vector<std::string> Targets;
	std::vector<std::string> ToAdd;
	std::vector<std::string> Unchanged;
	for (const std::string& Path : RelativePaths)
	{
		const FGitStatusEntry* Entry = WorkflowFind(ByPath, Path);
		if (!Entry)
		{
			Unchanged.push_back(Path);
			continue;
		}
		if (Entry->IsConflicted())
		{
			Out.BlockingPaths.push_back(Path);
			continue;
		}
		// git's spelling of the path, so pathspecs match exactly.
		WorkflowAddUnique(Targets, Entry->Path);
		if (Entry->Kind == EGitStatusEntryKind::Untracked)
		{
			ToAdd.push_back(Entry->Path);
		}
		if (Entry->Kind == EGitStatusEntryKind::Renamed)
		{
			WorkflowAddUnique(Targets, Entry->OriginalPath); // the deletion half of the rename
		}
	}
	if (!Out.BlockingPaths.empty())
	{
		Out.Error = "resolve conflicts first: " + WorkflowJoin(Out.BlockingPaths);
		return Out;
	}

	// Files without new changes may still be in local commits that never reached the server (a check-in
	// whose push failed). Checking them in pushes those commits and then releases their locks; without
	// this, such work and its locks would be stuck (the lock manager rightly won't release unpushed files).
	std::vector<std::string> PushOnly;
	if (!Unchanged.empty())
	{
		FGitPathSet Unpushed;
		if (!Repository->GetUnpushedPaths(Unpushed, Error))
		{
			Out.Error = Error;
			return Out;
		}
		for (const std::string& Path : Unchanged)
		{
			if (Unpushed.count(Path))
			{
				PushOnly.push_back(Path);
			}
			else
			{
				Out.Messages.push_back(Path + " has no changes; skipped.");
			}
		}
	}
	if (Targets.empty() && PushOnly.empty())
	{
		Out.Error = "nothing to check in";
		return Out;
	}
	std::vector<std::string> AllPaths = Targets;
	AllPaths.insert(AllPaths.end(), PushOnly.begin(), PushOnly.end());

	// Lockable files that already exist must be locked by us: otherwise someone else may be changing them.
	FGitPathSet Lockable;
	if (LockManager)
	{
		if (!Repository->GetLockablePaths(AllPaths, Lockable, Error))
		{
			Out.Error = Error;
			return Out;
		}
		// Always ask the server: a lock we remember as ours may have been released by force and taken by someone else.
		if (!Lockable.empty() && !LockManager->Refresh(Error))
		{
			Out.Error = "could not read locks from the server, so nothing was committed: " + Error;
			return Out;
		}
		std::vector<std::string> NotOurs;
		for (const std::string& Path : Targets)
		{
			const FGitStatusEntry* Entry = WorkflowFind(ByPath, Path);
			const bool bNew = Entry && WorkflowIsNewFile(*Entry);
			if (!Lockable.count(Path) || bNew)
			{
				continue;
			}
			const FGitLockState State = LockManager->GetState(Path);
			if (!State.bLocked || !State.bOurs)
			{
				Out.BlockingPaths.push_back(Path);
				NotOurs.push_back(State.bLocked ? Path + " (locked by " + State.Lock.OwnerName + ")" : Path);
			}
		}
		if (!NotOurs.empty())
		{
			Out.Error = "check these out before checking in: " + WorkflowJoin(NotOurs);
			return Out;
		}
	}

	FGitPathSet LfsPaths;
	if (!WorkflowGetLfsPaths(*Repository, AllPaths, LfsPaths, Error))
	{
		Out.Error = Error;
		return Out;
	}
	if (!LfsPaths.empty() && !CheckLfsPrePushHook(Error))
	{
		Out.Error = Error;
		return Out;
	}

	if (!ToAdd.empty())
	{
		const FGitProcessResult Added = Repository->RunGitWithPaths({ "add" }, ToAdd, true);
		if (!Added.Succeeded())
		{
			Out.Error = "git add failed (" + Added.Describe() + ")";
			return Out;
		}
	}

	if (!Targets.empty())
	{
		// The message goes through a file: any character, any length, no quoting.
		const std::string MessageFile = JoinPath(JoinPath(Repository->GetGitDir(), "gitunreal"), "CHECKIN_MSG");
		if (!WriteFileText(MessageFile, Message))
		{
			Out.Error = "could not write " + MessageFile;
			return Out;
		}
		// --only: git commits exactly these paths through a temporary index, whatever else is staged, and
		// then updates the real index for these paths only.
		const FGitProcessResult Committed = Repository->RunGitWithPaths({ "commit", "-q", "--only", "-F", MessageFile }, Targets, true);
		RemoveFile(MessageFile);
		if (LockManager)
		{
			// git-lfs's post-commit hook doesn't know our locks. Now, not after the push: that can fail, and the
			// locks are then kept.
			LockManager->RestoreWritable();
		}
		if (!Committed.Succeeded())
		{
			Out.Error = "git commit failed (" + Committed.Describe() + ")" + WorkflowPassphraseHint(Committed);
			return Out;
		}
	}
	if (!PushOnly.empty())
	{
		Out.Messages.push_back("Pushing earlier local commits of: " + WorkflowJoin(PushOnly) + ".");
	}
	const FGitProcessResult Head = Repository->RunGit({ "rev-parse", "HEAD" });
	Out.CommitId = Trim(Head.StdOutString());

	// When the server moved on, push a merge made inside git instead of syncing: a sync here would replace files
	// the editor has loaded, for a check-in that has nothing to do with them. Someone may push again meanwhile.
	bool bStale = false;
	bool bPushed = Push(Error, bStale);
	for (int Attempt = 0; !bPushed && bStale && Attempt < 3; ++Attempt)
	{
		Out.bServerHasNewer = true;
		std::string MergeId;
		if (!Fetch(Error) || !CreateUpstreamMerge(MergeId, Out.BlockingPaths, Error))
		{
			break;
		}
		bPushed = Push(Error, bStale, MergeId);
	}
	if (!bPushed)
	{
		Out.Error = "committed locally but not pushed; locks are kept: " + Error;
		return Out;
	}
	Out.bPushed = true;
	if (Out.bServerHasNewer)
	{
		Out.Messages.push_back("The server has newer commits. Yours was merged with them there; your other files stay as they are until you sync.");
	}

	if (LockManager && !Lockable.empty())
	{
		std::vector<std::string> ToUnlock;
		std::vector<std::string> ToKeep;
		std::vector<std::string> ToLock;
		for (const std::string& Path : AllPaths)
		{
			const FGitLockState State = LockManager->GetState(Path);
			const bool bOurs = State.bLocked && State.bOurs;
			// A deleted file has nothing left to keep checked out.
			if (bKeepCheckedOut && Lockable.count(Path) && FileExists(Repository->ToAbsolutePath(Path)))
			{
				ToKeep.push_back(Path);
				if (!bOurs)
				{
					ToLock.push_back(Path); // new files are checked in without a lock
				}
			}
			else if (bOurs)
			{
				ToUnlock.push_back(Path);
			}
		}
		if (!ToLock.empty())
		{
			for (const FGitLockOpResult& Result : LockManager->Lock(ToLock))
			{
				if (!Result.Succeeded())
				{
					const std::string Reason = !Result.OwnerName.empty() ? "locked by " + Result.OwnerName : Result.Message.empty() ? std::string("not locked") : Result.Message;
					Out.Messages.push_back("Checked in, but not kept checked out: " + Result.Path + " (" + Reason + ").");
				}
			}
		}
		if (!ToKeep.empty())
		{
			// git-lfs's post-commit hook doesn't know our locks and may have made these files read-only.
			LockManager->ApplyReadOnlyFlags(ToKeep);
		}
		if (!ToUnlock.empty())
		{
			Out.LockResults = LockManager->Unlock(ToUnlock);
		}
		for (const FGitLockOpResult& Result : Out.LockResults)
		{
			if (!Result.Succeeded())
			{
				Out.Messages.push_back("Still locked: " + Result.Path + " (" + (Result.Message.empty() ? std::string("not released") : Result.Message) + ").");
			}
		}
	}
	Out.bSucceeded = true;
	return Out;
}

FGitWorkflowResult FGitWorkflow::Sync(const std::vector<std::string>& PathsInUse)
{
	FGitWorkflowResult Out;
	std::string Error;
	std::string InProgress;
	if (Repository->IsOperationInProgress(InProgress))
	{
		Out.Error = InProgress + " is in progress; finish or abort it first";
		return Out;
	}
	if (!Fetch(Error))
	{
		Out.Error = Error;
		return Out;
	}

	int Ahead = 0;
	int Behind = 0;
	if (Repository->HasCommits())
	{
		const FGitProcessResult Counts = Repository->RunGit({ "rev-list", "--left-right", "--count", "HEAD...@{upstream}" });
		const std::vector<std::string> Parts = SplitWhitespace(Counts.StdOutString());
		if (!Counts.Succeeded() || Parts.size() != 2)
		{
			Out.Error = "comparing with the upstream failed (" + Counts.Describe() + ")";
			return Out;
		}
		Ahead = static_cast<int>(ParseInt(Parts[0]));
		Behind = static_cast<int>(ParseInt(Parts[1]));
	}
	else
	{
		Behind = 1;
	}
	if (Behind == 0)
	{
		Out.Messages.push_back("Already up to date.");
		Out.bSucceeded = true;
		return Out;
	}

	FGitPathSet Incoming;
	if (!GetIncomingPaths(Incoming, Error))
	{
		Out.Error = Error;
		return Out;
	}
	const std::vector<std::string> IncomingList = WorkflowToVector(Incoming);

	// Refuse before touching anything if an incoming file has local work in it.
	std::vector<std::string> InUse = PathsInUse;
	bool bTrackedChanges = false;
	bool bStagedChanges = false;
	auto CheckLocalWork = [&]()
	{
		FGitStatusSnapshot Status;
		if (!Repository->GetStatus(Status, Out.Error))
		{
			return false;
		}
		FGitPathSet Protected; // case ignored: a case-only difference still blocks, which is the safe side
		bTrackedChanges = false;
		bStagedChanges = false;
		for (const FGitStatusEntry& Entry : Status.Entries)
		{
			if (Entry.Kind == EGitStatusEntryKind::Ignored)
			{
				continue;
			}
			Protected.insert(Entry.Path);
			if (!Entry.OriginalPath.empty())
			{
				Protected.insert(Entry.OriginalPath);
			}
			bTrackedChanges |= Entry.Kind != EGitStatusEntryKind::Untracked;
			bStagedChanges |= Entry.IsStaged();
		}
		Protected.insert(InUse.begin(), InUse.end());
		for (const std::string& Path : IncomingList)
		{
			if (Protected.count(Path))
			{
				Out.BlockingPaths.push_back(Path); // already sorted: Incoming is a sorted set
			}
		}
		if (!Out.BlockingPaths.empty())
		{
			Out.Error = "these files changed on the server and also have local changes or are open in the editor; check them in, revert them or save and close them first: " + WorkflowJoin(Out.BlockingPaths);
			return false;
		}
		return true;
	};
	if (!CheckLocalWork())
	{
		return Out;
	}

	// Let the editor release loaded files and name the ones with unsaved changes. It may ask the user something,
	// which is why the check comes first, and again afterwards: files can change while the question is open.
	if (Settings.BeforeIncomingUpdate)
	{
		std::vector<std::string> MoreInUse;
		if (!Settings.BeforeIncomingUpdate(IncomingList, MoreInUse, Error))
		{
			Out.Error = Error.empty() ? std::string("sync cancelled") : Error;
			return Out;
		}
		InUse.insert(InUse.end(), MoreInUse.begin(), MoreInUse.end());
		if (!CheckLocalWork())
		{
			return Out;
		}
	}

	// The update can replace files and still fail, for example if git is stopped partway or its answer is lost. The
	// editor must hear about those files, or it could save the old versions it has loaded over the new ones.
	auto GetHead = [this]() { return Trim(Repository->RunGit({ "rev-parse", "-q", "--verify", "HEAD" }).StdOutString()); };
	const std::string HeadBefore = GetHead();
	auto Report = [this](const std::vector<std::string>& Replaced)
	{
		// First the read-only flags, which git doesn't keep: a file nobody checked out must not be left writable.
		if (LockManager)
		{
			LockManager->ApplyReadOnlyFlags(Replaced);
		}
		if (Settings.AfterIncomingUpdate)
		{
			Settings.AfterIncomingUpdate(Replaced);
		}
	};
	auto ReportReplacedFiles = [&]()
	{
		FGitStatusSnapshot Status;
		std::string StatusError;
		std::vector<std::string> Replaced;
		if (GetHead() != HeadBefore || !Repository->GetStatus(Status, StatusError))
		{
			Replaced = IncomingList; // all of them, or unknown
		}
		else
		{
			// None of them had local changes before, so one that differs from HEAD now was replaced.
			FGitPathSet Changed;
			for (const FGitStatusEntry& Entry : Status.Entries)
			{
				Changed.insert(Entry.Path);
				if (!Entry.OriginalPath.empty())
				{
					Changed.insert(Entry.OriginalPath);
				}
			}
			for (const std::string& Path : IncomingList)
			{
				if (Changed.count(Path))
				{
					Replaced.push_back(Path);
				}
			}
		}
		if (!Replaced.empty())
		{
			Report(Replaced);
		}
	};

	// Fast-forward when we have no local commits. Otherwise merge: unlike a rebase, it only writes the incoming
	// files, and git aborts it cleanly on a conflict. (bTrackedChanges is noted for the message only.)
	const bool bFastForward = Ahead == 0;
	const bool bKeepStaged = !bFastForward && bStagedChanges;
	// git-lfs's post-merge hook makes every lockable file in the repository read-only, not just the incoming ones,
	// unless git-lfs itself took the lock. That includes new files that are only staged.
	auto UndoMergeHook = [&]()
	{
		if (!LockManager)
		{
			return;
		}
		std::vector<std::string> NewFiles;
		FGitStatusSnapshot Status;
		std::string StatusError;
		if (bStagedChanges && Repository->GetStatus(Status, StatusError))
		{
			for (const FGitStatusEntry& Entry : Status.Entries)
			{
				if (Entry.Kind == EGitStatusEntryKind::Changed && Entry.IndexState == 'A')
				{
					NewFiles.push_back(Entry.Path);
				}
			}
		}
		LockManager->RestoreWritable(NewFiles);
	};
	FGitProcessResult Updated;
	if (bKeepStaged)
	{
		// git merge refuses when anything at all is staged, and the editor stages every new asset.
		const bool bMerged = MergeUpstreamKeepingStaged(Out.BlockingPaths, Out.Error);
		UndoMergeHook();
		if (!bMerged)
		{
			ReportReplacedFiles();
			return Out;
		}
	}
	else
	{
		Updated = bFastForward
			? Repository->RunGit({ "merge", "--ff-only", "-q", "@{upstream}" }, true, Settings.NetworkTimeoutSeconds)
			: Repository->RunGit({ "merge", "--no-edit", "-q", "@{upstream}" }, true, Settings.NetworkTimeoutSeconds);
		UndoMergeHook();
	}
	if (!bKeepStaged && !Updated.Succeeded())
	{
		std::string What;
		if (Repository->IsOperationInProgress(What))
		{
			const FGitProcessResult Conflicts = Repository->RunGit({ "diff", "--name-only", "--diff-filter=U", "-z" });
			Out.BlockingPaths = FGitRepository::SplitNulSeparated(Conflicts.StdOut);
			const FGitProcessResult Aborted = Repository->RunGit({ "merge", "--abort" }, true);
			Out.Error = "your unpushed commits conflict with the server in " + WorkflowJoin(Out.BlockingPaths) + "; the merge was undone"
				+ (Aborted.Succeeded() ? "" : ", but `git merge --abort` failed: check the repository");
		}
		else
		{
			Out.Error = "updating failed (" + Updated.Describe() + ")" + WorkflowPassphraseHint(Updated);
		}
		ReportReplacedFiles();
		return Out;
	}
	Out.Messages.push_back(bFastForward
		? Format("Updated %d files.", static_cast<int>(Incoming.size()))
		: Format("Merged %d incoming files with %d unpushed commits%s.", static_cast<int>(Incoming.size()), Ahead, bTrackedChanges ? " (local changes kept)" : ""));

	// Content check: an LFS file still in pointer form means the LFS object wasn't downloaded.
	std::vector<std::string> Existing;
	for (const std::string& Path : IncomingList)
	{
		if (FileExists(Repository->ToAbsolutePath(Path)))
		{
			Existing.push_back(Path);
		}
	}
	FGitPathSet LfsPaths;
	if (!WorkflowGetLfsPaths(*Repository, Existing, LfsPaths, Error))
	{
		Out.Error = "updated, but could not check LFS files: " + Error;
		ReportReplacedFiles();
		return Out;
	}
	auto FindPointers = [this, &LfsPaths]()
	{
		std::vector<std::string> Pointers;
		for (const std::string& Path : LfsPaths)
		{
			if (IsLfsPointerFile(Path))
			{
				Pointers.push_back(Path);
			}
		}
		return Pointers;
	};
	std::vector<std::string> Pointers = FindPointers();
	if (!Pointers.empty())
	{
		Out.Messages.push_back(Format("%d LFS files arrived without content; running git lfs pull.", static_cast<int>(Pointers.size())));
		Repository->RunGit({ "lfs", "pull" }, true, Settings.NetworkTimeoutSeconds);
		Pointers = FindPointers();
		if (!Pointers.empty())
		{
			Report(IncomingList); // these too: the editor must know not to load them, or save over them
			Out.BlockingPaths = Pointers;
			Out.Error = "updated, but these LFS files have no content yet (run `git lfs pull`): " + WorkflowJoin(Pointers);
			return Out;
		}
	}

	Report(IncomingList);
	Out.bSucceeded = true;
	return Out;
}
