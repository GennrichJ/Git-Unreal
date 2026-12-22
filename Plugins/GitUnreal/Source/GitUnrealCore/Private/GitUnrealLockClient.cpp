#include "GitUnrealLockClient.h"

#include "GitUnrealHttp.h"
#include "GitUnrealJson.h"
#include "GitUnrealRepository.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <set>
#include <thread>

using namespace GitUnreal;

/** Fixed threads running queued jobs. */
class FGitLfsLockClient::FWorkerPool
{
public:
	explicit FWorkerPool(int ThreadCount)
	{
		for (int Index = 0; Index < ThreadCount; ++Index)
		{
			Threads.emplace_back([this]() { Run(); });
		}
	}

	~FWorkerPool()
	{
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			bStopping = true;
		}
		Wake.notify_all();
		for (std::thread& Thread : Threads)
		{
			Thread.join();
		}
	}

	void Add(std::function<void()> Job)
	{
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			Jobs.push_back(std::move(Job));
		}
		Wake.notify_one();
	}

private:
	void Run()
	{
		for (;;)
		{
			std::function<void()> Job;
			{
				std::unique_lock<std::mutex> Lock(Mutex);
				Wake.wait(Lock, [this]() { return bStopping || !Jobs.empty(); });
				if (Jobs.empty())
				{
					return; // stopping, and nothing left to do
				}
				Job = std::move(Jobs.front());
				Jobs.pop_front();
			}
			Job();
		}
	}

	std::vector<std::thread> Threads;
	std::deque<std::function<void()>> Jobs;
	std::mutex Mutex;
	std::condition_variable Wake;
	bool bStopping = false;
};

namespace
{
	const char* LfsContentType = "application/vnd.git-lfs+json";

	FGitJson LockClientMakeRef(const std::string& RefName)
	{
		FGitJson Ref = FGitJson::MakeObject();
		Ref.Set("name", RefName);
		return Ref;
	}

	FGitJson LockClientParseBody(const std::string& Text)
	{
		FGitJson Value;
		std::string Error;
		if (!Text.empty())
		{
			FGitJson::Parse(Text, Value, Error);
		}
		return Value;
	}

	bool LockClientParseLock(const FGitJson* Object, FGitLfsLock& Out)
	{
		if (!Object || !Object->IsObject())
		{
			return false;
		}
		Out.Id = Object->GetString("id");
		if (Out.Id.empty())
		{
			return false;
		}
		Out.Path = Object->GetString("path");
		Out.LockedAt = Object->GetString("locked_at");
		if (const FGitJson* Owner = Object->Find("owner"))
		{
			Out.OwnerName = Owner->GetString("name");
		}
		return true;
	}

	bool LockClientParseLockArray(const FGitJson& Object, const char* Field, std::vector<FGitLfsLock>& Out)
	{
		const FGitJson* Values = Object.Find(Field);
		if (!Values || !Values->IsArray())
		{
			return false;
		}
		for (const FGitJson& Value : Values->AsArray())
		{
			FGitLfsLock Lock;
			if (LockClientParseLock(&Value, Lock))
			{
				Out.push_back(std::move(Lock));
			}
		}
		return true;
	}

	std::string LockClientMessageFrom(const std::string& Body)
	{
		const FGitJson Object = LockClientParseBody(Body);
		const std::string Message = Object.GetString("message");
		return Message.empty() ? Body.substr(0, 300) : Message;
	}

	bool LockClientIsRetryable(int Status)
	{
		return Status == 0 || Status == 429 || (Status >= 500 && Status != 501); // 501: not supported, now or later
	}

	/** State shared between the batch loop and the worker threads. */
	struct FLockBatchState
	{
		struct FCompletion
		{
			size_t Index = 0;
			int Generation = 0;
			FGitHttpResponse Response;
		};

		std::mutex Mutex;
		std::condition_variable Wake;
		std::vector<FCompletion> Completions;

