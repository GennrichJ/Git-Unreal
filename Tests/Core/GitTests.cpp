// Tests that run the real git on this machine, in throwaway repositories. They stage files but never commit.

#include "TestFramework.h"

#include "GitUnrealProcess.h"
#include "GitUnrealCredentials.h"
#include "GitUnrealRepository.h"
#include "GitUnrealStatus.h"
#include "GitUnrealTestSupport.h"
#include "GitUnrealWorkflow.h"

#include <thread>

using namespace GitUnreal;

namespace
{
	const FGitStatusEntry* GitTestFindEntry(const FGitStatusSnapshot& Snapshot, const std::string& Path)
	{
		for (const FGitStatusEntry& Entry : Snapshot.Entries)
		{
			if (Entry.Path == Path)
			{
				return &Entry;
			}
		}
		return nullptr;
	}
}

GITUNREAL_TEST(FProcessTest, "GitUnreal.Git.Process")
{
	const std::string Git = GitUnrealTests::FindGitForTests();
	if (!TestFalse("git is installed", Git.empty()))
	{
		return false;
	}

	FGitProcessRequest Request;
	Request.Executable = Git;
	Request.Arguments = { "version" };
	FGitProcessResult Result = FGitProcess::Run(Request);
	TestTrue("git version succeeds", Result.Succeeded());
	TestTrue("git version prints a version", StartsWith(Result.StdOutString(), "git version"));

	// stdin round trip.
	Request.Arguments = { "hash-object", "--stdin" };
	Request.StdIn = ToBytes("hello\n");
	Result = FGitProcess::Run(Request);
	TestEqual("hash of hello", Trim(Result.StdOutString()), std::string("ce013625030ba8dba906f756967f9e9ca394464a"));

	// 8 MB in, so stdin and stdout pipes both fill: must not deadlock. The expected hash comes from git
	// reading the same bytes from a file.
	std::vector<uint8_t> Big(8 * 1024 * 1024);
	for (size_t Index = 0; Index < Big.size(); ++Index)
	{
		Big[Index] = static_cast<uint8_t>((Index * 31) ^ (Index >> 7));
	}
	GitUnrealTests::FTempRepo Scratch;
	const std::string BigFile = JoinPath(Scratch.Root, "big.bin");
	{
		std::string Text(Big.begin(), Big.end());
		WriteFileText(BigFile, Text);
	}
	Request.Arguments = { "hash-object", BigFile };
	const std::string Expected = Trim(FGitProcess::Run(Request).StdOutString());
	Request.Arguments = { "hash-object", "--stdin" };
	Request.StdIn = Big;
	Request.TimeoutSeconds = 60.0;
	Result = FGitProcess::Run(Request);
	TestTrue("big stdin succeeds", Result.Succeeded());
	TestEqual("hash of big stdin", Trim(Result.StdOutString()), Expected);

	// stdout streamed to a file.
	Request.StdIn.clear();
	Request.Arguments = { "cat-file", "-p", Expected };
	Request.WorkingDirectory = Scratch.Root;
	TestTrue("write the object", Scratch.Repository && Scratch.Repository->RunGit({ "hash-object", "-w", "big.bin" }).Succeeded());
	const std::string OutFile = JoinPath(Scratch.Root, "out.bin");
	Request.StdOutFile = OutFile;
	Result = FGitProcess::Run(Request);
	TestTrue("streamed to a file", Result.Succeeded() && Result.StdOut.empty());
	TestEqual("file has the content", FileSize(OutFile), static_cast<int64_t>(Big.size()));
	Request.StdOutFile.clear();

	// Failure keeps stderr apart from stdout and reports the exit code.
	Request.Arguments = { "rev-parse", "--verify", "refs/heads/does-not-exist-anywhere" };
	Result = FGitProcess::Run(Request);
	TestTrue("launched", Result.bLaunched);
	TestNotEqual("non-zero exit", Result.ExitCode, 0);
	TestFalse("stderr has the error", Result.StdErrString().empty());

	// Arguments with spaces, quotes and non-ASCII arrive intact.
	Request.WorkingDirectory.clear();
	Request.Arguments = { "-c", "gitunreal.test=a b \"c\" d\\ \xC3\xA9", "config", "--get", "gitunreal.test" };
	Result = FGitProcess::Run(Request);
	TestEqual("argument with spaces, quotes and UTF-8", Trim(Result.StdOutString()), std::string("a b \"c\" d\\ \xC3\xA9"));

	// Environment changes reach the child.
	Request.Arguments = { "config", "--get", "gitunreal.fromenv" };
	Request.Environment = { { "GIT_CONFIG_COUNT", "1" }, { "GIT_CONFIG_KEY_0", "gitunreal.fromenv" }, { "GIT_CONFIG_VALUE_0", "yes" } };
	Result = FGitProcess::Run(Request);
	TestEqual("environment", Trim(Result.StdOutString()), std::string("yes"));
	Request.Environment.clear();

	// A missing executable fails cleanly.
	Request.Executable = JoinPath(Scratch.Root, "no-such-git.exe");
	Request.Arguments = { "version" };
	Result = FGitProcess::Run(Request);
	TestFalse("missing executable is not launched", Result.bLaunched);

	// A tiny time limit on a slow command: the child is killed and reported as timed out.
	Request.Executable = Git;
	Request.Arguments = { "hash-object", "--stdin" };
	Request.StdIn = Big;
	Request.TimeoutSeconds = 0.000001;
	Result = FGitProcess::Run(Request);
	TestTrue("timed out", Result.bTimedOut);
	TestFalse("a timed-out command never counts as success", Result.Succeeded());

	// Many at once from several threads: each gets its own output (pipes are not inherited across children).
	std::vector<std::thread> Threads;
	std::vector<std::string> Outputs(16);
	for (size_t Index = 0; Index < Outputs.size(); ++Index)
	{
		Threads.emplace_back([&Outputs, &Git, Index]()
		{
			FGitProcessRequest Parallel;
			Parallel.Executable = Git;
			Parallel.Arguments = { "hash-object", "--stdin" };
			Parallel.StdIn = ToBytes(std::to_string(Index) + "\n");
			Parallel.TimeoutSeconds = 60.0;
			Outputs[Index] = Trim(FGitProcess::Run(Parallel).StdOutString());
		});
	}
	for (std::thread& Thread : Threads)
	{
		Thread.join();
	}
	Request.Arguments = { "hash-object", "--stdin" };
	Request.TimeoutSeconds = 60.0;
	for (size_t Index = 0; Index < Outputs.size(); ++Index)
	{
		Request.StdIn = ToBytes(std::to_string(Index) + "\n");
		TestEqual(Format("parallel run %d", static_cast<int>(Index)), Outputs[Index], Trim(FGitProcess::Run(Request).StdOutString()));
	}
	return true;
}

