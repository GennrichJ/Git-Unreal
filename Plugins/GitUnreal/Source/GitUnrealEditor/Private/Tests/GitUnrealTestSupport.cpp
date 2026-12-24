#include "GitUnrealTestSupport.h"

#include "GitUnrealJson.h"
#include "GitUnrealRepository.h"

#include <algorithm>
#include <filesystem>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _MSC_VER
#pragma warning(push, 0)
#pragma warning(disable : 4668 4005)
#endif
#if __has_include("Microsoft/AllowMicrosoftPlatformTypes.h") // the Unreal build
#include "Microsoft/AllowMicrosoftPlatformTypes.h"
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#if __has_include("Microsoft/HideMicrosoftPlatformTypes.h")
#include "Microsoft/HideMicrosoftPlatformTypes.h"
#endif
#pragma comment(lib, "ws2_32.lib")
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#endif

namespace GitUnrealTests
{
	using namespace GitUnreal; // not at file scope: Unreal may compile this file together with others

	namespace
	{
		std::mutex& TestsRootMutex()
		{
			static std::mutex Mutex;
			return Mutex;
		}

		std::string& TestsRootRef()
		{
			static std::string Root;
			return Root;
		}

		std::string NewTestFolderName()
		{
			return RandomId().substr(0, 12);
		}

		bool TestIsUnderRoot(const std::string& Path)
		{
			const std::string Root = GetTestsRoot();
			const std::string Full = AbsolutePath(Path) + "/";
			return Full.size() >= Root.size() && EqualsIgnoreCaseAscii(Full.substr(0, Root.size()), Root);
		}
	}

	std::string FindGitForTests()
	{
		return FGitLocator::FindGit();
	}

	bool AreCommitTestsAllowed()
	{
		return GetEnv(CommitTestsEnvVar) == "1";
	}

	std::string GetTestsRoot()
	{
		std::lock_guard<std::mutex> Lock(TestsRootMutex());
		if (TestsRootRef().empty())
		{
			std::string Root = GetEnv("GITUNREAL_TEST_ROOT");
			if (Root.empty())
			{
				std::error_code Error;
				const std::filesystem::path Temp = std::filesystem::temp_directory_path(Error);
#ifdef _WIN32
				Root = JoinPath(WideToUtf8(Temp.wstring()), "GitUnrealTests");
#else
				Root = JoinPath(Temp.string(), "GitUnrealTests");
#endif
			}
			TestsRootRef() = AbsolutePath(Root) + "/";
		}
		return TestsRootRef();
	}

	void SetTestsRoot(const std::string& Folder)
	{
		std::lock_guard<std::mutex> Lock(TestsRootMutex());
		TestsRootRef() = AbsolutePath(Folder) + "/";
	}

	// -----------------------------------------------------------------------------------------------------
	// FTempRepo

	FTempRepo::FTempRepo()
	{
		Root = GetTestsRoot() + NewTestFolderName();
		MakeDirectories(Root);

		const std::string GitPath = FindGitForTests();
		if (GitPath.empty())
		{
			Error = "git not found";
			return;
		}

		FGitProcessRequest Request;
		Request.Executable = GitPath;
		Request.WorkingDirectory = Root;
		Request.Arguments = { "init", "-q", "-b", "main" };
		const FGitProcessResult Result = FGitProcess::Run(Request);
		if (!Result.Succeeded())
		{
			Error = Result.Describe();
			return;
		}
		Repository = FGitRepository::Open(GitPath, Root, Error);
		if (Repository)
		{
			// Identity for any command that needs one, and no line-ending conversion.
			Git({ "config", "user.name", "GitUnreal Tests" });
			Git({ "config", "user.email", "tests@example.invalid" });
			Git({ "config", "core.autocrlf", "false" });
		}
	}

