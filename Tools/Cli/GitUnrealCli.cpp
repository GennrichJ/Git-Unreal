// gitunreal: Git-Unreal's core from the command line, for checking a repository and timing locks without
// starting Unreal.
//
//   gitunreal status [--repo <path>]
//   gitunreal locks  [--repo <path>] [--list]
//   gitunreal bench  [--repo <path>] [--count 300] [--concurrency 32] [--prefix Content/Bench]
//
// bench creates and releases real locks on made-up paths (<prefix>/Asset_<n>.uasset): run it only against
// a throwaway repository.

#include "GitUnrealCredentials.h"
#include "GitUnrealHttp.h"
#include "GitUnrealLockClient.h"
#include "GitUnrealRepository.h"
#include "GitUnrealStatus.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifndef GITUNREAL_VERSION
#define GITUNREAL_VERSION "unknown" // CMakeLists.txt sets it from GitUnreal.uplugin
#endif

using namespace GitUnreal;

namespace
{
	const char* const UsageText =
		"Usage: gitunreal <command> [options]\n"
		"\n"
		"Commands:\n"
		"  status   Time `git status` and summarize it.\n"
		"  locks    Read every LFS lock from the server, split into ours and theirs.\n"
		"  bench    Lock, verify and unlock --count made-up paths (a throwaway repository only).\n"
		"\n"
		"Options:\n"
		"  --repo <path>        Repository (default: the current folder).\n"
		"  --git <path>         git executable (default: found on PATH or in the usual places).\n"
		"  --list               locks: print every lock.\n"
		"  --count <n>          bench: number of locks (default 300).\n"
		"  --concurrency <n>    Requests in flight at once (default 32).\n"
		"  --prefix <folder>    bench: folder of the made-up paths (default Content/Bench).\n"
		"  --verbose            Print every git command and HTTP request.\n"
		"  --version            Print the version of gitunreal.\n";

	/** Shows our UTF-8 output correctly in the console, and puts the console's code page back afterwards. */
	struct FUtf8Console
	{
		const UINT Previous = GetConsoleOutputCP();
		FUtf8Console() { SetConsoleOutputCP(CP_UTF8); }
		~FUtf8Console()
		{
			if (Previous != 0)
			{
				SetConsoleOutputCP(Previous);
			}
		}
		FUtf8Console(const FUtf8Console&) = delete;
		FUtf8Console& operator=(const FUtf8Console&) = delete;
	};

	int CliFail(const std::string& Message)
	{
		std::fprintf(stderr, "gitunreal: %s\n", Message.c_str());
		return 1;
	}

	int CliCount(const std::vector<FGitLfsLockResult>& Results, EGitLfsLockOutcome Outcome)
	{
		int Count = 0;
		for (const FGitLfsLockResult& Result : Results)
		{
			Count += Result.Outcome == Outcome ? 1 : 0;
		}
		return Count;
	}
}

