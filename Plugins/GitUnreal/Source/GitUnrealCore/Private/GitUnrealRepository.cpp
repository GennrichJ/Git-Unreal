#include "GitUnrealRepository.h"

#include "GitUnrealCredentials.h"

#include <algorithm>

using namespace GitUnreal;

// ---------------------------------------------------------------------------------------------------------
// FGitVersion

bool FGitVersion::Parse(const std::string& Text, FGitVersion& Out)
{
	size_t Pos = 0;
	auto IsDigit = [](char C) { return C >= '0' && C <= '9'; };
	while (Pos < Text.size() && !IsDigit(Text[Pos]))
	{
		++Pos;
	}
	int Parts[3] = { 0, 0, 0 };
	int PartCount = 0;
	while (PartCount < 3 && Pos < Text.size() && IsDigit(Text[Pos]))
	{
		int Value = 0;
		while (Pos < Text.size() && IsDigit(Text[Pos]))
		{
			Value = Value * 10 + (Text[Pos] - '0');
			++Pos;
		}
		Parts[PartCount++] = Value;
		if (Pos < Text.size() && Text[Pos] == '.')
		{
			++Pos;
		}
		else
		{
			break;
		}
	}
	if (PartCount < 2)
	{
		return false;
	}
	Out.Major = Parts[0];
	Out.Minor = Parts[1];
	Out.Patch = Parts[2];
	return true;
}

bool FGitVersion::IsAtLeast(int InMajor, int InMinor, int InPatch) const
{
	if (Major != InMajor)
	{
		return Major > InMajor;
	}
	if (Minor != InMinor)
	{
		return Minor > InMinor;
	}
	return Patch >= InPatch;
}

// ---------------------------------------------------------------------------------------------------------
// FGitLocator

std::string FGitLocator::FindGit(const std::string& PreferredPath)
{
	if (!PreferredPath.empty() && FileExists(PreferredPath))
	{
		return NormalizePath(PreferredPath);
	}

#ifdef _WIN32
	const char* ExeName = "git.exe";
	const char PathSeparator = ';';
#else
	const char* ExeName = "git";
	const char PathSeparator = ':';
#endif

	for (std::string Entry : Split(GetEnv("PATH"), PathSeparator, true))
	{
		Entry = Trim(Entry);
		if (Entry.size() >= 2 && Entry.front() == '"' && Entry.back() == '"')
		{
			Entry = Entry.substr(1, Entry.size() - 2);
		}
		if (Entry.empty())
		{
			continue;
		}
		const std::string Candidate = JoinPath(Entry, ExeName);
		if (FileExists(Candidate))
		{
			return NormalizePath(Candidate);
		}
	}

	std::vector<std::string> KnownLocations;
#ifdef _WIN32
	const std::string ProgramFiles = GetEnv("ProgramFiles");
	const std::string LocalAppData = GetEnv("LOCALAPPDATA");
	if (!ProgramFiles.empty())
	{
		KnownLocations.push_back(JoinPath(ProgramFiles, "Git/cmd/git.exe"));
	}
	if (!LocalAppData.empty())
	{
		KnownLocations.push_back(JoinPath(LocalAppData, "Programs/Git/cmd/git.exe"));
	}
#else
	KnownLocations = { "/opt/homebrew/bin/git", "/usr/local/bin/git", "/usr/bin/git" };
#endif
	for (const std::string& Candidate : KnownLocations)
	{
		if (FileExists(Candidate))
		{
			return NormalizePath(Candidate);
		}
	}
	return std::string();
}

void FGitLocator::AddKnownToolFoldersToPath()
{
#ifndef _WIN32
	std::string Path = GetEnv("PATH");
	const std::vector<std::string> Entries = Split(Path, ':', true);
	bool bChanged = false;
	for (const char* Folder : { "/opt/homebrew/bin", "/usr/local/bin", "/usr/bin" })
	{
		if (std::find(Entries.begin(), Entries.end(), Folder) == Entries.end() && DirectoryExists(Folder))
		{
			Path = Path.empty() ? std::string(Folder) : Path + ":" + Folder;
			bChanged = true;
		}
	}
	if (bChanged)
	{
		SetEnv("PATH", Path);
	}
#endif
}

