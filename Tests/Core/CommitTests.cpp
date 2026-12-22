// Tests that need commits in a throwaway repository. They only run when GITUNREAL_TEST_COMMITS=1 (set by
// Tools/RunCommitTests.ps1, which the user runs, and by CI on its throwaway runners). Otherwise they skip.

#include "TestFramework.h"

#include "CommitTestSupport.h"
#include "GitUnrealLockClient.h"
#include "GitUnrealLockManager.h"
#include "GitUnrealRepository.h"
#include "GitUnrealStatus.h"

using namespace GitUnreal;
using namespace GitUnrealCommitTests;

GITUNREAL_TEST(FCommitStatusTest, "GitUnreal.Commit.Status")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}

	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()))
	{
		return false;
	}
	Temp.WriteFile("Edited.txt", "one");
	Temp.WriteFile("Deleted.txt", "two");
	Temp.WriteFile("Moved.txt", "three");
	Temp.WriteFile("Staged.txt", "four");
	Temp.WriteFile("Same.txt", "five");
	if (!TestTrue("commit (" + Temp.Error + ")", Temp.Commit("initial")))
	{
		return false;
	}

	Temp.WriteFile("Edited.txt", "one, edited");
	RemoveFile(JoinPath(Temp.Root, "Deleted.txt"));
	Temp.Git({ "mv", "Moved.txt", "Renamed.txt" });
	Temp.WriteFile("Staged.txt", "four, staged");
	Temp.Git({ "add", "Staged.txt" });
	Temp.WriteFile("New.txt", "new");
	// A new folder: git status reports it collapsed ("NewFolder/"); GetStatus must list the files.
	Temp.WriteFile("NewFolder/A.txt", "a");
	Temp.WriteFile("NewFolder/Deeper/B.txt", "b");

	FGitStatusSnapshot Snapshot;
	std::string Error;
	if (!TestTrue("status (" + Error + ")", Temp.Repository->GetStatus(Snapshot, Error)))
	{
		return false;
	}

	TestEqual("branch", Snapshot.Branch.Branch, std::string("main"));
	TestEqual("HEAD is a full commit id", Snapshot.Branch.HeadCommit.size(), size_t(40));

	auto Find = [&Snapshot](const std::string& Path) -> const FGitStatusEntry*
	{
		for (const FGitStatusEntry& Entry : Snapshot.Entries)
		{
			if (Entry.Path == Path)
			{
				return &Entry;
			}
		}
		return nullptr;
	};

	const FGitStatusEntry* Edited = Find("Edited.txt");
	TestTrue("edited: modified in worktree, not staged", Edited && Edited->Kind == EGitStatusEntryKind::Changed && Edited->WorktreeState == 'M' && !Edited->IsStaged());

	const FGitStatusEntry* Deleted = Find("Deleted.txt");
	TestTrue("deleted: deleted in worktree", Deleted && Deleted->WorktreeState == 'D');

	const FGitStatusEntry* Renamed = Find("Renamed.txt");
	TestTrue("renamed: the new path is a new file", Renamed && Renamed->Kind == EGitStatusEntryKind::Changed && Renamed->IndexState == 'A' && Renamed->OriginalPath.empty());
	const FGitStatusEntry* Moved = Find("Moved.txt");
	TestTrue("renamed: the old path is a deleted file", Moved && Moved->Kind == EGitStatusEntryKind::Changed && Moved->IndexState == 'D');

	const FGitStatusEntry* Staged = Find("Staged.txt");
	TestTrue("staged: modified in the index", Staged && Staged->IndexState == 'M' && Staged->IsStaged() && !Staged->IsModifiedInWorktree());

	TestTrue("unchanged file not listed", Find("Same.txt") == nullptr);

	const FGitStatusEntry* New = Find("New.txt");
	TestTrue("new file untracked", New && New->Kind == EGitStatusEntryKind::Untracked);
	TestTrue("new folder: file listed", Find("NewFolder/A.txt") != nullptr);
	TestTrue("new folder: nested file listed", Find("NewFolder/Deeper/B.txt") != nullptr);
	TestTrue("new folder: no collapsed folder entry", Find("NewFolder/") == nullptr);
	TestEqual("entry count", Snapshot.Entries.size(), size_t(8));
	return true;
}

