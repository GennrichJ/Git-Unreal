// Workflow guards (check out, revert, check in, sync) against a local bare "server" repository and a
// teammate's clone, plus fault tests (git killed or the network failing midway). These create commits and
// push to the throwaway bare repository, so they only run with GITUNREAL_TEST_COMMITS=1.

#include "TestFramework.h"

#include "CommitTestSupport.h"
#include "GitUnrealProcess.h"

using namespace GitUnreal;
using namespace GitUnrealCommitTests;

GITUNREAL_TEST(FWorkflowRevertTest, "GitUnreal.Commit.Workflow.Revert")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;

	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A (" + Result.Error + ")", Result.bSucceeded);

	Me.WriteFile("Content/A.uasset", "a, my work");
	Me.WriteFile("Shared.txt", "shared, my work");
	RemoveFile(JoinPath(Me.Root, "Notes.txt"));
	Me.Git({ "mv", "Other.txt", "Renamed.txt" });
	Me.WriteFile("Added.txt", "added");
	Me.Git({ "add", "Added.txt" });
	Me.WriteFile("Untracked.txt", "untracked");

	Result = F.Workflow->Revert({ "Content/A.uasset", "Shared.txt", "Notes.txt", "Other.txt", "Renamed.txt", "Added.txt", "Untracked.txt" });
	TestTrue("revert (" + Result.Error + ")", Result.bSucceeded);

	TestEqual("modified file restored", Read(Me, "Shared.txt"), std::string("shared v1"));
	TestEqual("modified asset restored", Read(Me, "Content/A.uasset"), std::string("a v1"));
	TestEqual("deleted file restored", Read(Me, "Notes.txt"), std::string("notes v1"));
	TestEqual("rename source restored", Read(Me, "Other.txt"), std::string("other v1"));
	TestTrue("renamed copy kept on disk", Exists(Me, "Renamed.txt"));
	TestTrue("added file kept on disk", Exists(Me, "Added.txt"));
	TestEqual("untracked file untouched", Read(Me, "Untracked.txt"), std::string("untracked"));

	const std::optional<FGitStatusEntry> Added = Entry(Me, "Added.txt");
	TestTrue("added file is untracked again", Added && Added->Kind == EGitStatusEntryKind::Untracked);
	TestFalse("Shared.txt clean", Entry(Me, "Shared.txt").has_value());
	TestFalse("Other.txt clean", Entry(Me, "Other.txt").has_value());

	// Backups hold the work as it was.
	TestFalse("backup folder reported", Result.BackupFolder.empty());
	std::string Backup;
	ReadFileText(JoinPath(Result.BackupFolder, "Content/A.uasset"), Backup);
	TestEqual("backup of the asset", Backup, std::string("a, my work"));
	ReadFileText(JoinPath(Result.BackupFolder, "Shared.txt"), Backup);
	TestEqual("backup of the text file", Backup, std::string("shared, my work"));
	TestTrue("backup of the added file", FileExists(JoinPath(Result.BackupFolder, "Added.txt")));
	TestFalse("untracked file not backed up (not touched)", FileExists(JoinPath(Result.BackupFolder, "Untracked.txt")));

	// The lock went with the revert.
	TestFalse("A unlocked", F.Locks->GetState("Content/A.uasset").bLocked);
	TestTrue("A read-only again", IsReadOnly(JoinPath(Me.Root, "Content/A.uasset")));
	TestEqual("no locks on the server", F.Server.LockCount(), 0);
	return true;
}

GITUNREAL_TEST(FWorkflowCheckInTest, "GitUnreal.Commit.Workflow.CheckIn")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;
	const std::string StartHead = GitOutput(Me, { "rev-parse", "HEAD" });

	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/A.uasset", "a v2");
	Me.WriteFile("Content/New.uasset", "new asset"); // new: needs no lock
	Me.WriteFile("Notes.txt", "notes, not part of this check-in");
	Me.WriteFile("Other.txt", "other, staged but not part of this check-in");
	Me.Git({ "add", "Other.txt" });

	// Refused: a lockable file changed without a lock.
	SetReadOnly(JoinPath(Me.Root, "Content/B.uasset"), false);
	Me.WriteFile("Content/B.uasset", "b, edited without a lock");
	Result = F.Workflow->CheckIn({ "Content/A.uasset", "Content/B.uasset" }, "should be refused");
	TestFalse("unlocked lockable file refused", Result.bSucceeded);
	TestTrue("B named", Has(Result.BlockingPaths, "Content/B.uasset"));
	TestEqual("nothing committed", GitOutput(Me, { "rev-parse", "HEAD" }), StartHead);

	// Refused: someone else's lock.
	F.Server.AddForeignLock("Content/C.uasset", "someone else");
	std::string Error;
	F.Locks->Refresh(Error);
	SetReadOnly(JoinPath(Me.Root, "Content/C.uasset"), false);
	Me.WriteFile("Content/C.uasset", "c, edited while someone else holds the lock");
	Result = F.Workflow->CheckIn({ "Content/C.uasset" }, "should be refused");
	TestFalse("file locked by someone else refused", Result.bSucceeded);
	TestTrue("owner named", Contains(Result.Error, "someone else"));

	// Refused: empty description.
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "  ");
	TestFalse("empty description refused", Result.bSucceeded);

	// The real check-in: only the two chosen files.
	Result = F.Workflow->CheckIn({ "Content/A.uasset", "Content/New.uasset" }, "A v2 and a new asset\n\nwith a \"quoted\" body");
	TestTrue("check in (" + Result.Error + ")", Result.bSucceeded);
	TestTrue("pushed", Result.bPushed);
	TestEqual("commit is on the server", GitOutput(Me, { "rev-parse", "origin/main" }), Result.CommitId);
	TestEqual("commit has exactly the chosen files", Join(CommitFiles(Me, Result.CommitId), ","), std::string("Content/A.uasset,Content/New.uasset"));
	TestEqual("message kept verbatim", GitOutput(Me, { "log", "-1", "--format=%B", Result.CommitId }), std::string("A v2 and a new asset\n\nwith a \"quoted\" body"));

	// The rest of the working tree and index are as they were.
	const std::optional<FGitStatusEntry> Notes = Entry(Me, "Notes.txt");
	TestTrue("unrelated edit still there, unstaged", Notes && Notes->IsModifiedInWorktree() && !Notes->IsStaged());
	const std::optional<FGitStatusEntry> Other = Entry(Me, "Other.txt");
	TestTrue("unrelated staged change still staged", Other && Other->IsStaged());
	TestFalse("A clean", Entry(Me, "Content/A.uasset").has_value());

	// Locks released after the push, file read-only again.
	TestFalse("A unlocked", F.Locks->GetState("Content/A.uasset").bLocked);
	TestTrue("A read-only", IsReadOnly(JoinPath(Me.Root, "Content/A.uasset")));
	return true;
}