bool FGitLocator::CheckVersions(const std::string& GitPath, FGitVersion& OutGit, FGitVersion& OutLfs, std::string& OutError)
{
	FGitProcessRequest Request;
	Request.Executable = GitPath;
	Request.Arguments = { "version" };
	Request.TimeoutSeconds = 30.0;
	FGitProcessResult Result = FGitProcess::Run(Request);
	if (!Result.Succeeded() || !FGitVersion::Parse(Result.StdOutString(), OutGit))
	{
		OutError = "Could not run git at '" + GitPath + "' (" + Result.Describe() + ").";
		return false;
	}
	if (!OutGit.IsAtLeast(MinGitMajor, MinGitMinor))
	{
		OutError = Format("git %s is too old. Git-Unreal needs git %d.%d or newer.", OutGit.ToString().c_str(), MinGitMajor, MinGitMinor);
		return false;
	}

	Request.Arguments = { "lfs", "version" };
	Result = FGitProcess::Run(Request);
	if (!Result.Succeeded() || !FGitVersion::Parse(Result.StdOutString(), OutLfs))
	{
		OutError = "git-lfs is not installed or git cannot find it (" + Result.Describe() + ").";
		return false;
	}
	if (!OutLfs.IsAtLeast(MinLfsMajor, MinLfsMinor))
	{
		OutError = Format("git-lfs %s is too old. Git-Unreal needs git-lfs %d.%d or newer.", OutLfs.ToString().c_str(), MinLfsMajor, MinLfsMinor);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------------------------------------
// FGitRepository

namespace
{
	std::vector<uint8_t> RepositoryNulSeparated(const std::vector<std::string>& Items)
	{
		std::vector<uint8_t> Bytes;
		for (const std::string& Item : Items)
		{
			Bytes.insert(Bytes.end(), Item.begin(), Item.end());
			Bytes.push_back(0);
		}
		return Bytes;
	}

	/**
	 * Keeps git, and whatever it starts, from waiting for a prompt nobody can see. GIT_TERMINAL_PROMPT covers git
	 * itself. ssh and ssh-keygen (commit signing) ask for passphrases on their own, and Windows' versions wait
	 * forever without a console. Sent to an askpass program that doesn't exist, the question fails at once. One
	 * the user has set up is used instead.
	 */
	std::vector<std::pair<std::string, std::string>> RepositoryNoPromptEnvironment()
	{
		const std::string AskPass = GetEnv("SSH_ASKPASS");
		return {
			{ "GIT_TERMINAL_PROMPT", "0" },
			{ "SSH_ASKPASS", AskPass.empty() ? std::string("gitunreal-no-prompt") : AskPass },
			{ "SSH_ASKPASS_REQUIRE", "force" },
		};
	}
}

std::shared_ptr<FGitRepository> FGitRepository::Open(const std::string& GitPath, const std::string& AnyPathInRepo, std::string& OutError)
{
	std::string StartDir = AbsolutePath(AnyPathInRepo);
	if (!DirectoryExists(StartDir))
	{
		StartDir = GetParentPath(StartDir);
	}

	FGitProcessRequest Request;
	Request.Executable = GitPath;
	Request.WorkingDirectory = StartDir;
	Request.Arguments = { "rev-parse", "--show-toplevel", "--absolute-git-dir" };
	Request.TimeoutSeconds = 30.0;
	const FGitProcessResult Result = FGitProcess::Run(Request);
	if (!Result.Succeeded())
	{
		OutError = "'" + StartDir + "' is not inside a git repository (" + Result.Describe() + ").";
		return nullptr;
	}

	const std::vector<std::string> Lines = SplitLines(Result.StdOutString());
	if (Lines.size() < 2)
	{
		OutError = "Unexpected output from git rev-parse: " + Result.StdOutString();
		return nullptr;
	}

	std::shared_ptr<FGitRepository> Repo(new FGitRepository());
	Repo->GitPath = GitPath;
	Repo->Root = AbsolutePath(Trim(Lines[0]));
	Repo->GitDir = AbsolutePath(Trim(Lines[1]));
	if (!Repo->RefreshBranch(OutError))
	{
		return nullptr;
	}
	return Repo;
}

std::string FGitRepository::GetBranch() const
{
	std::lock_guard<std::mutex> Lock(BranchLock);
	return Branch;
}

bool FGitRepository::RefreshBranch(std::string& OutError)
{
	// symbolic-ref works on an unborn branch (no commits yet), unlike rev-parse --abbrev-ref.
	const FGitProcessResult Head = RunGit({ "symbolic-ref", "-q", "--short", "HEAD" });
	if (!Head.bLaunched)
	{
		OutError = Head.Describe();
		return false;
	}
	const std::string NewBranch = Head.Succeeded() ? FirstLine(Head.StdOutString()) : std::string(); // exit 1 = detached

	std::string NewMergeRef;
	std::string NewRemote;
	if (!NewBranch.empty())
	{
		const FGitProcessResult Merge = RunGit({ "config", "--get", "branch." + NewBranch + ".merge" });
		if (Merge.Succeeded())
		{
			NewMergeRef = FirstLine(Merge.StdOutString());
		}
		const FGitProcessResult Remote = RunGit({ "config", "--get", "branch." + NewBranch + ".remote" });
		if (Remote.Succeeded())
		{
			NewRemote = FirstLine(Remote.StdOutString());
		}
	}

	std::lock_guard<std::mutex> Lock(BranchLock);
	Branch = NewBranch;
	UpstreamMergeRef = NewMergeRef;
	UpstreamRemote = NewRemote;
	return true;
}

FGitProcessResult FGitRepository::RunGitWithStdIn(const std::vector<std::string>& Arguments, std::vector<uint8_t> Input, bool bWritesIndex, double TimeoutSeconds) const
{
	FGitProcessRequest Request;
	Request.Executable = GitPath;
	Request.WorkingDirectory = Root;
	Request.TimeoutSeconds = TimeoutSeconds;
	Request.StdIn = std::move(Input);
	Request.Environment = RepositoryNoPromptEnvironment();
	Request.Arguments.reserve(Arguments.size() + 2);
	Request.Arguments.push_back("-c");
	Request.Arguments.push_back("core.quotepath=false");
	Request.Arguments.insert(Request.Arguments.end(), Arguments.begin(), Arguments.end());

	if (bWritesIndex)
	{
		std::lock_guard<std::mutex> Lock(IndexWriteLock);
		return FGitProcess::Run(Request);
	}
	return FGitProcess::Run(Request);
}

FGitProcessResult FGitRepository::RunGitToFile(const std::vector<std::string>& Arguments, const std::string& OutputFile, double TimeoutSeconds) const
{
	FGitProcessRequest Request;
	Request.Executable = GitPath;
	Request.WorkingDirectory = Root;
	Request.TimeoutSeconds = TimeoutSeconds;
	Request.StdOutFile = OutputFile;
	Request.Environment = RepositoryNoPromptEnvironment();
	Request.Arguments = { "-c", "core.quotepath=false" };
	Request.Arguments.insert(Request.Arguments.end(), Arguments.begin(), Arguments.end());
	return FGitProcess::Run(Request);
}

FGitProcessResult FGitRepository::RunGit(const std::vector<std::string>& Arguments, bool bWritesIndex, double TimeoutSeconds) const
{
	return RunGitWithStdIn(Arguments, std::vector<uint8_t>(), bWritesIndex, TimeoutSeconds);
}

FGitProcessResult FGitRepository::RunGitWithPaths(const std::vector<std::string>& Arguments, const std::vector<std::string>& RelativePaths, bool bWritesIndex, double TimeoutSeconds) const
{
	if (Arguments.empty())
	{
		FGitProcessResult Result;
		Result.CommandLine = "(no git subcommand)";
		return Result;
	}
	// --literal-pathspecs is a global option, so it goes before the subcommand.
	std::vector<std::string> FullArguments = { "--literal-pathspecs", Arguments[0], "--pathspec-from-file=-", "--pathspec-file-nul" };
	FullArguments.insert(FullArguments.end(), Arguments.begin() + 1, Arguments.end());
	return RunGitWithStdIn(FullArguments, RepositoryNulSeparated(RelativePaths), bWritesIndex, TimeoutSeconds);
}

bool FGitRepository::GetStatus(FGitStatusSnapshot& OutSnapshot, std::string& OutError) const
{
	// Default untracked mode: --untracked-files=all can't use git's untracked cache and costs seconds on a
	// large repository (3.4 s against 0.3 s in one measurement). Untracked folders come back collapsed ("Dir/"),
	// and are expanded to files below, which is rare and cheap.
	// --no-renames: git pairs files by similarity, so a rename entry would tie together two files the user picks,
	// locks and reverts separately. A rename is a new file and a deleted one.
	const FGitProcessResult Result = RunGit({ "--no-optional-locks", "status", "--porcelain=v2", "-z", "--branch", "--no-renames" });
	if (!Result.Succeeded())
	{
		OutError = "git status failed (" + Result.Describe() + ")";
		return false;
	}
	if (!FGitStatusParser::Parse(Result.StdOut, OutSnapshot, OutError))
	{
		return false;
	}

	std::vector<std::string> CollapsedFolders;
	std::vector<FGitStatusEntry> Kept;
	Kept.reserve(OutSnapshot.Entries.size());
	for (FGitStatusEntry& Entry : OutSnapshot.Entries)
	{
		if (Entry.Kind == EGitStatusEntryKind::Untracked && EndsWith(Entry.Path, "/"))
		{
			CollapsedFolders.push_back(Entry.Path);
		}
		else
		{
			Kept.push_back(std::move(Entry));
		}
	}
	OutSnapshot.Entries = std::move(Kept);

	// ls-files has no --pathspec-from-file, so folders go on the command line, a few at a time to stay under
	// argument limits. There is usually zero or a handful of untracked folders.
	const size_t FoldersPerCall = 100;
	for (size_t First = 0; First < CollapsedFolders.size(); First += FoldersPerCall)
	{
		std::vector<std::string> Arguments = { "--literal-pathspecs", "--no-optional-locks", "ls-files", "--others", "--exclude-standard", "-z", "--" };
		for (size_t Index = First; Index < std::min(First + FoldersPerCall, CollapsedFolders.size()); ++Index)
		{
			Arguments.push_back(CollapsedFolders[Index]);
		}
		const FGitProcessResult Others = RunGit(Arguments);
		if (!Others.Succeeded())
		{
			OutError = "listing untracked files failed (" + Others.Describe() + ")";
			return false;
		}
		for (const std::string& Path : SplitNulSeparated(Others.StdOut))
		{
			FGitStatusEntry Entry;
			Entry.Kind = EGitStatusEntryKind::Untracked;
			Entry.IndexState = '?';
			Entry.WorktreeState = '?';
			Entry.Path = Path;
			OutSnapshot.Entries.push_back(std::move(Entry));
		}
	}
	return true;
}

bool FGitRepository::GetLockablePaths(const std::vector<std::string>& RelativePaths, FGitPathSet& OutLockable, std::string& OutError) const
{
	OutLockable.clear();
	if (RelativePaths.empty())
	{
		return true;
	}
	const FGitProcessResult Result = RunGitWithStdIn({ "check-attr", "-z", "--stdin", "lockable" }, RepositoryNulSeparated(RelativePaths));
	if (!Result.Succeeded())
	{
		OutError = "git check-attr failed (" + Result.Describe() + ")";
		return false;
	}

	// Output is "<path> NUL <attribute> NUL <value> NUL" per path. Fields are split without dropping empties.
	std::vector<std::string> Fields;
	size_t Start = 0;
	for (size_t Index = 0; Index < Result.StdOut.size(); ++Index)
	{
		if (Result.StdOut[Index] == 0)
		{
			Fields.emplace_back(reinterpret_cast<const char*>(Result.StdOut.data() + Start), Index - Start);
			Start = Index + 1;
		}
	}
	if (Fields.size() % 3 != 0 || Fields.size() / 3 != RelativePaths.size())
	{
		OutError = Format("unexpected git check-attr output: %d fields for %d paths", static_cast<int>(Fields.size()), static_cast<int>(RelativePaths.size()));
		return false;
	}
	for (size_t Index = 0; Index < Fields.size(); Index += 3)
	{
		const std::string& Value = Fields[Index + 2];
		if (Value == "set" || Value == "true")
		{
			OutLockable.insert(Fields[Index]);
		}
	}
	return true;
}

std::string FGitRepository::FindSshPort(const std::string& UserAndHost, const std::string& Path) const
{
	// Everything an LFS endpoint can come from. `git remote -v` applies url.<base>.insteadOf.
	const std::string Text = RunGit({ "remote", "-v" }).StdOutString() + "\n"
		+ RunGit({ "config", "--get-regexp", "^(lfs\\.url|remote\\..*\\.lfsurl)$" }).StdOutString() + "\n"
		+ RunGit({ "config", "--file", ".lfsconfig", "--get-regexp", "^(lfs\\.url|remote\\..*\\.lfsurl)$" }).StdOutString();
	auto WithoutSlash = [](const std::string& Value) { return StartsWith(Value, "/") ? Value.substr(1) : Value; };
	for (const std::string& Line : SplitLines(Text))
	{
		for (const std::string& Word : SplitWhitespace(Line))
		{
			const size_t SchemeEnd = Word.find("://");
			if (SchemeEnd == std::string::npos || !Contains(ToLowerAscii(Word.substr(0, SchemeEnd)), "ssh"))
			{
				continue;
			}
			const std::string Rest = Word.substr(SchemeEnd + 3);
			const size_t Slash = Rest.find('/');
			const std::string Authority = Rest.substr(0, Slash);
			const size_t Colon = Authority.rfind(':');
			if (Slash == std::string::npos || Colon == std::string::npos)
			{
				continue;
			}
			const std::string Port = Authority.substr(Colon + 1);
			if (Authority.substr(0, Colon) == UserAndHost && WithoutSlash(Rest.substr(Slash)) == WithoutSlash(Path)
				&& !Port.empty() && Port.find_first_not_of("0123456789") == std::string::npos)
			{
				return Port;
			}
		}
	}
	return std::string();
}

bool FGitRepository::GetLfsEndpoint(std::string& OutUrl, std::string& OutError, FGitLfsSshEndpoint* OutSsh) const
{
	if (OutSsh)
	{
		*OutSsh = FGitLfsSshEndpoint();
	}
	const FGitProcessResult Result = RunGit({ "lfs", "env" }, false, 60.0);
	if (!Result.Succeeded())
	{
		OutError = "git lfs env failed (" + Result.Describe() + ")";
		return false;
	}
	const std::vector<std::string> Lines = SplitLines(Result.StdOutString());
	for (size_t Index = 0; Index < Lines.size(); ++Index)
	{
		const std::string& Line = Lines[Index];
		// "Endpoint=https://host/repo.git/info/lfs (auth=basic)". Other remotes print "Endpoint (name)=".
		if (StartsWith(Line, "Endpoint="))
		{
			std::string Url = Line.substr(9);
			const size_t Space = Url.find(' ');
			if (Space != std::string::npos)
			{
				Url = Url.substr(0, Space);
			}
			Url = Trim(Url);
			if (Url.empty())
			{
				break;
			}
			OutUrl = Url;
			// For an SSH URL the next line is "  SSH=git@host:org/repo.git". It leaves out the port.
			const std::string Next = Index + 1 < Lines.size() ? Trim(Lines[Index + 1]) : std::string();
			const size_t Colon = Next.find(':');
			if (OutSsh && StartsWith(Next, "SSH=") && Colon != std::string::npos)
			{
				OutSsh->UserAndHost = Next.substr(4, Colon - 4);
				OutSsh->Path = Next.substr(Colon + 1);
				OutSsh->Port = FindSshPort(OutSsh->UserAndHost, OutSsh->Path);
			}
			return true;
		}
	}
	OutError = "git-lfs reports no LFS endpoint. Does the repository have a remote?";
	return false;
}

std::string FGitRepository::GetLockRefName() const
{
	std::lock_guard<std::mutex> Lock(BranchLock);
	if (!UpstreamMergeRef.empty())
	{
		return UpstreamMergeRef;
	}
	return Branch.empty() ? std::string() : "refs/heads/" + Branch;
}

std::string FGitRepository::GetUpstreamRemote() const
{
	std::lock_guard<std::mutex> Lock(BranchLock);
	return UpstreamRemote;
}

std::string FGitRepository::GetUpstreamMergeRef() const
{
	std::lock_guard<std::mutex> Lock(BranchLock);
	return UpstreamMergeRef;
}

bool FGitRepository::HasCommits() const
{
	return RunGit({ "rev-parse", "-q", "--verify", "HEAD^{commit}" }).Succeeded();
}

bool FGitRepository::HasRemotes() const
{
	const FGitProcessResult Result = RunGit({ "remote" });
	return Result.Succeeded() && !Trim(Result.StdOutString()).empty();
}

bool FGitRepository::IsOperationInProgress(std::string& OutWhat) const
{
	static const char* const Markers[][2] = {
		{ "MERGE_HEAD", "a merge" },
		{ "rebase-merge", "a rebase" },
		{ "rebase-apply", "a rebase" },
		{ "CHERRY_PICK_HEAD", "a cherry-pick" },
		{ "REVERT_HEAD", "a revert" },
	};
	for (const auto& Marker : Markers)
	{
		const std::string Path = JoinPath(GitDir, Marker[0]);
		if (FileExists(Path) || DirectoryExists(Path))
		{
			OutWhat = Marker[1];
			return true;
		}
	}
	return false;
}

std::vector<std::string> FGitRepository::SplitNulSeparated(const std::vector<uint8_t>& Bytes)
{
	std::vector<std::string> Items;
	size_t Start = 0;
	for (size_t Index = 0; Index <= Bytes.size(); ++Index)
	{
		if (Index == Bytes.size() || Bytes[Index] == 0)
		{
			if (Index > Start)
			{
				// No trimming: a file name may start or end with a space.
				Items.emplace_back(reinterpret_cast<const char*>(Bytes.data() + Start), Index - Start);
			}
			Start = Index + 1;
		}
	}
	return Items;
}

bool FGitRepository::GetUnpushedPaths(FGitPathSet& OutPaths, std::string& OutError) const
{
	OutPaths.clear();
	if (!HasCommits() || !HasRemotes())
	{
		return true;
	}
	const FGitProcessResult Result = RunGit({ "log", "-z", "--name-only", "--no-renames", "--format=", "HEAD", "--not", "--remotes" });
	if (!Result.Succeeded())
	{
		OutError = "listing unpushed commits failed (" + Result.Describe() + ")";
		return false;
	}
	for (const std::string& Path : SplitNulSeparated(Result.StdOut))
	{
		// --format= leaves a newline between commits, which can end up in front of the next name.
		const size_t First = Path.find_first_not_of('\n');
		if (First != std::string::npos)
		{
			OutPaths.insert(Path.substr(First));
		}
	}
	return true;
}

bool FGitRepository::GetConfigUrlMatch(const std::string& Key, const std::string& Url, std::string& OutValue) const
{
	const FGitProcessResult Result = RunGit({ "config", "--get-urlmatch", Key, Url });
	if (!Result.Succeeded())
	{
		return false; // exit 1: not set
	}
	OutValue = FirstLine(Result.StdOutString());
	return true;
}

std::string FGitRepository::ToRelativePath(const std::string& InAbsolutePath) const
{
	const std::string Full = AbsolutePath(InAbsolutePath);
	const std::string Prefix = Root + "/";
	if (Full.size() <= Prefix.size())
	{
		return std::string();
	}
	// The repository root is matched case-insensitively on Windows and Mac, where the file system is.
#if defined(_WIN32) || defined(__APPLE__)
	const bool bMatches = EqualsIgnoreCaseAscii(Full.substr(0, Prefix.size()), Prefix);
#else
	const bool bMatches = Full.compare(0, Prefix.size(), Prefix) == 0;
#endif
	return bMatches ? Full.substr(Prefix.size()) : std::string();
}

std::string FGitRepository::ToAbsolutePath(const std::string& RelativePath) const
{
	return JoinPath(Root, RelativePath);
}