	FTempRepo::FTempRepo(const FTempBareRepo& Origin, bool bNoCheckout)
	{
		Root = GetTestsRoot() + NewTestFolderName();
		const std::string GitPath = FindGitForTests();
		if (GitPath.empty() || !Origin.IsValid())
		{
			Error = GitPath.empty() ? "git not found" : "invalid origin";
			return;
		}
		if (!AreCommitTestsAllowed())
		{
			Error = "clones are only made in commit runs";
			return;
		}
		FGitProcessRequest Request;
		Request.Executable = GitPath;
		Request.WorkingDirectory = GetParentPath(Root);
		// -c applies during the clone's own checkout, so files are written the way the test expects. Setting
		// core.autocrlf afterwards would leave files checked out with the machine's global setting looking modified.
		Request.Arguments = { "clone", "-q", "-c", "core.autocrlf=false" };
		if (bNoCheckout)
		{
			Request.Arguments.push_back("--no-checkout");
		}
		Request.Arguments.push_back(Origin.Root);
		Request.Arguments.push_back(Root);
		const FGitProcessResult Result = FGitProcess::Run(Request);
		if (!Result.Succeeded())
		{
			Error = Result.Describe();
			return;
		}
		Repository = FGitRepository::Open(GitPath, Root, Error);
		if (Repository)
		{
			Git({ "config", "user.name", "GitUnreal Teammate" });
			Git({ "config", "user.email", "teammate@example.invalid" });
			Git({ "config", "core.autocrlf", "false" });
		}
	}

	FTempRepo::~FTempRepo()
	{
		// Lockable files may be read-only; DeleteDirectoryTree clears the flag.
		Repository.reset();
		DeleteDirectoryTree(Root);
	}

	void FTempRepo::WriteFile(const std::string& RelativePath, const std::string& Contents) const
	{
		WriteFileText(JoinPath(Root, RelativePath), Contents);
	}

	std::string FTempRepo::ReadFile(const std::string& RelativePath) const
	{
		std::string Text;
		ReadFileText(JoinPath(Root, RelativePath), Text);
		return Text;
	}

	bool FTempRepo::Git(const std::vector<std::string>& Arguments) const
	{
		for (const std::string& Argument : Arguments)
		{
			if (Argument == "commit" || Argument == "push")
			{
				Log(ELogLevel::Error, "FTempRepo::Git refuses 'commit' and 'push'; use FTempRepo::Commit and PushToOrigin");
				return false;
			}
		}
		return Repository && Repository->RunGit(Arguments, true).Succeeded();
	}

	void FTempRepo::DisableLfs() const
	{
		for (const char* Key : { "filter.lfs.process", "filter.lfs.clean", "filter.lfs.smudge" })
		{
			Git({ "config", Key, "" });
		}
		Git({ "config", "filter.lfs.required", "false" });
		Git({ "config", "core.hooksPath", "no-hooks" }); // hooks git-lfs installed earlier
	}

	bool FTempRepo::CheckHistoryWriteAllowed()
	{
		if (!AreCommitTestsAllowed())
		{
			Error = std::string("commits are not allowed in this run (") + CommitTestsEnvVar + " is not 1)";
			return false;
		}
		if (!Repository || !TestIsUnderRoot(Repository->GetRoot()))
		{
			Error = "refusing to write history outside " + GetTestsRoot();
			return false;
		}
		// Every remote must be a throwaway repository too.
		const FGitProcessResult Remotes = Repository->RunGit({ "remote" }, false);
		if (!Remotes.Succeeded())
		{
			Error = "could not list remotes";
			return false;
		}
		for (const std::string& Line : SplitLines(Remotes.StdOutString()))
		{
			const std::string Name = Trim(Line);
			if (Name.empty())
			{
				continue;
			}
			const FGitProcessResult Url = Repository->RunGit({ "remote", "get-url", Name }, false);
			std::string UrlPath = Trim(Url.StdOutString());
			if (StartsWith(UrlPath, "file://"))
			{
				UrlPath = UrlPath.substr(7);
			}
			if (!Url.Succeeded() || Contains(UrlPath, "://") || !TestIsUnderRoot(UrlPath))
			{
				Error = "refusing to write history: remote '" + Name + "' is not a throwaway test repository";
				return false;
			}
		}
		return true;
	}