GITUNREAL_TEST(FWorkflowKeepCheckedOutTest, "GitUnreal.Commit.Workflow.KeepCheckedOut")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;
	const std::string A = JoinPath(Me.Root, "Content/A.uasset");

	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset", "Content/B.uasset" }, true);
	TestTrue("check out A and B (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/A.uasset", "a v2");
	RemoveFile(JoinPath(Me.Root, "Content/B.uasset"));
	Me.WriteFile("Content/New.uasset", "new asset");
	Me.WriteFile("Content/Taken.uasset", "new asset, name locked by someone else");
	Me.WriteFile("Notes.txt", "notes v2");
	F.Server.AddForeignLock("Content/Taken.uasset", "someone else");
	// git-lfs's post-commit hook makes lockable files read-only when it doesn't know the lock.
	SetReadOnly(A, true);

	Result = F.Workflow->CheckIn({ "Content/A.uasset", "Content/B.uasset", "Content/New.uasset", "Content/Taken.uasset", "Notes.txt" }, "keep", true);
	TestTrue("check in (" + Result.Error + ")", Result.bSucceeded);
	TestTrue("pushed", Result.bPushed);

	TestTrue("A still ours", F.Locks->GetState("Content/A.uasset").bOurs);
	TestFalse("A writable", IsReadOnly(A));
	TestTrue("new file locked", F.Locks->GetState("Content/New.uasset").bOurs);
	TestFalse("new file writable", IsReadOnly(JoinPath(Me.Root, "Content/New.uasset")));
	TestFalse("deleted file released", F.Locks->GetState("Content/B.uasset").bLocked);
	TestFalse("someone else's lock isn't ours", F.Locks->GetState("Content/Taken.uasset").bOurs);
	TestTrue("the file that couldn't be kept is named", Contains(Join(Result.Messages, "\n"), "not kept checked out: Content/Taken.uasset (locked by someone else)"));
	TestEqual("locks on the server: A, New and the other user's", F.Server.LockCount(), 3);

	// Checking in again without the option releases the lock.
	Me.WriteFile("Content/A.uasset", "a v3");
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "release");
	TestTrue("check in again (" + Result.Error + ")", Result.bSucceeded);
	TestFalse("A released", F.Locks->GetState("Content/A.uasset").bLocked);
	TestTrue("A read-only", IsReadOnly(A));
	return true;
}

GITUNREAL_TEST(FWorkflowLfsHooksTest, "GitUnreal.Commit.Workflow.LfsHooks")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;
	const std::string A = JoinPath(Me.Root, "Content/A.uasset");
	const std::string B = JoinPath(Me.Root, "Content/B.uasset");
	const std::string New = JoinPath(Me.Root, "Content/New.uasset");

	// git-lfs's own hooks, as `git lfs install` sets them up. Each leaves a mark, to show that it ran.
	const std::string Hooks = JoinPath(Me.Repository->GetGitDir(), "test-hooks");
	for (const char* Hook : { "post-merge", "post-commit" })
	{
		TestTrue("write hook", WriteFileText(JoinPath(Hooks, Hook), std::string("#!/bin/sh\ngit lfs ") + Hook + " \"$@\" && echo ran > \"$(dirname \"$0\")/" + Hook + ".ran\"\n"));
	}
	Me.Git({ "config", "core.hooksPath", Hooks });
	auto TestHookRan = [this, &Hooks](const std::string& Hook)
	{
		const std::string Mark = JoinPath(Hooks, Hook + ".ran");
		TestTrue(Hook + " ran", FileExists(Mark));
		RemoveFile(Mark);
	};

	// 1. A fast-forward sync that has nothing to do with the files we hold, or with the one we added.
	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/New.uasset", "new asset");
	Me.Git({ "add", "Content/New.uasset" });
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared v2" } })))
	{
		return false;
	}
	Result = F.Workflow->Sync({});
	TestTrue("sync (" + Result.Error + ")", Result.bSucceeded);
	TestHookRan("post-merge");
	TestFalse("sync: A still writable", IsReadOnly(A));
	TestFalse("sync: the new file still writable", IsReadOnly(New));
	TestTrue("sync: B, not checked out, still read-only", IsReadOnly(B));

	// 2. A check-in whose push fails keeps the lock, so the file must stay writable.
	Me.WriteFile("Content/A.uasset", "a v2");
	FGitProcess::SetFaultHook([](const std::vector<std::string>& Arguments)
	{
		FGitProcessFault Fault;
		Fault.KillAfterSeconds = std::find(Arguments.begin(), Arguments.end(), "push") != Arguments.end() ? 0.0 : -1.0;
		return Fault;
	});
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "A v2");
	FGitProcess::SetFaultHook(nullptr);
	TestFalse("push failed", Result.bSucceeded);
	TestFalse("committed", Result.CommitId.empty());
	TestHookRan("post-commit");
	TestTrue("A still ours", F.Locks->GetState("Content/A.uasset").bOurs);
	TestFalse("failed push: A still writable", IsReadOnly(A));

	// 3. A sync that merges, with the new file staged.
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared v3" } })))
	{
		return false;
	}
	Result = F.Workflow->Sync({});
	TestTrue("merging sync (" + Result.Error + ")", Result.bSucceeded);
	TestHookRan("post-merge");
	TestFalse("merge: A still writable", IsReadOnly(A));
	TestFalse("merge: the new file still writable", IsReadOnly(New));

	// 4. The check-in that works releases the lock, and the file is read-only again.
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "retry");
	TestTrue("check in (" + Result.Error + ")", Result.bSucceeded);
	TestFalse("A released", F.Locks->GetState("Content/A.uasset").bLocked);
	TestTrue("A read-only", IsReadOnly(A));
	return true;
}

