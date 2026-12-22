#pragma once

#include "GitUnrealCommon.h"
#include "GitUnrealCredentials.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

class IGitHttpTransport;
class FGitRepository;

/** One lock as the Git LFS locking API reports it. */
struct FGitLfsLock
{
	std::string Id;
	/** Repository-relative path with '/' separators, as the client that created the lock sent it. */
	std::string Path;
	std::string OwnerName;
	std::string LockedAt;
};

enum class EGitLfsLockOutcome : uint8_t
{
	/** The lock was created (CreateLocks) or released (UnlockByIds). */
	Succeeded,
	/** CreateLocks: the path is already locked. Lock holds the existing lock; its owner may be us. */
	AlreadyLocked,
	/** UnlockByIds: no lock with that id exists any more. Nothing is held, so callers can treat it as unlocked. */
	NotFound,
	/** The server refused (403): for example unlocking someone else's lock without force. */
	Forbidden,
	/** Authentication failed after asking for credentials. */
	Unauthorized,
	/** Any other failure: network, timeout, unexpected status. The lock state is unknown. */
	Failed,
};

struct FGitLfsLockResult
{
	/** CreateLocks: the path asked for. UnlockByIds: the path from the server's reply, if it gave one. */
	std::string Path;
	/** UnlockByIds: the id asked for. CreateLocks: the new lock's id on success. */
	std::string Id;
	EGitLfsLockOutcome Outcome = EGitLfsLockOutcome::Failed;
	/** The lock the server returned: the new lock, the released lock, or the conflicting lock. */
	FGitLfsLock Lock;
	/** HTTP status, 0 if no response arrived. */
	int HttpStatus = 0;
	/** Server or transport message, for logs and the user. */
	std::string Message;

	bool Succeeded() const { return Outcome == EGitLfsLockOutcome::Succeeded; }
};

struct FGitLfsLockClientSettings
{
	/** The LFS endpoint, for example https://host/org/repo.git/info/lfs (see FGitRepository::GetLfsEndpoint). */
	std::string EndpointUrl;

	/** Set when the endpoint came from an SSH URL: where to ask for access (see CreateGitCredentialProvider). */
	FGitLfsSshEndpoint Ssh;

	/** Ref sent with requests at first, for example refs/heads/main (see FGitRepository::GetLockRefName and SetRefName). May be empty. */
	std::string RefName;

	/** Requests in flight at once. Measured against Azure DevOps: no throttling up to 64. */
	int MaxConcurrentRequests = 32;

	/** Retries for 429, 5xx and connection failures, with backoff (Retry-After when the server sends it). */
	int MaxRetries = 5;

	double RequestTimeoutSeconds = 60.0;

	/** Page size for listing and verifying locks. */
	int PageSize = 100;

	/**
	 * Send credentials from the first request. When false (default), requests start without
	 * credentials and ask for them on the first 401, as git-lfs does.
	 */
	bool bAuthenticateFirst = false;

	/**
	 * Settings for a repository, resolved the way git-lfs resolves them: the LFS endpoint, the ref to send,
	 * and bAuthenticateFirst for an SSH endpoint, or when git-lfs has recorded `lfs.<endpoint>.access =
	 * basic` (it records that after its first 401). Returns false and sets OutError if the endpoint can't be found.
	 */
	static GITUNREALCORE_API bool FromRepository(const FGitRepository& Repository, FGitLfsLockClientSettings& OutSettings, std::string& OutError);
};

/** Counters from the last batch, for logs and benchmarks. */
struct FGitLfsLockClientStats
{
	int Requests = 0;
	int Retries = 0;
	int MaxInFlight = 0;
	double Seconds = 0.0;
};

/**
 * Client for the Git LFS File Locking API
 * (https://github.com/git-lfs/git-lfs/blob/main/docs/api/locking.md).
 *
 * Unlike `git lfs lock/unlock`, it keeps many requests in flight and unlocks by id, so it needs one
 * request per file instead of two. All calls block until done, so call them off any UI thread.
 * Thread-safe: one client can serve several threads.
 */