		void Complete(FCompletion&& Completion)
		{
			{
				std::lock_guard<std::mutex> Lock(Mutex);
				Completions.push_back(std::move(Completion));
			}
			Wake.notify_one();
		}
	};

	/** "https://user@host/path" -> "https://host/path". The user name is only for the credential helper. */
	std::string LockClientStripUserInfo(const std::string& Url)
	{
		const size_t SchemeEnd = Url.find("://");
		if (SchemeEnd == std::string::npos)
		{
			return Url;
		}
		const size_t AuthorityStart = SchemeEnd + 3;
		size_t AuthorityEnd = Url.find('/', AuthorityStart);
		if (AuthorityEnd == std::string::npos)
		{
			AuthorityEnd = Url.size();
		}
		const size_t At = Url.rfind('@', AuthorityEnd);
		if (At == std::string::npos || At < AuthorityStart)
		{
			return Url;
		}
		return Url.substr(0, AuthorityStart) + Url.substr(At + 1);
	}

	/** Answers a whole batch without sending it. */
	template<typename ResponseType>
	std::vector<ResponseType> LockClientRefuseAll(std::vector<ResponseType> Responses, int Status, const std::string& Reason)
	{
		for (ResponseType& Response : Responses)
		{
			Response.Status = Status;
			Response.Body = Reason;
			Response.Error = Reason;
		}
		return Responses;
	}

	/** The base requests are built on: no trailing '/', no user name. */
	std::string LockClientNormalizeEndpoint(std::string Url)
	{
		while (EndsWith(Url, "/"))
		{
			Url.pop_back();
		}
		return LockClientStripUserInfo(Url);
	}
}

std::string FGitLfsLockClient::UrlEncode(const std::string& Text)
{
	std::string Out;
	for (unsigned char C : Text)
	{
		const bool bUnreserved = (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '-' || C == '_' || C == '.' || C == '~';
		if (bUnreserved)
		{
			Out.push_back(static_cast<char>(C));
		}
		else
		{
			Out += Format("%%%02X", static_cast<unsigned>(C));
		}
	}
	return Out;
}

bool FGitLfsLockClientSettings::FromRepository(const FGitRepository& Repository, FGitLfsLockClientSettings& OutSettings, std::string& OutError)
{
	if (!Repository.GetLfsEndpoint(OutSettings.EndpointUrl, OutError, &OutSettings.Ssh))
	{
		return false;
	}
	OutSettings.RefName = Repository.GetLockRefName();
	std::string Access;
	OutSettings.bAuthenticateFirst = OutSettings.Ssh.IsSet()
		|| (Repository.GetConfigUrlMatch("lfs.access", OutSettings.EndpointUrl, Access) && EqualsIgnoreCaseAscii(Access, "basic"));
	return true;
}

FGitLfsLockClient::FGitLfsLockClient(const FGitLfsLockClientSettings& InSettings, std::shared_ptr<IGitCredentialProvider> InCredentials, std::shared_ptr<IGitHttpTransport> InTransport)
	: Settings(InSettings)
	, Credentials(std::move(InCredentials))
	, Transport(InTransport ? std::move(InTransport) : CreateDefaultGitHttpTransport())
{
	while (EndsWith(Settings.EndpointUrl, "/"))
	{
		Settings.EndpointUrl.pop_back();
	}
	CredentialUrl = Settings.EndpointUrl;
	Settings.EndpointUrl = LockClientStripUserInfo(Settings.EndpointUrl);
	Settings.MaxConcurrentRequests = std::min(std::max(Settings.MaxConcurrentRequests, 1), 128);
	Settings.PageSize = std::min(std::max(Settings.PageSize, 1), 1000);
	RefName = Settings.RefName;
	Pool = std::make_unique<FWorkerPool>(Settings.MaxConcurrentRequests);
}

FGitLfsLockClient::~FGitLfsLockClient() = default;

void FGitLfsLockClient::SetRefName(const std::string& InRefName)
{
	std::lock_guard<std::mutex> Lock(Mutex);
	RefName = InRefName;
}

std::string FGitLfsLockClient::GetRefName() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	return RefName;
}