GITUNREAL_TEST(FRepositoryTest, "GitUnreal.Git.Repository")
{
	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()))
	{
		return false;
	}
	const std::shared_ptr<FGitRepository>& Repo = Temp.Repository;

	TestEqual("branch of a fresh repo", Repo->GetBranch(), std::string("main"));
	TestEqual("lock ref without upstream", Repo->GetLockRefName(), std::string("refs/heads/main"));
	TestTrue("root matches", SamePath(Repo->GetRoot(), AbsolutePath(Temp.Root)));

	Temp.WriteFile(".gitattributes", "*.uasset filter=lfs diff=lfs merge=lfs -text lockable\n*.umap filter=lfs diff=lfs merge=lfs -text lockable\n");
	Temp.WriteFile("Content/A.uasset", "a");
	Temp.WriteFile("Content/Sub Dir/B c.uasset", "b");
	Temp.WriteFile("Content/[x].uasset", "glob-looking name");
	Temp.WriteFile("Content/x.uasset", "would match the glob [x]");
	Temp.WriteFile("Content/Caf\xC3\xA9.uasset", "unicode");
	Temp.WriteFile("Source/Readme.txt", "text");

	// Paths go through stdin and are literal: "[x].uasset" must not also stage "x.uasset".
	const FGitProcessResult Add = Repo->RunGitWithPaths({ "add" }, { "Content/A.uasset", "Content/[x].uasset", "Content/Caf\xC3\xA9.uasset" }, true);
	TestTrue("git add (" + Add.Describe() + ")", Add.Succeeded());

	FGitStatusSnapshot Status;
	std::string Error;
	if (!TestTrue("status", Repo->GetStatus(Status, Error)))
	{
		AddError(Error);
		return false;
	}
	const FGitStatusEntry* A = GitTestFindEntry(Status, "Content/A.uasset");
	TestTrue("A is staged as added", A && A->IndexState == 'A');
	const FGitStatusEntry* Bracket = GitTestFindEntry(Status, "Content/[x].uasset");
	TestTrue("[x] is staged", Bracket && Bracket->IndexState == 'A');
	const FGitStatusEntry* X = GitTestFindEntry(Status, "Content/x.uasset");
	TestTrue("x is still untracked (literal pathspec)", X && X->Kind == EGitStatusEntryKind::Untracked);
	const FGitStatusEntry* Cafe = GitTestFindEntry(Status, "Content/Caf\xC3\xA9.uasset");
	TestTrue("unicode path comes back as UTF-8", Cafe && Cafe->IndexState == 'A');
	const FGitStatusEntry* B = GitTestFindEntry(Status, "Content/Sub Dir/B c.uasset");
	TestTrue("untracked file in a folder is listed per file", B && B->Kind == EGitStatusEntryKind::Untracked);

	// Modify a staged file: worktree state changes, index state stays.
	Temp.WriteFile("Content/A.uasset", "a, changed");
	Repo->GetStatus(Status, Error);
	A = GitTestFindEntry(Status, "Content/A.uasset");
	TestTrue("A is added and modified", A && A->IndexState == 'A' && A->WorktreeState == 'M');

	// Lockable attribute, as git-lfs sees it.
	FGitPathSet Lockable;
	TestTrue("check-attr", Repo->GetLockablePaths({ "Content/A.uasset", "Content/Sub Dir/B c.uasset", "Source/Readme.txt", "Maps/M.umap" }, Lockable, Error));
	TestTrue("uasset lockable", Lockable.count("Content/A.uasset") == 1);
	TestTrue("path with spaces lockable", Lockable.count("Content/Sub Dir/B c.uasset") == 1);
	TestTrue("umap lockable even if missing", Lockable.count("Maps/M.umap") == 1);
	TestFalse("txt not lockable", Lockable.count("Source/Readme.txt") == 1);

	// Path conversion.
	TestEqual("to relative", Repo->ToRelativePath(JoinPath(Temp.Root, "Content/A.uasset")), std::string("Content/A.uasset"));
	TestEqual("to relative, other case", Repo->ToRelativePath(ToLowerAscii(JoinPath(Temp.Root, "Content/A.uasset"))), std::string("content/a.uasset"));
	TestTrue("outside is empty", Repo->ToRelativePath(JoinPath(GetParentPath(Temp.Root), "elsewhere.txt")).empty());
	TestTrue("root itself is empty", Repo->ToRelativePath(Temp.Root).empty());

	// LFS endpoint, resolved by git-lfs from the remote, then from lfs.url.
	TestTrue("add remote", Temp.Git({ "remote", "add", "origin", "https://example.com/org/repo.git" }));
	std::string Endpoint;
	TestTrue("endpoint from remote", Repo->GetLfsEndpoint(Endpoint, Error));
	TestEqual("endpoint url", Endpoint, std::string("https://example.com/org/repo.git/info/lfs"));
	TestTrue("set lfs.url", Temp.Git({ "config", "lfs.url", "http://localhost:1234/custom/lfs" }));
	TestTrue("endpoint from lfs.url", Repo->GetLfsEndpoint(Endpoint, Error));
	TestEqual("custom endpoint url", Endpoint, std::string("http://localhost:1234/custom/lfs"));

	// SSH remotes: git-lfs derives an HTTPS endpoint, and says where to ask for access.
	FGitLfsSshEndpoint Ssh;
	TestTrue("endpoint with ssh details", Repo->GetLfsEndpoint(Endpoint, Error, &Ssh));
	TestFalse("an HTTP endpoint has no ssh details", Ssh.IsSet());
	Temp.Git({ "config", "--unset", "lfs.url" });
	Temp.Git({ "remote", "set-url", "origin", "git@example.com:org/repo.git" });
	TestTrue("endpoint from scp-style remote", Repo->GetLfsEndpoint(Endpoint, Error, &Ssh));
	TestEqual("ssh: https endpoint", Endpoint, std::string("https://example.com/org/repo.git/info/lfs"));
	TestEqual("ssh: host", Ssh.UserAndHost, std::string("git@example.com"));
	TestEqual("ssh: path", Ssh.Path, std::string("org/repo.git"));
	TestEqual("ssh: no port", Ssh.Port, std::string());
	Temp.Git({ "remote", "set-url", "origin", "ssh://git@example.com:2222/org/repo.git" });
	TestTrue("endpoint from ssh:// remote", Repo->GetLfsEndpoint(Endpoint, Error, &Ssh));
	TestEqual("ssh: host without the port", Ssh.UserAndHost, std::string("git@example.com"));
	TestEqual("ssh: port", Ssh.Port, std::string("2222"));

	// Upstream merge ref is what lock requests carry.
	TestTrue("set merge ref", Temp.Git({ "config", "branch.main.merge", "refs/heads/release" }));
	TestTrue("refresh branch", Repo->RefreshBranch(Error));
	TestEqual("lock ref follows upstream", Repo->GetLockRefName(), std::string("refs/heads/release"));

	// Operation markers.
	std::string What;
	TestFalse("nothing in progress", Repo->IsOperationInProgress(What));
	WriteFileText(JoinPath(Repo->GetGitDir(), "MERGE_HEAD"), "0000000000000000000000000000000000000000\n");
	TestTrue("merge in progress", Repo->IsOperationInProgress(What) && What == "a merge");
	RemoveFile(JoinPath(Repo->GetGitDir(), "MERGE_HEAD"));
	return true;
}