GITUNREAL_TEST(FCommitLockManagerTest, "GitUnreal.Commit.LockManager")
{
	if (SkipUnlessCommitsAllowed(*this))
	{
		return true;
	}

	GitUnrealTests::FTempRepo Temp;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()) || !TestTrue("mock server", Server.Start()))
	{
		return false;
	}
	Temp.WriteFile(".gitattributes", "*.uasset lockable\n");
	Temp.WriteFile("Content/Clean.uasset", "clean");
	Temp.WriteFile("Content/Edited.uasset", "edited");
	if (!TestTrue("commit (" + Temp.Error + ")", Temp.Commit("initial")))
	{
		return false;
	}

	const std::string CleanPath = JoinPath(Temp.Root, "Content/Clean.uasset");
	const std::string EditedPath = JoinPath(Temp.Root, "Content/Edited.uasset");
	SetReadOnly(CleanPath, true); // as git-lfs leaves committed, unlocked lockable files
	SetReadOnly(EditedPath, true);

	FGitLfsLockClientSettings Settings;
	Settings.EndpointUrl = Server.EndpointUrl();
	Settings.RefName = "refs/heads/main";
	FGitLockManager Manager(Temp.Repository, std::make_shared<FGitLfsLockClient>(Settings, nullptr));

	std::vector<FGitLockOpResult> Locked = Manager.Lock({ "Content/Clean.uasset", "Content/Edited.uasset" });
	TestTrue("lock both", Locked.size() == 2 && Locked[0].Outcome == EGitLockOpOutcome::Succeeded && Locked[1].Outcome == EGitLockOpOutcome::Succeeded);
	TestFalse("locked files are writable", IsReadOnly(CleanPath) || IsReadOnly(EditedPath));

	// Work in one file, none in the other.
	Temp.WriteFile("Content/Edited.uasset", "edited, with unsaved work");

	std::vector<FGitLockOpResult> Unlocked = Manager.Unlock({ "Content/Clean.uasset", "Content/Edited.uasset" });
	TestTrue("clean committed file unlocks", Unlocked[0].Outcome == EGitLockOpOutcome::Succeeded);
	TestTrue("clean file is read-only again", IsReadOnly(CleanPath));
	TestFalse("cache: clean released", Manager.GetState("Content/Clean.uasset").bLocked);
	TestTrue("edited file refused", Unlocked[1].Outcome == EGitLockOpOutcome::RefusedModified);
	TestTrue("edited file still locked", Manager.GetState("Content/Edited.uasset").bLocked);
	TestFalse("edited file still writable", IsReadOnly(EditedPath));

	// Once the work is committed, the lock can go.
	if (!TestTrue("commit the edit (" + Temp.Error + ")", Temp.Commit("edit")))
	{
		return false;
	}
	Unlocked = Manager.Unlock({ "Content/Edited.uasset" });
	TestTrue("committed edit unlocks", Unlocked[0].Outcome == EGitLockOpOutcome::Succeeded);
	TestTrue("committed edit is read-only", IsReadOnly(EditedPath));
	TestEqual("server has no locks left", Server.LockCount(), 0);

	// Force releases a lock on a file with work in it, and leaves the file writable so the work isn't stuck.
	Locked = Manager.Lock({ "Content/Clean.uasset" });
	Temp.WriteFile("Content/Clean.uasset", "clean, now edited");
	Unlocked = Manager.Unlock({ "Content/Clean.uasset" }, true);
	TestTrue("force unlock", Unlocked[0].Outcome == EGitLockOpOutcome::Succeeded);
	TestFalse("force-unlocked file with work stays writable", IsReadOnly(CleanPath));
	return true;
}