FGitLfsLockClientStats FGitLfsLockClient::GetLastStats() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	return LastStats;
}

std::string FGitLfsLockClient::DescribeFailure(const char* Action, const FResponse& Response) const
{
	if (Response.Status == 0)
	{
		return Response.Error;
	}
	if (Response.Status == 401 && !Response.Error.empty())
	{
		return std::string(Action) + " failed: " + Response.Error;
	}
	if (Response.Status == 404 || Response.Status == 501)
	{
		// Some servers also answer 404 to hide a repository the user can't see, so say both.
		return Format("the server has no Git LFS file locking for %s, or your account can't access it (HTTP %d)", Settings.EndpointUrl.c_str(), Response.Status);
	}
	return Format("%s failed: HTTP %d: ", Action, Response.Status) + LockClientMessageFrom(Response.Body);
}

bool FGitLfsLockClient::HasReadOnlyAccess() const
{
	std::lock_guard<std::mutex> Lock(Mutex);
	return bHaveCredential && Credential.bReadOnly;
}

bool FGitLfsLockClient::PrepareCredential(bool bWrite, std::string& OutError)
{
	std::lock_guard<std::mutex> FillLock(CredentialFillMutex);
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		// Access from an SSH server runs out. Renew it a little early, rather than have the whole batch refused.
		const bool bExpired = Credential.ExpiresAt > 0.0 && NowSeconds() > Credential.ExpiresAt - 10.0;
		if (bHaveCredential && (bExpired || (bWrite && Credential.bReadOnly)))
		{
			bHaveCredential = false;
			++CredentialGeneration;
		}
		if (bHaveCredential || !Settings.bAuthenticateFirst || !Credentials)
		{
			return true;
		}
	}
	FGitCredential NewCredential;
	if (!Credentials->Fill(CredentialUrl, NewCredential, OutError))
	{
		return false;
	}
	std::lock_guard<std::mutex> Lock(Mutex);
	Credential = NewCredential;
	bHaveCredential = true;
	bCredentialApproved = false;
	++CredentialGeneration;
	return true;
}