GITUNREAL_TEST(FWorkflowStalePushTest, "GitUnreal.Commit.Workflow.StalePush")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;

	// 1. The server moved on in a different file: check-in pushes a merge and leaves our files alone, even one
	// that has local changes and is newer on the server.
	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A", Result.bSucceeded);
	Me.WriteFile("Content/A.uasset", "a v2");
	Me.WriteFile("Shared.txt", "shared, my work");
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared, teammate" }, { "FromTeammate.txt", "new from teammate" } })))
	{
		return false;
	}
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "A v2");
	TestTrue("check in after the server moved (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	TestTrue("says the server has newer commits", Result.bServerHasNewer);
	TestEqual("HEAD is our commit", GitOutput(Me, { "rev-parse", "HEAD" }), Result.CommitId);
	TestEqual("our edit untouched", Read(Me, "Shared.txt"), std::string("shared, my work"));
	TestFalse("teammate's new file not on disk yet", FileExists(JoinPath(Me.Root, "FromTeammate.txt")));
	TestEqual("server: a merge of our commit and the teammate's", GitOutput(Me, { "log", "-1", "--format=%P", "origin/main" }),
		Result.CommitId + " " + GitOutput(*F.Teammate, { "rev-parse", "HEAD" }));
	TestEqual("server has our version", GitOutput(Me, { "cat-file", "-p", "origin/main:Content/A.uasset" }), std::string("a v2"));
	TestEqual("server has the teammate's version", GitOutput(Me, { "cat-file", "-p", "origin/main:Shared.txt" }), std::string("shared, teammate"));
	TestFalse("A unlocked after the push", F.Locks->GetState("Content/A.uasset").bLocked);

	// Still behind: checking in again works, and a sync then brings everything.
	Result = F.Workflow->CheckOut({ "Content/C.uasset" }, true);
	TestTrue("check out C while behind (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/C.uasset", "c v2");
	Result = F.Workflow->CheckIn({ "Content/C.uasset" }, "C v2");
	TestTrue("check in C while behind (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	Me.WriteFile("Shared.txt", "shared v1");
	Result = F.Workflow->Sync({});
	TestTrue("sync afterwards (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("teammate's change arrived", Read(Me, "Shared.txt"), std::string("shared, teammate"));
	TestEqual("teammate's new file arrived", Read(Me, "FromTeammate.txt"), std::string("new from teammate"));
	TestEqual("our changes kept", Read(Me, "Content/A.uasset") + ", " + Read(Me, "Content/C.uasset"), std::string("a v2, c v2"));
	TestEqual("at the server's commit", GitOutput(Me, { "rev-parse", "HEAD" }), GitOutput(Me, { "rev-parse", "origin/main" }));

	// 2. The server changed the same file: the merge conflicts, nothing is pushed, and every lock is kept.
	Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A again (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/A.uasset", "a v3, mine");
	if (!TestTrue("teammate pull", F.Teammate->Repository->RunGit({ "pull", "-q", "--no-rebase" }, true).Succeeded()))
	{
		return false;
	}
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Content/A.uasset", "a v3, teammate (ignored the lock)" } })))
	{
		return false;
	}
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "A v3");
	TestFalse("conflicting check-in not pushed", Result.bSucceeded || Result.bPushed);
	TestFalse("commit still made locally", Result.CommitId.empty());
	std::string What;
	TestFalse("no merge left in progress", Me.Repository->IsOperationInProgress(What));
	TestEqual("our version still on disk", Read(Me, "Content/A.uasset"), std::string("a v3, mine"));
	TestTrue("lock kept", F.Locks->GetState("Content/A.uasset").bLocked);
	TestFalse("still writable", IsReadOnly(JoinPath(Me.Root, "Content/A.uasset")));

	// And unlocking by hand is refused: the file is in a commit the server doesn't have.
	const std::vector<FGitLockOpResult> Unlocked = F.Locks->Unlock({ "Content/A.uasset" });
	TestTrue("unlock refused for an unpushed file", Unlocked.size() == 1 && Unlocked[0].Outcome == EGitLockOpOutcome::RefusedUnpushed);
	return true;
}

GITUNREAL_TEST(FWorkflowStagedMergeTest, "GitUnreal.Commit.Workflow.StagedMerge")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;

	// Staged work that isn't part of the check-in: a new asset saved again after it was added, and an edit.
	Me.WriteFile("Content/New.uasset", "new, as added");
	Me.WriteFile("Other.txt", "other, staged");
	Me.Git({ "add", "Content/New.uasset", "Other.txt" });
	Me.WriteFile("Content/New.uasset", "new, saved again");
	auto TestStagedKept = [this, &Me](const std::string& When)
	{
		const std::optional<FGitStatusEntry> New = Entry(Me, "Content/New.uasset");
		TestTrue(When + ": new asset still added", New && New->IndexState == 'A' && New->WorktreeState == 'M');
		TestEqual(When + ": its staged version", GitOutput(Me, { "cat-file", "-p", ":Content/New.uasset" }), std::string("new, as added"));
		TestEqual(When + ": its version on disk", Read(Me, "Content/New.uasset"), std::string("new, saved again"));
		const std::optional<FGitStatusEntry> Other = Entry(Me, "Other.txt");
		TestTrue(When + ": edit still staged", Other && Other->IndexState == 'M');
	};

	// 1. The server moved on in another file, and our commit couldn't be pushed: sync merges.
	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/A.uasset", "a v2");
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared, teammate" }, { "FromTeammate.txt", "new from teammate" } })))
	{
		return false;
	}
	FGitProcess::SetFaultHook([](const std::vector<std::string>& Arguments)
	{
		FGitProcessFault Fault;
		Fault.KillAfterSeconds = std::find(Arguments.begin(), Arguments.end(), "push") != Arguments.end() ? 0.0 : -1.0;
		return Fault;
	});
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "A v2");
	FGitProcess::SetFaultHook(nullptr);
	TestFalse("the push failed", Result.bSucceeded || Result.bPushed);
	TestStagedKept("after the failed push");
	Result = F.Workflow->Sync({});
	TestTrue("sync with files staged (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("teammate's change arrived", Read(Me, "Shared.txt"), std::string("shared, teammate"));
	TestEqual("teammate's new file arrived", Read(Me, "FromTeammate.txt"), std::string("new from teammate"));
	TestEqual("our change kept", Read(Me, "Content/A.uasset"), std::string("a v2"));
	TestEqual("a merge: two parents", SplitWhitespace(GitOutput(Me, { "log", "-1", "--format=%P" })).size(), size_t(2));
	TestFalse("staged asset not committed", Me.Repository->RunGit({ "cat-file", "-e", "HEAD:Content/New.uasset" }).Succeeded());
	TestStagedKept("after the merge");
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "push it");
	TestTrue("check in again pushes (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	TestEqual("server has our HEAD", GitOutput(Me, { "rev-parse", "origin/main" }), GitOutput(Me, { "rev-parse", "HEAD" }));
	TestFalse("A unlocked", F.Locks->GetState("Content/A.uasset").bLocked);
	TestStagedKept("after the push");

	// 2. A conflict changes nothing and keeps the lock.
	Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A again (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile("Content/A.uasset", "a v3, mine");
	if (!TestTrue("teammate pull", F.Teammate->Repository->RunGit({ "pull", "-q", "--no-rebase" }, true).Succeeded())
		|| !TestTrue(F.Error, F.TeammatePushes({ { "Content/A.uasset", "a v3, teammate (ignored the lock)" } })))
	{
		return false;
	}
	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "A v3");
	TestFalse("conflicting check-in not pushed", Result.bSucceeded || Result.bPushed);
	TestTrue("A named (" + Result.Error + ")", Has(Result.BlockingPaths, "Content/A.uasset"));
	TestEqual("HEAD is our commit", GitOutput(Me, { "rev-parse", "HEAD" }), Result.CommitId);
	std::string What;
	TestFalse("no merge in progress", Me.Repository->IsOperationInProgress(What));
	TestEqual("our version still on disk", Read(Me, "Content/A.uasset"), std::string("a v3, mine"));
	TestTrue("lock kept", F.Locks->GetState("Content/A.uasset").bOurs);
	TestStagedKept("after the conflict");
	return true;
}

GITUNREAL_TEST(FWorkflowStolenLockTest, "GitUnreal.Commit.Workflow.StolenLock")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	F.MaxLockRetries = 1;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;
	const std::string A = "Content/A.uasset";
	const std::string StartHead = GitOutput(Me, { "rev-parse", "HEAD" });
	FGitWorkflowResult Result = F.Workflow->CheckOut({ A }, true);
	TestTrue("check out A (" + Result.Error + ")", Result.bSucceeded);
	Me.WriteFile(A, "a v2");

	// The lock server can't be asked: refused before anything is committed.
	F.Server.bDown = true;
	Result = F.Workflow->CheckIn({ A }, "A v2");
	TestFalse("refused when locks can't be read", Result.bSucceeded);
	TestEqual("nothing committed (server down)", GitOutput(Me, { "rev-parse", "HEAD" }), StartHead);
	F.Server.bDown = false;

	// Someone took the lock over. We still remember it as ours, and must not rely on that.
	F.Server.StealLock(A, "someone else");
	TestTrue("we still think it's ours", F.Locks->GetState(A).bOurs);
	Result = F.Workflow->CheckIn({ A }, "A v2");
	TestFalse("refused when the lock was taken over", Result.bSucceeded);
	TestTrue("new owner named (" + Result.Error + ")", Contains(Result.Error, "someone else"));
	TestEqual("nothing committed (lock taken over)", GitOutput(Me, { "rev-parse", "HEAD" }), StartHead);
	TestEqual("work on disk", Read(Me, A), std::string("a v2"));
	return true;
}