class GITUNREALCORE_API FGitLfsLockClient
{
public:
	/**
	 * InCredentials may be null (no authentication). InTransport defaults to the platform transport
	 * (see CreateDefaultGitHttpTransport). A user name in the endpoint URL is passed to the credential
	 * helper and removed from the URL that requests go to, as git-lfs does.
	 */
	FGitLfsLockClient(const FGitLfsLockClientSettings& InSettings, std::shared_ptr<IGitCredentialProvider> InCredentials, std::shared_ptr<IGitHttpTransport> InTransport = nullptr);
	~FGitLfsLockClient();
	FGitLfsLockClient(const FGitLfsLockClient&) = delete;
	FGitLfsLockClient& operator=(const FGitLfsLockClient&) = delete;

	/** Creates one lock per path. Returns one result per path, in the same order. */
	std::vector<FGitLfsLockResult> CreateLocks(const std::vector<std::string>& RelativePaths);

	/** Releases locks by id. Returns one result per id, in the same order. bForce releases other users' locks. */
	std::vector<FGitLfsLockResult> UnlockByIds(const std::vector<std::string>& LockIds, bool bForce = false);

	/** Lists every lock (all pages), optionally only the one on PathFilter. */
	bool ListLocks(std::vector<FGitLfsLock>& OutLocks, std::string& OutError, const std::string& PathFilter = std::string());

	/**
	 * Lists every lock, split into ours and theirs by the server (POST /locks/verify). This is how we
	 * learn which locks belong to the current user without comparing display names. With read-only access the
	 * server refuses that request, so the locks are listed instead, and all count as theirs.
	 */
	bool VerifyLocks(std::vector<FGitLfsLock>& OutOurs, std::vector<FGitLfsLock>& OutTheirs, std::string& OutError);

	/** The ref to send from now on: the branch can change while the client lives. */
	void SetRefName(const std::string& InRefName);

	FGitLfsLockClientStats GetLastStats() const;

	const FGitLfsLockClientSettings& GetSettings() const { return Settings; }

	/** Percent-encodes everything but unreserved characters (RFC 3986), for query values and path segments. */
	static std::string UrlEncode(const std::string& Text);

private:
	struct FRequestSpec
	{
		std::string Verb;
		std::string UrlSuffix;
		std::string Body;
	};

	struct FResponse
	{
		int Status = 0;
		std::string Body;
		std::string Error;
	};

	class FWorkerPool;

	/** The error for a failed request, for the user. Action names what was tried ("locking"). */
	std::string DescribeFailure(const char* Action, const FResponse& Response) const;

	/**
	 * Before a batch: drops access that has expired, and signs in when bAuthenticateFirst is set. With bWrite,
	 * read-only access is asked for again, in case the user has been given more since. False, with OutError,
	 * when there are no credentials to get.
	 */
	bool PrepareCredential(bool bWrite, std::string& OutError);
	bool HasReadOnlyAccess() const;
	std::string GetRefName() const;

	/** ExecuteBatch for requests that change locks: refused without sending anything when access is read-only. */
	std::vector<FResponse> ExecuteWriteBatch(const std::vector<FRequestSpec>& Requests);

	/**
	 * Runs requests with up to MaxConcurrentRequests in flight, retrying and authenticating as needed.
	 * bPrepared: the caller has just called PrepareCredential.
	 */
	std::vector<FResponse> ExecuteBatch(const std::vector<FRequestSpec>& Requests, bool bPrepared = false);

	FGitLfsLockClientSettings Settings;
	/** The endpoint as configured, user name included: what the credential helper is asked about. */
	std::string CredentialUrl;
	std::shared_ptr<IGitCredentialProvider> Credentials;
	std::shared_ptr<IGitHttpTransport> Transport;
	/** One thread per allowed request in flight; each runs a blocking Send. */
	std::unique_ptr<FWorkerPool> Pool;

	/** Guards the ref, credential state and stats below. */
	mutable std::mutex Mutex;
	std::string RefName;
	FGitCredential Credential;
	bool bHaveCredential = false;
	bool bCredentialApproved = false;
	/** Bumped each time the credential changes, so a 401 on an old credential just retries with the new one. */
	int CredentialGeneration = 0;
	FGitLfsLockClientStats LastStats;

	/** Serializes credential prompts, so a burst of 401s asks the user once. */
	std::mutex CredentialFillMutex;
};