std::vector<FGitLfsLockClient::FResponse> FGitLfsLockClient::ExecuteBatch(const std::vector<FRequestSpec>& Requests, bool bPrepared)
{
	const size_t Count = Requests.size();
	std::vector<FResponse> Responses(Count);
	if (Count == 0)
	{
		return Responses;
	}

	// This server needs a sign-in. If there is none to be had, say why, rather than ask it anyway (which would
	// also prompt the user a second time).
	std::string CredentialError;
	if (!bPrepared && !PrepareCredential(false, CredentialError))
	{
		return LockClientRefuseAll(Responses, 401, CredentialError);
	}

	const std::shared_ptr<FLockBatchState> State = std::make_shared<FLockBatchState>();
	std::vector<size_t> Ready;
	Ready.reserve(Count);
	for (size_t Index = Count; Index-- > 0;)
	{
		Ready.push_back(Index); // popped from the back, so requests go out in order
	}
	std::vector<std::pair<double, size_t>> Delayed; // (time it may be sent again, index)
	std::vector<int> Attempts(Count, 0);
	int InFlight = 0;
	size_t Done = 0;
	// Once credentials fail in this batch, every later 401 fails at once: no more prompts or retries.
	bool bAuthFailed = false;
	std::string AuthFailure;
	FGitLfsLockClientStats Stats;
	const double StartTime = NowSeconds();

	auto Launch = [this, &Requests, &State, &Stats, &InFlight](size_t Index)
	{
		std::vector<std::pair<std::string, std::string>> AuthHeaders;
		std::string Endpoint = Settings.EndpointUrl;
		int Generation = 0;
		{
			std::lock_guard<std::mutex> Lock(Mutex);
			if (bHaveCredential)
			{
				AuthHeaders = Credential.GetRequestHeaders();
				if (!Credential.EndpointUrl.empty())
				{
					Endpoint = LockClientNormalizeEndpoint(Credential.EndpointUrl);
				}
			}
			Generation = CredentialGeneration;
		}

		const FRequestSpec& Spec = Requests[Index];
		FGitHttpRequest Request;
		Request.Verb = Spec.Verb;
		Request.Url = Endpoint + Spec.UrlSuffix;
		Request.TimeoutSeconds = Settings.RequestTimeoutSeconds;
		Request.Headers.emplace_back("Accept", LfsContentType);
		Request.Headers.emplace_back("User-Agent", "GitUnreal/1.0");
		if (!Spec.Body.empty())
		{
			Request.Headers.emplace_back("Content-Type", LfsContentType);
			Request.Body = Spec.Body;
		}
		Request.Headers.insert(Request.Headers.end(), AuthHeaders.begin(), AuthHeaders.end());

		++InFlight;
		++Stats.Requests;
		Stats.MaxInFlight = std::max(Stats.MaxInFlight, InFlight);
		std::shared_ptr<IGitHttpTransport> SendTransport = Transport;
		std::shared_ptr<FLockBatchState> SendState = State;
		Pool->Add([SendTransport, SendState, Request, Index, Generation]()
		{
			FLockBatchState::FCompletion Completion;
			Completion.Index = Index;
			Completion.Generation = Generation;
			Completion.Response = SendTransport->Send(Request);
			SendState->Complete(std::move(Completion));
		});
	};

	while (Done < Count)
	{
		const double Now = NowSeconds();

		// Requests whose backoff has passed are ready again.
		for (size_t Index = Delayed.size(); Index-- > 0;)
		{
			if (Delayed[Index].first <= Now)
			{
				Ready.push_back(Delayed[Index].second);
				Delayed[Index] = Delayed.back();
				Delayed.pop_back();
			}
		}

		while (InFlight < Settings.MaxConcurrentRequests && !Ready.empty())
		{
			const size_t Index = Ready.back();
			Ready.pop_back();
			Launch(Index);
		}

		std::vector<FLockBatchState::FCompletion> Completions;
		{
			std::unique_lock<std::mutex> Lock(State->Mutex);
			if (State->Completions.empty())
			{
				double WaitSeconds = 0.05;
				for (const std::pair<double, size_t>& Entry : Delayed)
				{
					WaitSeconds = std::min(WaitSeconds, std::max(Entry.first - NowSeconds(), 0.001));
				}
				State->Wake.wait_for(Lock, std::chrono::microseconds(static_cast<long long>(WaitSeconds * 1e6)));
			}
			Completions.swap(State->Completions);
		}

		for (FLockBatchState::FCompletion& Completion : Completions)
		{
			--InFlight;
			const size_t Index = Completion.Index;
			FGitHttpResponse& Response = Completion.Response;
			++Attempts[Index];
			Log(ELogLevel::Verbose, Format("%s %s -> %d (attempt %d, credential generation %d)%s%s",
				Requests[Index].Verb.c_str(), Requests[Index].UrlSuffix.c_str(), Response.Status, Attempts[Index], Completion.Generation,
				Response.Error.empty() ? "" : ": ", Response.Error.c_str()));

			// An LFS API that wants a sign-in may answer with a redirect to a web login page (Azure DevOps
			// answers 302) or, through a transport that follows redirects, with that page itself.
			const bool bRedirect = Response.Status >= 300 && Response.Status < 400;
			const bool bNotJson = Response.Status >= 200 && Response.Status < 300 && !Response.Body.empty() && !Contains(ToLowerAscii(Response.ContentType), "json");
			if (bRedirect || bNotJson)
			{
				Response.Status = 401;
			}

			if (Response.Status == 401 && Credentials && bAuthFailed)
			{
				Responses[Index].Status = 401;
				Responses[Index].Body = Response.Body;
				Responses[Index].Error = AuthFailure;
				++Done;
				continue;
			}

			if (Response.Status == 401 && Credentials)
			{
				// Authentication needed. One prompt for the whole batch, even with many 401s in flight.
				std::lock_guard<std::mutex> FillLock(CredentialFillMutex);
				bool bRetry = false;
				std::string AuthError;
				{
					std::lock_guard<std::mutex> Lock(Mutex);
					bRetry = CredentialGeneration != Completion.Generation; // someone already refreshed it
				}
				if (!bRetry)
				{
					bool bHadCredential = false;
					bool bWasApproved = false;
					FGitCredential OldCredential;
					{
						std::lock_guard<std::mutex> Lock(Mutex);
						bHadCredential = bHaveCredential;
						bWasApproved = bCredentialApproved;
						OldCredential = Credential;
						bHaveCredential = false;
						bCredentialApproved = false;
						if (bHadCredential)
						{
							++CredentialGeneration;
						}
					}
					// SSH access that worked before has run out: get new access. If it never worked, the
					// provider is told, and gives the credential helper's answer next.
					if (bHadCredential && !(OldCredential.bFromSsh && bWasApproved))
					{
						Credentials->Reject(OldCredential);
					}
					if (bHadCredential && !OldCredential.bFromSsh)
					{
						// The credential we sent was rejected: stop. Prompting again in a loop would hang
						// the editor on a bad password.
						AuthError = "authentication failed: the server rejected the stored credentials";
					}
					else
					{
						FGitCredential NewCredential;
						if (Credentials->Fill(CredentialUrl, NewCredential, AuthError))
						{
							std::lock_guard<std::mutex> Lock(Mutex);
							Credential = NewCredential;
							bHaveCredential = true;
							bCredentialApproved = false;
							++CredentialGeneration;
							bRetry = true;
						}
					}
				}
				if (bRetry && Attempts[Index] <= Settings.MaxRetries + 1)
				{
					Ready.push_back(Index);
					continue;
				}
				bAuthFailed = true;
				AuthFailure = AuthError.empty() ? "authentication required" : AuthError;
				Responses[Index].Status = 401;
				Responses[Index].Body = Response.Body;
				Responses[Index].Error = AuthFailure;
				++Done;
				continue;
			}

			if (LockClientIsRetryable(Response.Status) && Attempts[Index] <= Settings.MaxRetries)
			{
				const double Backoff = Response.RetryAfterSeconds > 0.0
					? std::min(Response.RetryAfterSeconds, 30.0)
					: std::min(0.25 * std::pow(2.0, Attempts[Index] - 1), 8.0);
				Delayed.emplace_back(NowSeconds() + Backoff, Index);
				++Stats.Retries;
				continue;
			}

			const int Status = Response.Status;
			Responses[Index].Status = Status;
			Responses[Index].Body = std::move(Response.Body);
			Responses[Index].Error = std::move(Response.Error);
			++Done;

			// The first answer that got past authentication tells the helper to keep the credential.
			if (Status >= 200 && Status < 500 && Status != 401 && Credentials)
			{
				FGitCredential ToApprove;
				bool bApprove = false;
				{
					std::lock_guard<std::mutex> Lock(Mutex);
					if (bHaveCredential && !bCredentialApproved && Completion.Generation == CredentialGeneration)
					{
						bCredentialApproved = true;
						bApprove = true;
						ToApprove = Credential;
					}
				}
				if (bApprove)
				{
					Credentials->Approve(ToApprove);
				}
			}
		}
	}

	Stats.Seconds = NowSeconds() - StartTime;
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		LastStats = Stats;
	}
	return Responses;
}

