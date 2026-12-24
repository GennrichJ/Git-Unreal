#pragma once

// Helpers for GitUnreal's tests: throwaway repositories, a mock of the Git LFS locking API and fake
// credentials. Used by the core tests (Tests/Core, CMake) and the editor's automation tests. Plain C++, like the
// core. It's in this folder because releases leave Tests folders out.

#include "GitUnrealCommon.h"
#include "GitUnrealCredentials.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class FGitRepository;

namespace GitUnrealTests
{
	/** git found on this machine (empty if none). */
	std::string FindGitForTests();

	/**
	 * Name of the environment variable that allows tests to create commits (value "1"). Only the commit test
	 * scripts (and CI on its throwaway runners) set it. Without it the commit tests skip.
	 */
	inline constexpr const char* CommitTestsEnvVar = "GITUNREAL_TEST_COMMITS";

	/** True when the run was started with commits allowed (see CommitTestsEnvVar). */
	bool AreCommitTestsAllowed();

	/**
	 * Folder that holds every throwaway repository, with a trailing '/'. History is only ever written to
	 * repositories under it. Default: $GITUNREAL_TEST_ROOT, else <system temp>/GitUnrealTests. The editor
	 * tests set <project>/Saved/GitUnrealTests.
	 */
	std::string GetTestsRoot();
	void SetTestsRoot(const std::string& Folder);

	/** A bare repository under the tests root, standing in for the server. Deleted when this goes out of scope. */
	struct FTempBareRepo
	{
		FTempBareRepo();
		~FTempBareRepo();
		FTempBareRepo(const FTempBareRepo&) = delete;
		FTempBareRepo& operator=(const FTempBareRepo&) = delete;
		bool IsValid() const { return bValid; }

		std::string Root;
		std::string Error;
		bool bValid = false;
	};

	/**
	 * A throwaway repository under the tests root, deleted when this goes out of scope.
	 * Git() refuses `commit` and `push`. Only Commit() and PushToOrigin() write history, and only when
	 * AreCommitTestsAllowed().
	 */
	struct FTempRepo
	{
		FTempRepo();
		/** A clone of Origin (for "a teammate's copy"). Only allowed in commit runs. */
		explicit FTempRepo(const FTempBareRepo& Origin, bool bNoCheckout = false);
		~FTempRepo();
		FTempRepo(const FTempRepo&) = delete;
		FTempRepo& operator=(const FTempRepo&) = delete;

		/** Adds Origin as the remote "origin". */
		bool AddOrigin(const FTempBareRepo& Origin);

		/** Pushes HEAD to origin/main and sets it as upstream. Same conditions as Commit. */
		bool PushToOrigin();

		/** False if git is missing or `git init` failed (Error says why). */
		bool IsValid() const { return Repository != nullptr; }

		/** Writes a file (creating folders). Path is repository-relative. */
		void WriteFile(const std::string& RelativePath, const std::string& Contents) const;

		/** Reads a file (empty if missing). Path is repository-relative. */
		std::string ReadFile(const std::string& RelativePath) const;

		/** Runs git in the repository and returns whether it succeeded. Refuses `commit` and `push`. */
		bool Git(const std::vector<std::string>& Arguments) const;

		/**
		 * Stages everything (git add -A) and commits it. Refuses, and sets Error, unless commits are
		 * allowed, the repository is under the tests root and every remote is too.
		 */
		bool Commit(const std::string& Message);

		/**
		 * Keeps git from running git-lfs here: pointer files stay as they are, and nothing else sets read-only
		 * flags or refuses a push of missing content. Redirecting the hooks alone isn't enough, because git-lfs
		 * installs its hooks wherever core.hooksPath points as soon as git runs its filter.
		 */
		void DisableLfs() const;

		/** The checks Commit and PushToOrigin make before writing history. */
		bool CheckHistoryWriteAllowed();

		std::string Root;
		std::string Error;
		std::shared_ptr<FGitRepository> Repository;
	};