	bool FTempRepo::Commit(const std::string& Message)
	{
		if (!CheckHistoryWriteAllowed())
		{
			return false;
		}
		if (!Repository->RunGit({ "add", "-A" }, true).Succeeded())
		{
			Error = "git add -A failed";
			return false;
		}
		const FGitProcessResult Result = Repository->RunGit({ "commit", "-q", "-m", Message }, true);
		if (!Result.Succeeded())
		{
			Error = "git commit failed (" + Result.Describe() + ")";
			return false;
		}
		return true;
	}

	bool FTempRepo::AddOrigin(const FTempBareRepo& Origin)
	{
		if (!Repository || !Origin.IsValid() || !TestIsUnderRoot(Origin.Root))
		{
			Error = "invalid origin";
			return false;
		}
		return Git({ "remote", "add", "origin", Origin.Root });
	}

	bool FTempRepo::PushToOrigin()
	{
		if (!CheckHistoryWriteAllowed())
		{
			return false;
		}
		const FGitProcessResult Result = Repository->RunGit({ "push", "-q", "-u", "origin", "HEAD:refs/heads/main" }, false);
		if (!Result.Succeeded())
		{
			Error = "git push failed (" + Result.Describe() + ")";
			return false;
		}
		// -u with HEAD:refs/heads/main doesn't always record the upstream for the local branch; set it explicitly.
		Git({ "branch", "--set-upstream-to=origin/main" });
		std::string RefreshError;
		Repository->RefreshBranch(RefreshError);
		return true;
	}

	// -----------------------------------------------------------------------------------------------------
	// FTempBareRepo

	FTempBareRepo::FTempBareRepo()
	{
		Root = GetTestsRoot() + NewTestFolderName() + ".origin.git";
		MakeDirectories(Root);
		const std::string GitPath = FindGitForTests();
		if (GitPath.empty())
		{
			Error = "git not found";
			return;
		}
		FGitProcessRequest Request;
		Request.Executable = GitPath;
		Request.WorkingDirectory = Root;
		Request.Arguments = { "init", "-q", "--bare", "-b", "main" };
		const FGitProcessResult Result = FGitProcess::Run(Request);
		bValid = Result.Succeeded();
		if (!bValid)
		{
			Error = Result.Describe();
		}
	}

	FTempBareRepo::~FTempBareRepo()
	{
		DeleteDirectoryTree(Root);
	}

	// -----------------------------------------------------------------------------------------------------
	// FMockLfsServer

#ifdef _WIN32
	namespace
	{
		const uintptr_t MockInvalidSocket = static_cast<uintptr_t>(INVALID_SOCKET);

		const char* MockStatusText(int Status)
		{
			switch (Status)
			{
			case 200: return "OK";
			case 201: return "Created";
			case 302: return "Found";
			case 401: return "Unauthorized";
			case 403: return "Forbidden";
			case 404: return "Not Found";
			case 409: return "Conflict";
			case 429: return "Too Many Requests";
			case 503: return "Service Unavailable";
			default: return "Status";
			}
		}

		std::string MockUrlDecode(const std::string& Text)
		{
			std::string Out;
			for (size_t Index = 0; Index < Text.size(); ++Index)
			{
				const char C = Text[Index];
				if (C == '%' && Index + 2 < Text.size())
				{
					Out.push_back(static_cast<char>(std::strtol(Text.substr(Index + 1, 2).c_str(), nullptr, 16)));
					Index += 2;
				}
				else
				{
					Out.push_back(C == '+' ? ' ' : C);
				}
			}
			return Out;
		}

		/** Value of a query parameter, decoded; bFound tells an empty value from a missing one. */
		std::string MockQueryValue(const std::string& Query, const std::string& Name, bool& bFound)
		{
			bFound = false;
			for (const std::string& Pair : Split(Query, '&', true))
			{
				const size_t Equals = Pair.find('=');
				const std::string Key = MockUrlDecode(Pair.substr(0, Equals));
				if (Key == Name)
				{
					bFound = true;
					return Equals == std::string::npos ? std::string() : MockUrlDecode(Pair.substr(Equals + 1));
				}
			}
			return std::string();
		}