GITUNREAL_TEST(FWorkflowRenameTest, "GitUnreal.Commit.Workflow.Rename")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;

	// Same content under a new name, which git would report as a rename.
	FGitWorkflowResult Result = F.Workflow->CheckOut({ "Content/A.uasset" }, true);
	TestTrue("check out A (" + Result.Error + ")", Result.bSucceeded);
	Me.Git({ "mv", "Content/A.uasset", "Content/Moved.uasset" });

	// Each half can be checked in alone, and only the picked one is committed. The new one needs no lock.
	Result = F.Workflow->CheckIn({ "Content/Moved.uasset" }, "new name");
	TestTrue("check in the new name (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("only the new name committed", Join(CommitFiles(Me, Result.CommitId), ","), std::string("Content/Moved.uasset"));
	TestTrue("old name still locked", F.Locks->GetState("Content/A.uasset").bOurs);

	Result = F.Workflow->CheckIn({ "Content/A.uasset" }, "old name");
	TestTrue("check in the deletion (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("only the old name committed", Join(CommitFiles(Me, Result.CommitId), ","), std::string("Content/A.uasset"));
	TestEqual("no locks left", F.Server.LockCount(), 0);
	return true;
}

GITUNREAL_TEST(FWorkflowSyncTest, "GitUnreal.Commit.Workflow.Sync")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;

	FGitWorkflowResult Result = F.Workflow->Sync({});
	TestTrue("nothing to do", Result.bSucceeded);

	const bool bPushed = F.TeammatePushes({
		{ "Shared.txt", "shared, teammate" },
		{ "FromTeammate.txt", "new from teammate" },
		{ "Collide.txt", "teammate's collide" },
		{ "Content/B.uasset", "b v2, teammate" } });
	if (!TestTrue(F.Error, bPushed))
	{
		return false;
	}
	const std::string StartHead = GitOutput(Me, { "rev-parse", "HEAD" });

	// Not at head: checking out a file the server changed is refused.
	Result = F.Workflow->CheckOut({ "Content/B.uasset" }, true);
	TestFalse("check out of a stale file refused", Result.bSucceeded);
	TestTrue("B named", Has(Result.BlockingPaths, "Content/B.uasset"));
	TestFalse("B not locked", F.Locks->GetState("Content/B.uasset").bLocked);

	// Local edit to an incoming file: refused, nothing changes.
	Me.WriteFile("Shared.txt", "shared, my work");
	Me.WriteFile("Collide.txt", "my untracked collide");
	Me.WriteFile("Mine.txt", "my unrelated work");
	Result = F.Workflow->Sync({});
	TestFalse("sync refused", Result.bSucceeded);
	TestTrue("edited incoming file named", Has(Result.BlockingPaths, "Shared.txt"));
	TestTrue("untracked file in the way named", Has(Result.BlockingPaths, "Collide.txt"));
	TestFalse("unrelated file not named", Has(Result.BlockingPaths, "Mine.txt"));
	TestEqual("HEAD unchanged", GitOutput(Me, { "rev-parse", "HEAD" }), StartHead);
	TestEqual("my edit untouched", Read(Me, "Shared.txt"), std::string("shared, my work"));
	TestFalse("nothing stashed", Me.Repository->RunGit({ "rev-parse", "-q", "--verify", "refs/stash" }).Succeeded());

	// The editor's hook may ask the user something: not when the sync will be refused anyway, and what changes
	// while the question is open still counts.
	int Asked = 0;
	bool bEditWhileAsked = false;
	FGitWorkflowSettings Asking;
	Asking.BeforeIncomingUpdate = [&](const std::vector<std::string>&, std::vector<std::string>&, std::string&)
	{
		++Asked;
		if (bEditWhileAsked)
		{
			Me.WriteFile("Shared.txt", "edited while asked");
		}
		return true;
	};
	FGitWorkflow AskingWorkflow(Me.Repository, nullptr, Asking);
	Result = AskingWorkflow.Sync({});
	TestTrue("refused without asking", !Result.bSucceeded && Asked == 0 && Has(Result.BlockingPaths, "Shared.txt"));

	// Clear those; a file "open in the editor" still blocks, whatever its case.
	Me.WriteFile("Shared.txt", "shared v1");
	RemoveFile(JoinPath(Me.Root, "Collide.txt"));
	bEditWhileAsked = true;
	Result = AskingWorkflow.Sync({});
	TestTrue("asked, then refused for the new edit", !Result.bSucceeded && Asked == 1 && Has(Result.BlockingPaths, "Shared.txt"));
	TestEqual("that edit untouched", Read(Me, "Shared.txt"), std::string("edited while asked"));
	Me.WriteFile("Shared.txt", "shared v1");
	Result = F.Workflow->Sync({ "fromteammate.TXT" });
	TestFalse("file in use blocks", Result.bSucceeded);
	TestTrue("in-use file named", Has(Result.BlockingPaths, "FromTeammate.txt"));

	// Now it goes through, and unrelated local work stays.
	Result = F.Workflow->Sync({});
	TestTrue("sync (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("at the server's commit", GitOutput(Me, { "rev-parse", "HEAD" }), GitOutput(Me, { "rev-parse", "origin/main" }));
	TestEqual("incoming change", Read(Me, "Shared.txt"), std::string("shared, teammate"));
	TestEqual("incoming new file", Read(Me, "FromTeammate.txt"), std::string("new from teammate"));
	TestEqual("unrelated work kept", Read(Me, "Mine.txt"), std::string("my unrelated work"));
	TestTrue("incoming lockable file is read-only", IsReadOnly(JoinPath(Me.Root, "Content/B.uasset")));

	// And B can be checked out now.
	Result = F.Workflow->CheckOut({ "Content/B.uasset" }, true);
	TestTrue("check out B after sync (" + Result.Error + ")", Result.bSucceeded);
	return true;
}

GITUNREAL_TEST(FWorkflowLfsTest, "GitUnreal.Commit.Workflow.Lfs")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	GitUnrealTests::FTempRepo& Me = F.Me;
	GitUnrealTests::FTempRepo& Teammate = *F.Teammate;

	// LFS objects travel to the bare repository through git-lfs's file transfer adapter.
	std::string OriginPath = ReplaceAll(F.Origin.Root, "\\", "/");
	while (!OriginPath.empty() && OriginPath.front() == '/')
	{
		OriginPath.erase(0, 1);
	}
	const std::string LfsUrl = "file:///" + OriginPath;
	for (GitUnrealTests::FTempRepo* Repo : { &Me, &Teammate })
	{
		Repo->Git({ "lfs", "install", "--local" });
		Repo->Git({ "config", "remote.origin.lfsurl", LfsUrl });
		Repo->Git({ "config", "lfs.locksverify", "false" });
	}

	// Without the pre-push hook, a check-in with LFS files is refused before anything is committed.
	Me.WriteFile(".gitattributes", "*.uasset lockable\n*.bin filter=lfs diff=lfs merge=lfs -text\n");
	if (!TestTrue("commit attributes (" + Me.Error + ")", Me.Commit("lfs attributes")) || !TestTrue(Me.Error, Me.PushToOrigin()))
	{
		return false;
	}
	Me.WriteFile("Data.bin", "binary content, stored in LFS");
	const std::string HookPath = JoinPath(Me.Repository->GetGitDir(), "hooks/pre-push");
	const std::string HookMoved = HookPath + ".off";
	TestTrue("hook installed by git lfs install", FileExists(HookPath));
	MoveFileTo(HookPath, HookMoved);
	const std::string StartHead = GitOutput(Me, { "rev-parse", "HEAD" });
	FGitWorkflowResult Result = F.Workflow->CheckIn({ "Data.bin" }, "lfs file");
	TestFalse("refused without the pre-push hook", Result.bSucceeded);
	TestTrue("says why", Contains(Result.Error, "pre-push"));
	TestEqual("nothing committed", GitOutput(Me, { "rev-parse", "HEAD" }), StartHead);

	// With the hook back, it goes through and the object reaches the server.
	MoveFileTo(HookMoved, HookPath);
	Result = F.Workflow->CheckIn({ "Data.bin" }, "lfs file");
	TestTrue("check in with the hook (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	const std::string Pointer = GitOutput(Me, { "cat-file", "-p", "HEAD:Data.bin" });
	TestTrue("committed as an LFS pointer", StartsWith(Pointer, "version https://git-lfs.github.com/spec/v1"));

	// The teammate pulls it normally: real content.
	{
		FGitWorkflow TeammateWorkflow(Teammate.Repository, nullptr, FGitWorkflowSettings());
		Result = TeammateWorkflow.Sync({});
		TestTrue("teammate sync (" + Result.Error + ")", Result.bSucceeded);
		TestEqual("teammate has the content", Read(Teammate, "Data.bin"), std::string("binary content, stored in LFS"));
	}

	// A second copy that is told not to download LFS content ends up with a pointer file: sync must say so.
	{
		// No checkout at clone time: LFS isn't configured for this clone yet.
		GitUnrealTests::FTempRepo Third(F.Origin, true);
		if (!TestTrue("third clone (" + Third.Error + ")", Third.IsValid()))
		{
			return false;
		}
		Third.Git({ "config", "remote.origin.lfsurl", LfsUrl });
		Third.Git({ "config", "lfs.fetchexclude", "*" });
		Third.Git({ "lfs", "install", "--local" });
		TestTrue("third: check out", Third.Git({ "reset", "-q", "--hard", "HEAD" }));
		Me.WriteFile("Data.bin", "binary content v2");
		Result = F.Workflow->CheckIn({ "Data.bin" }, "lfs file v2");
		TestTrue("check in v2 (" + Result.Error + ")", Result.bSucceeded);

		// Lockable here only, and without git-lfs: its hooks would set the read-only flag for us.
		Third.WriteFile(".git/info/attributes", "*.bin lockable\n");
		Third.DisableLfs();
		FGitLfsLockClientSettings LockSettings;
		LockSettings.EndpointUrl = F.Server.EndpointUrl();
		LockSettings.RefName = "refs/heads/main";
		std::vector<std::string> Reported;
		bool bReadOnlyByThen = false;
		FGitWorkflowSettings ThirdSettings;
		ThirdSettings.AfterIncomingUpdate = [&](const std::vector<std::string>& Paths)
		{
			Reported.insert(Reported.end(), Paths.begin(), Paths.end());
			bReadOnlyByThen = IsReadOnly(JoinPath(Third.Root, "Data.bin"));
		};
		FGitWorkflow ThirdWorkflow(Third.Repository, std::make_shared<FGitLockManager>(Third.Repository, std::make_shared<FGitLfsLockClient>(LockSettings, nullptr)), ThirdSettings);
		SetReadOnly(JoinPath(Third.Root, "Data.bin"), false);
		Result = ThirdWorkflow.Sync({});
		TestFalse("sync reports missing LFS content", Result.bSucceeded);
		TestTrue("pointer file named", Has(Result.BlockingPaths, "Data.bin"));
		TestTrue("the editor hears about it, once", Reported == std::vector<std::string>{ "Data.bin" });
		TestTrue("read-only again, before the editor hears", bReadOnlyByThen);
		SetReadOnly(JoinPath(Third.Root, "Data.bin"), false); // so the clone can be deleted
	}

	// The server moved on: the merge pushed in our place still brings our LFS content along.
	if (!TestTrue("teammate pull", Teammate.Repository->RunGit({ "pull", "-q", "--no-rebase" }, true).Succeeded())
		|| !TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared, teammate" } })))
	{
		return false;
	}
	Me.WriteFile("Data.bin", "binary content v3");
	Result = F.Workflow->CheckIn({ "Data.bin" }, "lfs file v3");
	TestTrue("check in v3 after the server moved (" + Result.Error + ")", Result.bSucceeded && Result.bServerHasNewer);
	{
		FGitWorkflow TeammateWorkflow(Teammate.Repository, nullptr, FGitWorkflowSettings());
		Result = TeammateWorkflow.Sync({});
		TestTrue("teammate sync v3 (" + Result.Error + ")", Result.bSucceeded);
		TestEqual("teammate has v3", Read(Teammate, "Data.bin"), std::string("binary content v3"));
	}
	return true;
}

// ---------------------------------------------------------------------------------------------------------
// Fault tests: git killed or the network failing in the middle of an operation. Each checks that no work is
// lost, that the locks say what the server says, and that the user can get back to a clean state.

namespace
{
	/** Applies a process fault for its lifetime. */
	struct FScopedGitFault
	{
		explicit FScopedGitFault(FGitProcessFaultHook Hook) { FGitProcess::SetFaultHook(std::move(Hook)); }
		~FScopedGitFault() { FGitProcess::SetFaultHook(nullptr); }
	};

	bool FaultHasArgument(const std::vector<std::string>& Arguments, const std::string& Word)
	{
		return std::find(Arguments.begin(), Arguments.end(), Word) != Arguments.end();
	}

	/** Kill every git process whose arguments include Word (a subcommand such as "push"). */
	FGitProcessFaultHook FaultKill(const std::string& Word, double AfterSeconds = 0.0)
	{
		return [Word, AfterSeconds](const std::vector<std::string>& Arguments)
		{
			FGitProcessFault Fault;
			if (FaultHasArgument(Arguments, Word))
			{
				Fault.KillAfterSeconds = AfterSeconds;
			}
			return Fault;
		};
	}

	/** Let it finish, then report failure: the work was done but the answer was lost. */
	FGitProcessFaultHook FaultLoseAnswer(const std::string& Word)
	{
		return [Word](const std::vector<std::string>& Arguments)
		{
			FGitProcessFault Fault;
			Fault.bFailAfterExit = FaultHasArgument(Arguments, Word);
			return Fault;
		};
	}

	/** What the server says about Path, re-read. */
	FGitLockState FaultServerLock(FWorkflowFixture& F, const std::string& Path)
	{
		std::string Error;
		F.Locks->Refresh(Error);
		return F.Locks->GetState(Path);
	}

	std::string FaultOriginHead(FWorkflowFixture& F)
	{
		const std::string Line = GitOutput(F.Me, { "ls-remote", F.Origin.Root, "refs/heads/main" });
		const size_t Tab = Line.find('\t');
		return Tab == std::string::npos ? Line : Line.substr(0, Tab);
	}

	std::string FaultLocalHead(FWorkflowFixture& F)
	{
		return GitOutput(F.Me, { "rev-parse", "HEAD" });
	}

	/** A killed git may leave .git/index.lock. Then the user deletes it. */
	void FaultHandleIndexLock(GitUnrealTesting::FTest& Test, FWorkflowFixture& F)
	{
		const std::string IndexLock = JoinPath(F.Me.Repository->GetGitDir(), "index.lock");
		if (FileExists(IndexLock))
		{
			Test.AddInfo("A killed git left .git/index.lock behind.");
			RemoveFile(IndexLock);
		}
	}

	bool FaultIsReadOnly(FWorkflowFixture& F, const std::string& Path)
	{
		return IsReadOnly(JoinPath(F.Me.Root, Path));
	}
}

GITUNREAL_TEST(FFaultPushKilledTest, "GitUnreal.Commit.Fault.PushKilled")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	const std::string ServerBefore = FaultOriginHead(F);
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2, my work");

	FGitWorkflowResult Result;
	{
		FScopedGitFault Fault(FaultKill("push"));
		Result = F.Workflow->CheckIn({ A }, "A v2");
	}
	TestFalse("check-in reports the failed push", Result.bSucceeded);
	TestTrue("error says the commit is local and locks are kept (" + Result.Error + ")", Contains(Result.Error, "locks are kept"));
	TestEqual("server unchanged", FaultOriginHead(F), ServerBefore);
	TestNotEqual("commit made locally", FaultLocalHead(F), ServerBefore);
	TestEqual("work on disk", Read(F.Me, A), std::string("a v2, my work"));
	FGitLockState Lock = FaultServerLock(F, A);
	TestTrue("still locked by us", Lock.bLocked && Lock.bOurs);

	// Revert must neither release the lock nor drop the unpushed commit.
	F.Workflow->Revert({ A });
	Lock = FaultServerLock(F, A);
	TestTrue("revert keeps the lock of an unpushed file", Lock.bLocked && Lock.bOurs);
	TestEqual("revert keeps the committed work", Read(F.Me, A), std::string("a v2, my work"));

	// Checking the unchanged file in again pushes the earlier commit and releases the lock.
	Result = F.Workflow->CheckIn({ A }, "retry");
	TestTrue("retry pushes (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	TestEqual("server has the commit", FaultOriginHead(F), FaultLocalHead(F));
	Lock = FaultServerLock(F, A);
	TestFalse("lock released after the push", Lock.bLocked);
	TestTrue("read-only again", FaultIsReadOnly(F, A));
	return true;
}

GITUNREAL_TEST(FFaultPushAnswerLostTest, "GitUnreal.Commit.Fault.PushAnswerLost")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2");

	// The push reaches the server, but the connection drops before git hears back.
	FGitWorkflowResult Result;
	{
		FScopedGitFault Fault(FaultLoseAnswer("push"));
		Result = F.Workflow->CheckIn({ A }, "A v2");
	}
	TestFalse("reported as failed", Result.bSucceeded);
	TestEqual("the server has the commit anyway", FaultOriginHead(F), FaultLocalHead(F));
	FGitLockState Lock = FaultServerLock(F, A);
	TestTrue("lock kept (the safe side)", Lock.bLocked && Lock.bOurs);

	// Recovery: the commit is on the server, so a revert may release the lock; nothing is lost.
	F.Workflow->Revert({ A });
	Lock = FaultServerLock(F, A);
	TestFalse("revert releases the lock of a pushed file", Lock.bLocked);
	TestEqual("work kept", Read(F.Me, A), std::string("a v2"));
	return true;
}

GITUNREAL_TEST(FFaultUnlockFailsTest, "GitUnreal.Commit.Fault.UnlockFails")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	F.MaxLockRetries = 1;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2");

	// The push works, then the lock server stops answering.
	F.Server.FailUnlocksAfter = 0;
	const FGitWorkflowResult Result = F.Workflow->CheckIn({ A }, "A v2");
	TestTrue("check-in succeeds (the work is on the server)", Result.bSucceeded && Result.bPushed);
	TestTrue("says the lock is still held", AnyContains(Result.Messages, "Still locked"));
	TestEqual("server has the commit", FaultOriginHead(F), FaultLocalHead(F));
	TestEqual("server still holds the lock", F.Server.LockCount(), 1);
	const FGitLockState Lock = FaultServerLock(F, A);
	TestTrue("we know it's still ours", Lock.bLocked && Lock.bOurs);

	// The server is back: reverting the (unchanged) file releases it.
	F.Server.FailUnlocksAfter = -1;
	F.Workflow->Revert({ A });
	TestEqual("released on the server", F.Server.LockCount(), 0);
	TestEqual("work kept", Read(F.Me, A), std::string("a v2"));
	return true;
}