	/**
	 * Mock of the Git LFS locking API on http://127.0.0.1:<port>/info/lfs, served from its own threads.
	 * Set the options before requests are in flight.
	 */
	class FMockLfsServer
	{
	public:
		/** The user name the server considers "us". Locks it creates are owned by this name. */
		static constexpr const char* OurName = "tester";

		FMockLfsServer();
		~FMockLfsServer();
		FMockLfsServer(const FMockLfsServer&) = delete;
		FMockLfsServer& operator=(const FMockLfsServer&) = delete;

		bool Start();
		void Stop();
		std::string EndpointUrl() const;

		/** Adds a lock held by someone else. */
		void AddForeignLock(const std::string& Path, const std::string& Owner);

		/** Someone releases whatever lock Path has, by force, and takes it. */
		void StealLock(const std::string& Path, const std::string& Owner);

		/** When set, every request must carry this Authorization header; others get 401. */
		std::string RequiredAuthorization;

		/** Answer unauthenticated requests with a 302 to a sign-in page instead of 401, like Azure DevOps. */
		bool bRedirectWhenUnauthorized = false;

		/** The next N requests get 429 with Retry-After: 0. */
		std::atomic<int> FailNextWith429{ 0 };

		/** Every request gets 503 (the server is down or unreachable). */
		std::atomic<bool> bDown{ false };

		/** Every request gets 404, like a server without the locking API. */
		std::atomic<bool> bNoLockingApi{ false };

		/** Every POST gets 403, as with read-only access. */
		std::atomic<bool> bReadOnlyAccess{ false };

		/** After this many lock (or unlock) requests, every further one gets 503. Negative: never. */
		std::atomic<int> FailLocksAfter{ -1 };
		std::atomic<int> FailUnlocksAfter{ -1 };

		/** Called once, before the next lock request is answered: something a teammate does just before our lock. */
		std::function<void()> BeforeNextLock;

		/** The ref the last request to lock, unlock or verify carried. */
		std::string GetLastRef() const;

		/** Page size the server uses for list and verify (ignores the client's limit if smaller). */
		int MaxPageSize = 1000;

		/** Counters. */
		std::atomic<int> RequestCount{ 0 };
		std::atomic<int> UnauthorizedCount{ 0 };
		int LockCount() const;

	private:
		struct FLock
		{
			std::string Id;
			std::string Path;
			std::string Owner;
		};

		struct FReply
		{
			int Status = 200;
			std::string ContentType = "application/vnd.git-lfs+json";
			std::string Body;
			std::vector<std::pair<std::string, std::string>> Headers;
		};

		void AcceptLoop();
		void ServeConnection(uintptr_t Socket);
		FReply Handle(const std::string& Verb, const std::string& Target, const std::string& Authorization, const std::string& Body);

		uintptr_t ListenSocket;
		int Port = 0;
		std::thread AcceptThread;
		std::vector<std::thread> ConnectionThreads;
		std::vector<uintptr_t> OpenSockets;
		std::atomic<bool> bStopping{ false };

		mutable std::mutex Mutex;
		std::vector<FLock> Locks; // in creation order, for stable paging
		int NextId = 1;
		std::string LastRef;
		int LocksSeen = 0;
		int UnlocksSeen = 0;
	};

	/** Credential provider for tests: hands out fixed credentials and counts calls. */
	class FFakeCredentialProvider : public IGitCredentialProvider
	{
	public:
		std::string Username = "tester";
		std::string Password = "secret";
		std::atomic<int> FillCount{ 0 };
		std::atomic<int> ApproveCount{ 0 };
		std::atomic<int> RejectCount{ 0 };

		/** The URL the last Fill was asked about. */
		std::string LastFillUrl;

		bool Fill(const std::string& Url, FGitCredential& OutCredential, std::string& OutError) override;
		void Approve(const FGitCredential&) override { ++ApproveCount; }
		void Reject(const FGitCredential&) override { ++RejectCount; }
	};
}