		FGitJson MockMessage(const std::string& Message)
		{
			FGitJson Object = FGitJson::MakeObject();
			Object.Set("message", Message);
			return Object;
		}

		bool MockSendAll(SOCKET Socket, const std::string& Data)
		{
			size_t Sent = 0;
			while (Sent < Data.size())
			{
				const int Result = send(Socket, Data.data() + Sent, static_cast<int>(std::min<size_t>(Data.size() - Sent, 1 << 20)), 0);
				if (Result <= 0)
				{
					return false;
				}
				Sent += static_cast<size_t>(Result);
			}
			return true;
		}
	}

	FMockLfsServer::FMockLfsServer()
		: ListenSocket(MockInvalidSocket)
	{
	}

	FMockLfsServer::~FMockLfsServer()
	{
		Stop();
	}

	bool FMockLfsServer::Start()
	{
		WSADATA Data;
		if (WSAStartup(MAKEWORD(2, 2), &Data) != 0)
		{
			return false;
		}
		SOCKET Listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (Listener == INVALID_SOCKET)
		{
			WSACleanup();
			return false;
		}
		sockaddr_in Address{};
		Address.sin_family = AF_INET;
		Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		Address.sin_port = 0; // any free port
		int AddressLength = sizeof(Address);
		if (bind(Listener, reinterpret_cast<sockaddr*>(&Address), sizeof(Address)) != 0
			|| listen(Listener, SOMAXCONN) != 0
			|| getsockname(Listener, reinterpret_cast<sockaddr*>(&Address), &AddressLength) != 0)
		{
			closesocket(Listener);
			WSACleanup();
			return false;
		}
		Port = ntohs(Address.sin_port);
		ListenSocket = static_cast<uintptr_t>(Listener);
		bStopping = false;
		AcceptThread = std::thread([this]() { AcceptLoop(); });
		return true;
	}