GITUNREAL_TEST(FFaultLockPartialTest, "GitUnreal.Commit.Fault.LockPartial")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	F.MaxLockRetries = 1;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::vector<std::string> Assets = { "Content/A.uasset", "Content/B.uasset", "Content/C.uasset" };

	// The server takes one lock, then fails.
	F.Server.FailLocksAfter = 1;
	FGitWorkflowResult Result = F.Workflow->CheckOut(Assets, true);
	TestFalse("partial check-out reported as failed", Result.bSucceeded);
	TestEqual("one lock on the server", F.Server.LockCount(), 1);
	int Ours = 0;
	for (const std::string& Asset : Assets)
	{
		const FGitLockState Lock = FaultServerLock(F, Asset);
		Ours += Lock.bOurs ? 1 : 0;
		TestEqual(Asset + " writable exactly when locked", !FaultIsReadOnly(F, Asset), Lock.bLocked && Lock.bOurs);
	}
	TestEqual("we know which one is ours", Ours, 1);

	// Retry once the server is back: the rest get locked, the one we hold stays ours.
	F.Server.FailLocksAfter = -1;
	Result = F.Workflow->CheckOut(Assets, true);
	TestTrue("retry succeeds (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("three locks", F.Server.LockCount(), 3);
	for (const std::string& Asset : Assets)
	{
		TestFalse(Asset + " writable", FaultIsReadOnly(F, Asset));
	}
	F.Workflow->Revert(Assets);
	TestEqual("all released", F.Server.LockCount(), 0);
	return true;
}