std::vector<FGitLfsLockClient::FResponse> FGitLfsLockClient::ExecuteWriteBatch(const std::vector<FRequestSpec>& Requests)
{
	std::vector<FResponse> Responses(Requests.size());
	std::string Error;
	if (!Requests.empty() && !PrepareCredential(true, Error))
	{
		return LockClientRefuseAll(Responses, 401, Error);
	}
	if (!Requests.empty() && HasReadOnlyAccess())
	{
		return LockClientRefuseAll(Responses, 403, "your account has read-only access to this repository");
	}
	return ExecuteBatch(Requests, /*bPrepared*/ true);
}

std::vector<FGitLfsLockResult> FGitLfsLockClient::CreateLocks(const std::vector<std::string>& RelativePaths)
{
	const std::string Ref = GetRefName();
	std::vector<FRequestSpec> Requests;
	Requests.reserve(RelativePaths.size());
	for (const std::string& Path : RelativePaths)
	{
		FGitJson Body = FGitJson::MakeObject();
		Body.Set("path", Path);
		if (!Ref.empty())
		{
			Body.Set("ref", LockClientMakeRef(Ref));
		}
		Requests.push_back({ "POST", "/locks", Body.Dump() });
	}

	const std::vector<FResponse> Responses = ExecuteWriteBatch(Requests);
	std::vector<FGitLfsLockResult> Results(RelativePaths.size());
	for (size_t Index = 0; Index < RelativePaths.size(); ++Index)
	{
		const FResponse& Response = Responses[Index];
		FGitLfsLockResult& Result = Results[Index];
		Result.Path = RelativePaths[Index];
		Result.HttpStatus = Response.Status;

		const FGitJson Json = LockClientParseBody(Response.Body);
		const bool bHasLock = LockClientParseLock(Json.Find("lock"), Result.Lock);

		if (Response.Status == 201 && bHasLock)
		{
			Result.Outcome = EGitLfsLockOutcome::Succeeded;
			Result.Id = Result.Lock.Id;
		}
		else if (Response.Status == 409)
		{
			Result.Outcome = EGitLfsLockOutcome::AlreadyLocked;
			Result.Id = Result.Lock.Id;
			Result.Message = LockClientMessageFrom(Response.Body);
		}
		else if (Response.Status == 403)
		{
			Result.Outcome = EGitLfsLockOutcome::Forbidden;
			Result.Message = LockClientMessageFrom(Response.Body);
		}
		else if (Response.Status == 401)
		{
			Result.Outcome = EGitLfsLockOutcome::Unauthorized;
			Result.Message = Response.Error;
		}
		else
		{
			Result.Outcome = EGitLfsLockOutcome::Failed;
			Result.Message = DescribeFailure("locking", Response);
		}
	}
	return Results;
}