	void FMockLfsServer::Stop()
	{
		if (ListenSocket == MockInvalidSocket)
		{
			return;
		}
		bStopping = true;
		closesocket(static_cast<SOCKET>(ListenSocket)); // ends accept()
		if (AcceptThread.joinable())
		{
			AcceptThread.join();
		}
		std::vector<std::thread> Threads;
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			for (uintptr_t Socket : OpenSockets)
			{
				shutdown(static_cast<SOCKET>(Socket), SD_BOTH); // ends a blocked recv()
			}
			Threads.swap(ConnectionThreads);
		}
		for (std::thread& Thread : Threads)
		{
			Thread.join();
		}
		ListenSocket = MockInvalidSocket;
		WSACleanup();
	}

	void FMockLfsServer::AcceptLoop()
	{
		while (!bStopping)
		{
			const SOCKET Client = accept(static_cast<SOCKET>(ListenSocket), nullptr, nullptr);
			if (Client == INVALID_SOCKET)
			{
				if (bStopping)
				{
					return;
				}
				continue;
			}
			std::lock_guard<std::mutex> Lock(Mutex);
			OpenSockets.push_back(static_cast<uintptr_t>(Client));
			ConnectionThreads.emplace_back([this, Client]() { ServeConnection(static_cast<uintptr_t>(Client)); });
		}
	}

	void FMockLfsServer::ServeConnection(uintptr_t InSocket)
	{
		const SOCKET Socket = static_cast<SOCKET>(InSocket);
		DWORD TimeoutMs = 30000;
		setsockopt(Socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));

		std::string Buffer;
		char Chunk[16 * 1024];
		bool bOpen = true;
		while (bOpen && !bStopping)
		{
			// Read one request: headers up to a blank line, then Content-Length bytes of body.
			size_t HeaderEnd = Buffer.find("\r\n\r\n");
			while (HeaderEnd == std::string::npos)
			{
				const int Received = recv(Socket, Chunk, sizeof(Chunk), 0);
				if (Received <= 0)
				{
					bOpen = false;
					break;
				}
				Buffer.append(Chunk, static_cast<size_t>(Received));
				HeaderEnd = Buffer.find("\r\n\r\n");
			}
			if (!bOpen)
			{
				break;
			}

			const std::vector<std::string> Lines = Split(Buffer.substr(0, HeaderEnd), '\n');
			const std::vector<std::string> RequestLine = SplitWhitespace(Lines.empty() ? std::string() : Lines[0]);
			size_t ContentLength = 0;
			std::string Authorization;
			for (size_t Index = 1; Index < Lines.size(); ++Index)
			{
				const std::string Line = Trim(Lines[Index]);
				const size_t Colon = Line.find(':');
				if (Colon == std::string::npos)
				{
					continue;
				}
				const std::string Name = ToLowerAscii(Trim(Line.substr(0, Colon)));
				const std::string Value = Trim(Line.substr(Colon + 1));
				if (Name == "content-length")
				{
					ContentLength = static_cast<size_t>(ParseInt(Value));
				}
				else if (Name == "authorization")
				{
					Authorization = Value;
				}
			}
			while (Buffer.size() < HeaderEnd + 4 + ContentLength)
			{
				const int Received = recv(Socket, Chunk, sizeof(Chunk), 0);
				if (Received <= 0)
				{
					bOpen = false;
					break;
				}
				Buffer.append(Chunk, static_cast<size_t>(Received));
			}
			if (!bOpen || RequestLine.size() < 2)
			{
				break;
			}
			const std::string Body = Buffer.substr(HeaderEnd + 4, ContentLength);
			Buffer.erase(0, HeaderEnd + 4 + ContentLength);

			const FReply Reply = Handle(RequestLine[0], RequestLine[1], Authorization, Body);
			std::string Response = Format("HTTP/1.1 %d %s\r\n", Reply.Status, MockStatusText(Reply.Status));
			Response += "Content-Type: " + Reply.ContentType + "\r\n";
			Response += Format("Content-Length: %d\r\n", static_cast<int>(Reply.Body.size()));
			for (const std::pair<std::string, std::string>& Header : Reply.Headers)
			{
				Response += Header.first + ": " + Header.second + "\r\n";
			}
			Response += "\r\n" + Reply.Body;
			bOpen = MockSendAll(Socket, Response);
		}

		{
			std::lock_guard<std::mutex> Lock(Mutex);
			OpenSockets.erase(std::remove(OpenSockets.begin(), OpenSockets.end(), InSocket), OpenSockets.end());
		}
		closesocket(Socket);
	}

#else
	FMockLfsServer::FMockLfsServer() : ListenSocket(0) {}
	FMockLfsServer::~FMockLfsServer() {}
	bool FMockLfsServer::Start() { return false; }
	void FMockLfsServer::Stop() {}
	void FMockLfsServer::AcceptLoop() {}
	void FMockLfsServer::ServeConnection(uintptr_t) {}