GITUNREAL_TEST(FWorkflowCheckOutRaceTest, "GitUnreal.Commit.Workflow.CheckOutRace")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	const std::string B = "Content/B.uasset";
	TestTrue("check out B", F.Workflow->CheckOut({ B }, true).bSucceeded);

	// A teammate's new version arrives after we last fetched and just before we get the lock.
	bool bPushed = false;
	F.Server.BeforeNextLock = [&]() { bPushed = F.TeammatePushes({ { A, "a v2, teammate" } }); };
	FGitWorkflowResult Result = F.Workflow->CheckOut({ A, B }, true);
	TestTrue("teammate pushed (" + F.Error + ")", bPushed);
	TestFalse("refused", Result.bSucceeded);
	TestTrue("A named (" + Result.Error + ")", Has(Result.BlockingPaths, A));
	TestFalse("the lock on A is given back", FaultServerLock(F, A).bLocked);
	TestTrue("A read-only again", FaultIsReadOnly(F, A));
	TestTrue("the lock we had on B stays", FaultServerLock(F, B).bOurs);
	TestFalse("B still writable", FaultIsReadOnly(F, B));

	TestTrue("sync", F.Workflow->Sync({}).bSucceeded);
	Result = F.Workflow->CheckOut({ A }, true);
	TestTrue("then it works (" + Result.Error + ")", Result.bSucceeded);

	// The fetch fails: what the server has is unknown, so the check-out is refused and holds nothing.
	const std::string C = "Content/C.uasset";
	{
		FScopedGitFault Fault(FaultKill("fetch"));
		Result = F.Workflow->CheckOut({ C }, true);
	}
	TestFalse("refused without a fetch", Result.bSucceeded);
	TestFalse("no lock on C", FaultServerLock(F, C).bLocked);
	TestTrue("C read-only", FaultIsReadOnly(F, C));
	return true;
}