GITUNREAL_TEST(FRevertResavedTest, "GitUnreal.Git.RevertResavedNewFile")
{
	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()))
	{
		return false;
	}
	// A new asset that was added and then saved again: the staged and the current version differ.
	Temp.WriteFile("Content/New.uasset", "as added");
	Temp.Git({ "add", "Content/New.uasset" });
	Temp.WriteFile("Content/New.uasset", "saved again");

	FGitWorkflowSettings Settings;
	Settings.BackupRoot = JoinPath(Temp.Repository->GetGitDir(), "gitunreal-test-backup");
	FGitWorkflow Workflow(Temp.Repository, nullptr, Settings);
	const FGitWorkflowResult Result = Workflow.Revert({ "Content/New.uasset" });
	TestTrue("revert (" + Result.Error + ")", Result.bSucceeded);

	FGitStatusSnapshot Status;
	std::string Error;
	TestTrue("status", Temp.Repository->GetStatus(Status, Error));
	const FGitStatusEntry* New = GitTestFindEntry(Status, "Content/New.uasset");
	TestTrue("untracked again", New && New->Kind == EGitStatusEntryKind::Untracked);
	TestEqual("kept on disk", Temp.ReadFile("Content/New.uasset"), std::string("saved again"));
	std::string Backup;
	ReadFileText(JoinPath(Result.BackupFolder, "Content/New.uasset"), Backup);
	TestEqual("backed up", Backup, std::string("saved again"));
	return true;
}