std::vector<FGitLfsLockResult> FGitLfsLockClient::UnlockByIds(const std::vector<std::string>& LockIds, bool bForce)
{
	const std::string Ref = GetRefName();
	std::vector<FRequestSpec> Requests;
	Requests.reserve(LockIds.size());
	for (const std::string& Id : LockIds)
	{
		FGitJson Body = FGitJson::MakeObject();
		Body.Set("force", bForce);
		if (!Ref.empty())
		{
			Body.Set("ref", LockClientMakeRef(Ref));
		}
		Requests.push_back({ "POST", "/locks/" + UrlEncode(Id) + "/unlock", Body.Dump() });
	}

	const std::vector<FResponse> Responses = ExecuteWriteBatch(Requests);
	std::vector<FGitLfsLockResult> Results(LockIds.size());
	for (size_t Index = 0; Index < LockIds.size(); ++Index)
	{
		const FResponse& Response = Responses[Index];
		FGitLfsLockResult& Result = Results[Index];
		Result.Id = LockIds[Index];
		Result.HttpStatus = Response.Status;

		const FGitJson Json = LockClientParseBody(Response.Body);
		if (LockClientParseLock(Json.Find("lock"), Result.Lock))
		{
			Result.Path = Result.Lock.Path;
		}

		if (Response.Status == 200)
		{
			Result.Outcome = EGitLfsLockOutcome::Succeeded;
		}
		else if (Response.Status == 404)
		{
			Result.Outcome = EGitLfsLockOutcome::NotFound;
			Result.Message = LockClientMessageFrom(Response.Body);
		}
		else if (Response.Status == 403)
		{
			Result.Outcome = EGitLfsLockOutcome::Forbidden;
			Result.Message = LockClientMessageFrom(Response.Body);
		}
		else if (Response.Status == 401)
		{
			Result.Outcome = EGitLfsLockOutcome::Unauthorized;
			Result.Message = Response.Error;
		}
		else
		{
			Result.Outcome = EGitLfsLockOutcome::Failed;
			Result.Message = DescribeFailure("unlocking", Response);
		}
	}
	return Results;
}