GITUNREAL_TEST(FWorkflowSigningPromptTest, "GitUnreal.Commit.Workflow.SigningPrompt")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	// Commits are signed with a key whose passphrase nobody can type here.
	const std::string Key = JoinPath(F.Me.Repository->GetGitDir(), "test-key");
	const std::string KeyGen = ReplaceAll(JoinPath(GetEnv("SystemRoot"), "System32/OpenSSH/ssh-keygen.exe"), "\\", "/");
	if (!FileExists(KeyGen))
	{
		return true; // the optional Windows component isn't installed
	}
	FGitProcessRequest Request;
	Request.Executable = KeyGen;
	Request.Arguments = { "-q", "-t", "ed25519", "-N", "a passphrase", "-C", "test", "-f", Key };
	Request.TimeoutSeconds = 60.0;
	if (!TestTrue("test key", FGitProcess::Run(Request).Succeeded()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2");
	F.Me.Git({ "config", "gpg.format", "ssh" });
	F.Me.Git({ "config", "gpg.ssh.program", KeyGen });
	F.Me.Git({ "config", "user.signingkey", Key });
	F.Me.Git({ "config", "commit.gpgsign", "true" });
	const std::string Before = FaultLocalHead(F);
	const FGitWorkflowResult Result = F.Workflow->CheckIn({ A }, "A v2"); // used to hang here
	TestFalse("fails", Result.bSucceeded);
	TestTrue("says what to do (" + Result.Error + ")", Contains(Result.Error, "ssh-add"));
	TestEqual("nothing committed", FaultLocalHead(F), Before);
	TestTrue("lock kept", FaultServerLock(F, A).bOurs);
	TestEqual("work kept", Read(F.Me, A), std::string("a v2"));
	return true;
}

GITUNREAL_TEST(FFaultSyncKilledTest, "GitUnreal.Commit.Fault.SyncKilled")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared v2" } })))
	{
		return false;
	}
	F.Me.WriteFile("Notes.txt", "my notes, not committed");
	const std::string HeadBefore = FaultLocalHead(F);

	for (const std::string Step : { "fetch", "merge" })
	{
		FGitWorkflowResult Result;
		{
			FScopedGitFault Fault(FaultKill(Step));
			Result = F.Workflow->Sync({});
		}
		TestFalse("sync with " + Step + " killed fails", Result.bSucceeded);
		TestEqual("local edit kept (" + Step + " killed)", Read(F.Me, "Notes.txt"), std::string("my notes, not committed"));
		const std::string Shared = Read(F.Me, "Shared.txt");
		TestTrue("Shared.txt is one version or the other (" + Step + " killed): " + Shared, Shared == "shared v1" || Shared == "shared v2");
		std::string InProgress;
		TestFalse("no merge left half done (" + Step + " killed)", F.Me.Repository->IsOperationInProgress(InProgress));
		FaultHandleIndexLock(*this, F);
	}

	const FGitWorkflowResult Result = F.Workflow->Sync({});
	TestTrue("sync succeeds afterwards (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("incoming change arrived", Read(F.Me, "Shared.txt"), std::string("shared v2"));
	TestEqual("local edit kept", Read(F.Me, "Notes.txt"), std::string("my notes, not committed"));
	TestNotEqual("moved forward", FaultLocalHead(F), HeadBefore);
	return true;
}

// A sync that fails after replacing files must still tell the editor which, and one that replaced nothing must not.
GITUNREAL_TEST(FFaultSyncReportsFilesTest, "GitUnreal.Commit.Fault.SyncReportsFiles")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()) || !TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared v2" }, { "Other.txt", "other v2" } })))
	{
		return false;
	}
	std::vector<std::vector<std::string>> Reports;
	FGitWorkflowSettings Settings;
	Settings.AfterIncomingUpdate = [&Reports](const std::vector<std::string>& Paths) { Reports.push_back(Paths); };
	FGitWorkflow Workflow(F.Me.Repository, F.Locks, Settings);
	const std::string HeadBefore = FaultLocalHead(F);

	// Git refuses to start: nothing replaced, nothing reported.
	const std::string IndexLock = JoinPath(F.Me.Repository->GetGitDir(), "index.lock");
	F.Me.WriteFile(".git/index.lock", "");
	FGitWorkflowResult Result = Workflow.Sync({});
	TestTrue("sync with a locked index fails", !Result.bSucceeded && FaultLocalHead(F) == HeadBefore);
	TestEqual("nothing reported", Reports.size(), size_t(0));

	// Stopped partway: one file replaced, HEAD where it was.
	{
		FScopedGitFault Fault([&F](const std::vector<std::string>& Arguments)
		{
			if (FaultHasArgument(Arguments, "merge"))
			{
				F.Me.WriteFile("Shared.txt", "shared v2");
			}
			return FGitProcessFault();
		});
		Result = Workflow.Sync({});
	}
	TestTrue("sync stopped partway fails", !Result.bSucceeded && FaultLocalHead(F) == HeadBefore);
	TestTrue("only the replaced file reported", Reports.size() == 1 && Reports[0] == std::vector<std::string>{ "Shared.txt" });
	RemoveFile(IndexLock);
	F.Me.WriteFile("Shared.txt", "shared v1");
	Reports.clear();

	// Done, but the answer was lost.
	{
		FScopedGitFault Fault(FaultLoseAnswer("merge"));
		Result = Workflow.Sync({});
	}
	TestTrue("sync with a lost answer fails", !Result.bSucceeded && FaultLocalHead(F) != HeadBefore);
	TestTrue("both files reported", Reports.size() == 1 && Has(Reports[0], "Shared.txt") && Has(Reports[0], "Other.txt"));
	Reports.clear();

	// Updated, but the LFS check failed.
	if (!TestTrue(F.Error, F.TeammatePushes({ { "Shared.txt", "shared v3" }, { "Content/A.uasset", "a v2" } })))
	{
		return false;
	}
	{
		FScopedGitFault Fault(FaultLoseAnswer("filter")); // git check-attr filter
		Result = Workflow.Sync({});
	}
	TestTrue("sync with a failed LFS check fails (" + Result.Error + ")", !Result.bSucceeded && Read(F.Me, "Shared.txt") == "shared v3");
	TestTrue("the files reported once", Reports.size() == 1 && Has(Reports[0], "Shared.txt") && Has(Reports[0], "Content/A.uasset"));
	TestTrue("the lockable file is read-only again", Read(F.Me, "Content/A.uasset") == "a v2" && FaultIsReadOnly(F, "Content/A.uasset"));
	return true;
}