// wmain: main's arguments come in the system code page, which can't hold every path.
int wmain(int ArgCount, wchar_t** WideArgs)
{
	const FUtf8Console Console;
	std::vector<std::string> Args;
	for (int Index = 0; Index < ArgCount; ++Index)
	{
		Args.push_back(WideToUtf8(WideArgs[Index]));
	}
	std::string Command, RepoPath = ".", GitHint, Prefix = "Content/Bench";
	int Count = 300;
	int Concurrency = 32;
	bool bVerbose = false;
	bool bList = false;
	for (int Index = 1; Index < ArgCount; ++Index)
	{
		const std::string Arg = Args[Index];
		const bool bHasValue = Index + 1 < ArgCount;
		if (Arg == "--repo" && bHasValue) { RepoPath = Args[++Index]; }
		else if (Arg == "--git" && bHasValue) { GitHint = Args[++Index]; }
		else if (Arg == "--prefix" && bHasValue) { Prefix = Args[++Index]; }
		else if (Arg == "--count" && bHasValue) { Count = static_cast<int>(ParseInt(Args[++Index], 300)); }
		else if (Arg == "--concurrency" && bHasValue) { Concurrency = static_cast<int>(ParseInt(Args[++Index], 32)); }
		else if (Arg == "--verbose") { bVerbose = true; }
		else if (Arg == "--list") { bList = true; }
		else if (Arg == "--version") { std::printf("gitunreal %s\n", GITUNREAL_VERSION); return 0; }
		else if (Arg == "--help" || Arg == "-h") { std::printf("%s", UsageText); return 0; }
		else if (Command.empty() && !StartsWith(Arg, "-")) { Command = Arg; }
		else { std::fprintf(stderr, "gitunreal: unknown argument '%s'\n\n%s", Arg.c_str(), UsageText); return 2; }
	}
	if (Command.empty())
	{
		std::printf("%s", UsageText);
		return 2;
	}

	SetLogSink([bVerbose](ELogLevel Level, const std::string& Message)
	{
		if (Level == ELogLevel::Verbose && !bVerbose)
		{
			return;
		}
		std::fprintf(Level >= ELogLevel::Warning ? stderr : stdout, "%s%s\n",
			Level == ELogLevel::Error ? "error: " : Level == ELogLevel::Warning ? "warning: " : "", Message.c_str());
	});

	FGitLocator::AddKnownToolFoldersToPath();
	const std::string Git = FGitLocator::FindGit(GitHint);
	FGitVersion GitVersion, LfsVersion;
	std::string Error;
	if (Git.empty() || !FGitLocator::CheckVersions(Git, GitVersion, LfsVersion, Error))
	{
		return CliFail(Git.empty() ? "git not found" : Error);
	}
	std::printf("git %s, git-lfs %s (%s)\n", GitVersion.ToString().c_str(), LfsVersion.ToString().c_str(), Git.c_str());

	const std::shared_ptr<FGitRepository> Repo = FGitRepository::Open(Git, RepoPath, Error);
	if (!Repo)
	{
		return CliFail(Error);
	}
	std::printf("Repository %s, branch '%s', lock ref '%s'\n", Repo->GetRoot().c_str(), Repo->GetBranch().c_str(), Repo->GetLockRefName().c_str());

	if (Command == "status")
	{
		const double Start = NowSeconds();
		FGitStatusSnapshot Status;
		if (!Repo->GetStatus(Status, Error))
		{
			return CliFail(Error);
		}
		const double Ms = (NowSeconds() - Start) * 1000.0;
		int Changed = 0, Untracked = 0, Conflicted = 0;
		for (const FGitStatusEntry& Entry : Status.Entries)
		{
			Untracked += Entry.Kind == EGitStatusEntryKind::Untracked ? 1 : 0;
			Conflicted += Entry.IsConflicted() ? 1 : 0;
			Changed += Entry.Kind == EGitStatusEntryKind::Changed || Entry.Kind == EGitStatusEntryKind::Renamed ? 1 : 0;
		}
		std::printf("status: %.0f ms; %d entries (%d changed, %d untracked, %d conflicted); HEAD %s, upstream '%s' +%d -%d\n",
			Ms, static_cast<int>(Status.Entries.size()), Changed, Untracked, Conflicted, Status.Branch.HeadCommit.substr(0, 10).c_str(),
			Status.Branch.Upstream.c_str(), Status.Branch.Ahead, Status.Branch.Behind);
		return 0;
	}

	if (Command != "locks" && Command != "bench")
	{
		std::fprintf(stderr, "gitunreal: unknown command '%s'\n\n%s", Command.c_str(), UsageText);
		return 2;
	}

	FGitLfsLockClientSettings Settings;
	if (!FGitLfsLockClientSettings::FromRepository(*Repo, Settings, Error))
	{
		return CliFail(Error);
	}
	Settings.MaxConcurrentRequests = Concurrency;
	const std::shared_ptr<IGitHttpTransport> Transport = CreateDefaultGitHttpTransport();
	FGitLfsLockClient Client(Settings, CreateGitCredentialProvider(Repo, Settings.Ssh), Transport);
	std::printf("LFS endpoint %s (%s, authenticate first: %s)\n", RedactUrls(Settings.EndpointUrl).c_str(), Transport->GetName(), Settings.bAuthenticateFirst ? "yes" : "no");

	if (Command == "locks")
	{
		std::vector<FGitLfsLock> Ours, Theirs;
		const double Start = NowSeconds();
		if (!Client.VerifyLocks(Ours, Theirs, Error))
		{
			return CliFail(Error);
		}
		std::printf("locks: %.0f ms; %d ours, %d theirs (%d requests)\n",
			(NowSeconds() - Start) * 1000.0, static_cast<int>(Ours.size()), static_cast<int>(Theirs.size()), Client.GetLastStats().Requests);
		if (bList)
		{
			for (const FGitLfsLock& Lock : Ours)
			{
				std::printf("  ours    %s\n", Lock.Path.c_str());
			}
			for (const FGitLfsLock& Lock : Theirs)
			{
				std::printf("  theirs  %s (%s)\n", Lock.Path.c_str(), Lock.OwnerName.c_str());
			}
		}
		return 0;
	}

	// bench
	std::vector<std::string> Paths;
	for (int Index = 1; Index <= Count; ++Index)
	{
		Paths.push_back(Prefix + "/Asset_" + std::to_string(Index) + ".uasset");
	}

	double Start = NowSeconds();
	const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(Paths);
	const double LockMs = (NowSeconds() - Start) * 1000.0;
	const FGitLfsLockClientStats LockStats = Client.GetLastStats();

	std::vector<FGitLfsLock> Ours, Theirs;
	Start = NowSeconds();
	const bool bVerified = Client.VerifyLocks(Ours, Theirs, Error);
	const double VerifyMs = (NowSeconds() - Start) * 1000.0;

	std::vector<std::string> Ids;
	for (const FGitLfsLockResult& Result : Created)
	{
		if (Result.Succeeded())
		{
			Ids.push_back(Result.Id);
		}
	}
	Start = NowSeconds();
	const std::vector<FGitLfsLockResult> Released = Client.UnlockByIds(Ids);
	const double UnlockMs = (NowSeconds() - Start) * 1000.0;
	const FGitLfsLockClientStats UnlockStats = Client.GetLastStats();

	std::vector<FGitLfsLock> After, AfterTheirs;
	Client.VerifyLocks(After, AfterTheirs, Error);

	std::printf("bench N=%d c=%d: lock %.0f ms (%d ok, %d already locked, %d failed; %d retries, max in flight %d)\n",
		Count, Concurrency, LockMs, static_cast<int>(Ids.size()), CliCount(Created, EGitLfsLockOutcome::AlreadyLocked),
		CliCount(Created, EGitLfsLockOutcome::Failed), LockStats.Retries, LockStats.MaxInFlight);
	std::printf("bench: verify %.0f ms (%s, %d ours)\n", VerifyMs, bVerified ? "ok" : Error.c_str(), static_cast<int>(Ours.size()));
	std::printf("bench: unlock %.0f ms (%d ok, %d failed; %d retries); %d of ours left afterwards\n",
		UnlockMs, CliCount(Released, EGitLfsLockOutcome::Succeeded), CliCount(Released, EGitLfsLockOutcome::Failed), UnlockStats.Retries, static_cast<int>(After.size()));
	for (const FGitLfsLockResult& Result : Created)
	{
		if (!Result.Succeeded())
		{
			std::fprintf(stderr, "  lock %s: %s\n", Result.Path.c_str(), Result.Message.c_str());
			break;
		}
	}
	return static_cast<int>(Ids.size()) == Count && After.empty() ? 0 : 1;
}