bool FGitLfsLockClient::ListLocks(std::vector<FGitLfsLock>& OutLocks, std::string& OutError, const std::string& PathFilter)
{
	const std::string Ref = GetRefName();
	OutLocks.clear();
	std::string Cursor;
	std::set<std::string> SeenCursors;
	for (;;)
	{
		std::string Query = Format("/locks?limit=%d", Settings.PageSize);
		if (!Ref.empty())
		{
			Query += "&refspec=" + UrlEncode(Ref);
		}
		if (!PathFilter.empty())
		{
			Query += "&path=" + UrlEncode(PathFilter);
		}
		if (!Cursor.empty())
		{
			Query += "&cursor=" + UrlEncode(Cursor);
		}

		const std::vector<FResponse> Responses = ExecuteBatch({ { "GET", Query, std::string() } });
		const FResponse& Response = Responses[0];
		if (Response.Status != 200)
		{
			OutError = DescribeFailure("listing locks", Response);
			return false;
		}
		const FGitJson Json = LockClientParseBody(Response.Body);
		if (!LockClientParseLockArray(Json, "locks", OutLocks))
		{
			OutError = "listing locks failed: unexpected response";
			return false;
		}
		Cursor = Json.GetString("next_cursor");
		if (Cursor.empty())
		{
			return true;
		}
		if (!SeenCursors.insert(Cursor).second)
		{
			// A server that repeats a cursor would loop forever (see git-lfs issue #6443).
			OutError = "listing locks failed: the server repeated a page cursor";
			return false;
		}
	}
}

bool FGitLfsLockClient::VerifyLocks(std::vector<FGitLfsLock>& OutOurs, std::vector<FGitLfsLock>& OutTheirs, std::string& OutError)
{
	const std::string Ref = GetRefName();
	OutOurs.clear();
	OutTheirs.clear();
	if (!PrepareCredential(false, OutError))
	{
		OutError = "reading locks failed: " + OutError;
		return false;
	}
	if (HasReadOnlyAccess())
	{
		return ListLocks(OutTheirs, OutError); // /locks/verify needs write access
	}
	std::string Cursor;
	std::set<std::string> SeenCursors;
	bool bPrepared = true; // for the first page
	for (;;)
	{
		FGitJson Body = FGitJson::MakeObject();
		Body.Set("limit", Settings.PageSize);
		if (!Cursor.empty())
		{
			Body.Set("cursor", Cursor);
		}
		if (!Ref.empty())
		{
			Body.Set("ref", LockClientMakeRef(Ref));
		}

		const std::vector<FResponse> Responses = ExecuteBatch({ { "POST", "/locks/verify", Body.Dump() } }, bPrepared);
		bPrepared = false;
		const FResponse& Response = Responses[0];
		if (Response.Status != 200)
		{
			OutError = DescribeFailure("reading locks", Response);
			return false;
		}
		const FGitJson Json = LockClientParseBody(Response.Body);
		if (!LockClientParseLockArray(Json, "ours", OutOurs) || !LockClientParseLockArray(Json, "theirs", OutTheirs))
		{
			OutError = "verifying locks failed: unexpected response";
			return false;
		}
		Cursor = Json.GetString("next_cursor");
		if (Cursor.empty())
		{
			return true;
		}
		if (!SeenCursors.insert(Cursor).second)
		{
			OutError = "verifying locks failed: the server repeated a page cursor";
			return false;
		}
	}
}