GITUNREAL_TEST(FFaultRevertKilledTest, "GitUnreal.Commit.Fault.RevertKilled")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2, hours of work");

	FGitWorkflowResult Result;
	{
		FScopedGitFault Fault(FaultKill("restore"));
		Result = F.Workflow->Revert({ A });
	}
	TestFalse("revert with restore killed fails", Result.bSucceeded);
	// The backup is taken before anything is discarded.
	const std::vector<std::string> Backups = FindFiles(JoinPath(F.Me.Repository->GetGitDir(), "gitunreal-test-backup"), "A.uasset");
	TestEqual("one backup", Backups.size(), size_t(1));
	if (Backups.size() == 1)
	{
		std::string Saved;
		ReadFileText(Backups[0], Saved);
		TestEqual("the backup holds the work", Saved, std::string("a v2, hours of work"));
	}
	FGitLockState Lock = FaultServerLock(F, A);
	TestTrue("lock kept while the revert didn't finish", Lock.bLocked && Lock.bOurs);
	FaultHandleIndexLock(*this, F);

	Result = F.Workflow->Revert({ A });
	TestTrue("revert succeeds afterwards (" + Result.Error + ")", Result.bSucceeded);
	TestEqual("reverted", Read(F.Me, A), std::string("a v1"));
	Lock = FaultServerLock(F, A);
	TestFalse("released", Lock.bLocked);
	return true;
}

GITUNREAL_TEST(FFaultCommitKilledTest, "GitUnreal.Commit.Fault.CommitKilled")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	const std::string HeadBefore = FaultLocalHead(F);
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2");

	FGitWorkflowResult Result;
	{
		FScopedGitFault Fault(FaultKill("commit"));
		Result = F.Workflow->CheckIn({ A }, "A v2");
	}
	TestFalse("check-in with commit killed fails", Result.bSucceeded);
	TestEqual("no commit", FaultLocalHead(F), HeadBefore);
	TestEqual("work on disk", Read(F.Me, A), std::string("a v2"));
	const FGitLockState Lock = FaultServerLock(F, A);
	TestTrue("lock kept", Lock.bLocked && Lock.bOurs);
	FaultHandleIndexLock(*this, F);

	Result = F.Workflow->CheckIn({ A }, "A v2");
	TestTrue("check-in succeeds afterwards (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	TestEqual("server has it", FaultOriginHead(F), FaultLocalHead(F));
	TestFalse("released", FaultServerLock(F, A).bLocked);
	return true;
}

GITUNREAL_TEST(FFaultStaleIndexLockTest, "GitUnreal.Commit.Fault.StaleIndexLock")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}
	FWorkflowFixture F;
	if (!TestTrue(F.Error, F.Setup()))
	{
		return false;
	}
	const std::string A = "Content/A.uasset";
	const std::string HeadBefore = FaultLocalHead(F);
	TestTrue("check out", F.Workflow->CheckOut({ A }, true).bSucceeded);
	F.Me.WriteFile(A, "a v2");

	// What a crash in the middle of a git command leaves behind.
	const std::string IndexLock = JoinPath(F.Me.Repository->GetGitDir(), "index.lock");
	WriteFileText(IndexLock, std::string());
	FGitWorkflowResult Result = F.Workflow->CheckIn({ A }, "A v2");
	TestFalse("check-in refused", Result.bSucceeded);
	TestTrue("error explains index.lock (" + Result.Error + ")", Contains(Result.Error, "delete .git/index.lock"));
	TestEqual("no commit", FaultLocalHead(F), HeadBefore);
	TestEqual("work on disk", Read(F.Me, A), std::string("a v2"));
	TestTrue("lock kept", FaultServerLock(F, A).bOurs);
	TestTrue("the lock file is left alone", FileExists(IndexLock));

	RemoveFile(IndexLock);
	Result = F.Workflow->CheckIn({ A }, "A v2");
	TestTrue("works once it's deleted (" + Result.Error + ")", Result.bSucceeded && Result.bPushed);
	return true;
}