#endif

	std::string FMockLfsServer::EndpointUrl() const
	{
		return Format("http://127.0.0.1:%d/info/lfs", Port);
	}

	void FMockLfsServer::AddForeignLock(const std::string& Path, const std::string& Owner)
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		Locks.push_back({ std::to_string(NextId++), Path, Owner });
	}

	void FMockLfsServer::StealLock(const std::string& Path, const std::string& Owner)
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		Locks.erase(std::remove_if(Locks.begin(), Locks.end(), [&Path](const FLock& Entry) { return Entry.Path == Path; }), Locks.end());
		Locks.push_back({ std::to_string(NextId++), Path, Owner });
	}

	std::string FMockLfsServer::GetLastRef() const
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		return LastRef;
	}

	int FMockLfsServer::LockCount() const
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		return static_cast<int>(Locks.size());
	}

	FMockLfsServer::FReply FMockLfsServer::Handle(const std::string& Verb, const std::string& Target, const std::string& Authorization, const std::string& BodyText)
	{
		++RequestCount;
		std::lock_guard<std::mutex> Guard(Mutex);
		if (BeforeNextLock && Verb == "POST" && EndsWith(Target, "/locks"))
		{
			std::exchange(BeforeNextLock, nullptr)();
		}

		auto JsonReply = [](int Status, const FGitJson& Object)
		{
			FReply Reply;
			Reply.Status = Status;
			Reply.Body = Object.Dump();
			return Reply;
		};

		// Path relative to /info/lfs, and the query.
		std::string Path = Target;
		std::string Query;
		const size_t QuestionMark = Path.find('?');
		if (QuestionMark != std::string::npos)
		{
			Query = Path.substr(QuestionMark + 1);
			Path = Path.substr(0, QuestionMark);
		}
		const std::string Prefix = "/info/lfs";
		if (!StartsWith(Path, Prefix))
		{
			return JsonReply(404, MockMessage("unknown route " + Path));
		}
		Path = Path.substr(Prefix.size());
		const bool bPost = Verb == "POST";

		if (FailNextWith429 > 0)
		{
			--FailNextWith429;
			FReply Reply = JsonReply(429, MockMessage("slow down"));
			Reply.Headers.emplace_back("Retry-After", "0");
			return Reply;
		}

		{
			const bool bLock = bPost && Path == "/locks";
			const bool bUnlock = bPost && StartsWith(Path, "/locks/") && EndsWith(Path, "/unlock");
			const bool bFailLock = bLock && FailLocksAfter >= 0 && LocksSeen++ >= FailLocksAfter;
			const bool bFailUnlock = bUnlock && FailUnlocksAfter >= 0 && UnlocksSeen++ >= FailUnlocksAfter;
			if (bDown || bFailLock || bFailUnlock)
			{
				FReply Reply = JsonReply(503, MockMessage("unavailable"));
				Reply.Headers.emplace_back("Retry-After", "0");
				return Reply;
			}
		}

		if (bNoLockingApi)
		{
			return JsonReply(404, MockMessage("Not Found"));
		}

		if (!RequiredAuthorization.empty() && Authorization != RequiredAuthorization)
		{
			++UnauthorizedCount;
			if (bRedirectWhenUnauthorized)
			{
				FReply Reply;
				Reply.Status = 302;
				Reply.ContentType = "text/html";
				Reply.Body = "<html>sign in</html>";
				Reply.Headers.emplace_back("Location", "https://login.example.invalid/");
				return Reply;
			}
			return JsonReply(401, MockMessage("credentials needed"));
		}

		if (bReadOnlyAccess && bPost)
		{
			return JsonReply(403, MockMessage("write access needed"));
		}

		FGitJson Body;
		std::string ParseError;
		if (!BodyText.empty())
		{
			FGitJson::Parse(BodyText, Body, ParseError);
			const FGitJson* Ref = Body.Find("ref");
			LastRef = Ref ? Ref->GetString("name") : std::string();
		}

		auto LockJson = [](const FLock& Lock)
		{
			FGitJson Object = FGitJson::MakeObject();
			Object.Set("id", Lock.Id);
			Object.Set("path", Lock.Path);
			Object.Set("locked_at", "2026-12-21T00:00:00Z");
			FGitJson Owner = FGitJson::MakeObject();
			Owner.Set("name", Lock.Owner);
			Object.Set("owner", Owner);
			return Object;
		};
		auto Page = [this](int Limit, const std::string& Cursor, size_t& OutStart, size_t& OutEnd)
		{
			const int PageSize = std::max(1, std::min(Limit > 0 ? Limit : MaxPageSize, MaxPageSize));
			OutStart = Cursor.empty() ? 0 : static_cast<size_t>(ParseInt(Cursor));
			OutEnd = std::min(OutStart + static_cast<size_t>(PageSize), Locks.size());
			OutStart = std::min(OutStart, OutEnd);
		};

		// POST /locks: create
		if (bPost && Path == "/locks")
		{
			const std::string LockPath = Body.GetString("path");
			for (const FLock& Existing : Locks)
			{
				if (Existing.Path == LockPath)
				{
					FGitJson Object = FGitJson::MakeObject();
					Object.Set("lock", LockJson(Existing));
					Object.Set("message", "already created lock");
					return JsonReply(409, Object);
				}
			}
			Locks.push_back({ std::to_string(NextId++), LockPath, OurName });
			FGitJson Object = FGitJson::MakeObject();
			Object.Set("lock", LockJson(Locks.back()));
			return JsonReply(201, Object);
		}

		// GET /locks: list
		if (Verb == "GET" && Path == "/locks")
		{
			bool bHasLimit = false, bHasCursor = false, bHasPath = false;
			const std::string Limit = MockQueryValue(Query, "limit", bHasLimit);
			const std::string Cursor = MockQueryValue(Query, "cursor", bHasCursor);
			const std::string PathFilter = MockQueryValue(Query, "path", bHasPath);
			FGitJson Values = FGitJson::MakeArray();
			FGitJson Object = FGitJson::MakeObject();
			if (bHasPath)
			{
				for (const FLock& Lock : Locks)
				{
					if (Lock.Path == PathFilter)
					{
						Values.Add(LockJson(Lock));
					}
				}
			}
			else
			{
				size_t Start = 0, End = 0;
				Page(bHasLimit ? static_cast<int>(ParseInt(Limit)) : 0, Cursor, Start, End);
				for (size_t Index = Start; Index < End; ++Index)
				{
					Values.Add(LockJson(Locks[Index]));
				}
				if (End < Locks.size())
				{
					Object.Set("next_cursor", std::to_string(End));
				}
			}
			Object.Set("locks", Values);
			return JsonReply(200, Object);
		}

		// POST /locks/verify
		if (bPost && Path == "/locks/verify")
		{
			const FGitJson* LimitValue = Body.Find("limit");
			const int Limit = LimitValue ? static_cast<int>(LimitValue->AsNumber()) : 0;
			size_t Start = 0, End = 0;
			Page(Limit, Body.GetString("cursor"), Start, End);
			FGitJson Ours = FGitJson::MakeArray();
			FGitJson Theirs = FGitJson::MakeArray();
			for (size_t Index = Start; Index < End; ++Index)
			{
				(Locks[Index].Owner == OurName ? Ours : Theirs).Add(LockJson(Locks[Index]));
			}
			FGitJson Object = FGitJson::MakeObject();
			Object.Set("ours", Ours);
			Object.Set("theirs", Theirs);
			if (End < Locks.size())
			{
				Object.Set("next_cursor", std::to_string(End));
			}
			return JsonReply(200, Object);
		}

		// POST /locks/:id/unlock
		if (bPost && StartsWith(Path, "/locks/") && EndsWith(Path, "/unlock"))
		{
			const std::string Id = MockUrlDecode(Path.substr(7, Path.size() - 7 - 7));
			const bool bForce = Body.GetBool("force");
			for (size_t Index = 0; Index < Locks.size(); ++Index)
			{
				if (Locks[Index].Id == Id)
				{
					if (Locks[Index].Owner != OurName && !bForce)
					{
						return JsonReply(403, MockMessage("not your lock"));
					}
					FGitJson Object = FGitJson::MakeObject();
					Object.Set("lock", LockJson(Locks[Index]));
					Locks.erase(Locks.begin() + static_cast<std::ptrdiff_t>(Index));
					return JsonReply(200, Object);
				}
			}
			return JsonReply(404, MockMessage("lock not found"));
		}

		return JsonReply(404, MockMessage("unknown route " + Path));
	}

	// -----------------------------------------------------------------------------------------------------
	// FFakeCredentialProvider

	bool FFakeCredentialProvider::Fill(const std::string& Url, FGitCredential& OutCredential, std::string& /*OutError*/)
	{
		++FillCount;
		LastFillUrl = Url;
		OutCredential = FGitCredential::ForUrl(Url, false);
		OutCredential.Username = Username;
		OutCredential.Password = Password;
		return true;
	}
}
