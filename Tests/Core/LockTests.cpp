// Lock client and lock manager against the mock of the LFS locking API.

#include "TestFramework.h"

#include "GitUnrealCredentials.h"
#include "GitUnrealLockClient.h"
#include "GitUnrealLockManager.h"
#include "GitUnrealRepository.h"
#include "GitUnrealTestSupport.h"

using namespace GitUnreal;

namespace
{
	std::vector<std::string> MakePaths(int Count, const std::string& Folder = "Content/Bench")
	{
		std::vector<std::string> Paths;
		for (int Index = 1; Index <= Count; ++Index)
		{
			Paths.push_back(Folder + "/Asset_" + std::to_string(Index) + ".uasset");
		}
		return Paths;
	}

	FGitLfsLockClientSettings MakeSettings(const GitUnrealTests::FMockLfsServer& Server, int Concurrency = 16)
	{
		FGitLfsLockClientSettings Settings;
		Settings.EndpointUrl = Server.EndpointUrl();
		Settings.RefName = "refs/heads/main";
		Settings.MaxConcurrentRequests = Concurrency;
		Settings.PageSize = 100;
		Settings.RequestTimeoutSeconds = 20.0;
		return Settings;
	}

	int CountOutcome(const std::vector<FGitLfsLockResult>& Results, EGitLfsLockOutcome Outcome)
	{
		int Count = 0;
		for (const FGitLfsLockResult& Result : Results)
		{
			Count += Result.Outcome == Outcome ? 1 : 0;
		}
		return Count;
	}
}

GITUNREAL_TEST(FLockClientTest, "GitUnreal.Locks.Client")
{
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("mock server started", Server.Start()))
	{
		return false;
	}
	Server.AddForeignLock("Content/Theirs.uasset", "someone else");
	Server.MaxPageSize = 7; // force several pages

	FGitLfsLockClient Client(MakeSettings(Server), nullptr);
	const std::vector<std::string> Paths = MakePaths(200);

	const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(Paths);
	const FGitLfsLockClientStats CreateStats = Client.GetLastStats();
	int CreatedOk = 0;
	for (const FGitLfsLockResult& Result : Created)
	{
		CreatedOk += Result.Succeeded() && !Result.Id.empty() ? 1 : 0;
	}
	TestEqual("all 200 locks created", CreatedOk, 200);
	TestEqual("one request per lock", CreateStats.Requests, 200);
	TestTrue(Format("requests overlapped (max in flight %d)", CreateStats.MaxInFlight), CreateStats.MaxInFlight > 1);
	TestEqual("results keep request order", Created[57].Path, Paths[57]);

	// Locking a path someone else holds reports the existing lock and its owner.
	const std::vector<FGitLfsLockResult> Conflict = Client.CreateLocks({ "Content/Theirs.uasset" });
	TestTrue("conflict outcome", Conflict[0].Outcome == EGitLfsLockOutcome::AlreadyLocked);
	TestEqual("conflict owner", Conflict[0].Lock.OwnerName, std::string("someone else"));

	// List and verify walk every page.
	std::vector<FGitLfsLock> All, Ours, Theirs;
	std::string Error;
	TestTrue("list succeeded", Client.ListLocks(All, Error));
	TestEqual("list sees every lock across pages", All.size(), size_t(201));
	TestTrue("verify succeeded", Client.VerifyLocks(Ours, Theirs, Error));
	TestEqual("ours", Ours.size(), size_t(200));
	TestEqual("theirs", Theirs.size(), size_t(1));
	std::vector<FGitLfsLock> One;
	TestTrue("list with a path filter", Client.ListLocks(One, Error, "Content/Bench/Asset_3.uasset"));
	TestEqual("path filter finds one", One.size(), size_t(1));

	// Unlock by id: one request each.
	std::vector<std::string> Ids;
	for (const FGitLfsLockResult& Result : Created)
	{
		Ids.push_back(Result.Id);
	}
	Ids.push_back("999999"); // unknown id
	const std::vector<FGitLfsLockResult> Released = Client.UnlockByIds(Ids);
	int ReleasedOk = 0;
	for (size_t Index = 0; Index < 200; ++Index)
	{
		ReleasedOk += Released[Index].Succeeded() ? 1 : 0;
	}
	TestEqual("all 200 released", ReleasedOk, 200);
	TestTrue("unknown id is NotFound", Released[200].Outcome == EGitLfsLockOutcome::NotFound);
	TestEqual("unlock is one request per id", Client.GetLastStats().Requests, 201);
	TestEqual("only the foreign lock is left", Server.LockCount(), 1);

	// Someone else's lock can't be released without force.
	const std::string TheirId = Theirs.empty() ? std::string() : Theirs[0].Id;
	std::vector<FGitLfsLockResult> NotMine = Client.UnlockByIds({ TheirId });
	TestTrue("forbidden without force", NotMine[0].Outcome == EGitLfsLockOutcome::Forbidden);
	NotMine = Client.UnlockByIds({ TheirId }, /*bForce*/ true);
	TestTrue("released with force", NotMine[0].Succeeded());
	return true;
}

GITUNREAL_TEST(FLockRetryTest, "GitUnreal.Locks.RetryAndAuth")
{
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("mock server started", Server.Start()))
	{
		return false;
	}

	// 429s are retried until they succeed.
	{
		FGitLfsLockClient Client(MakeSettings(Server, 4), nullptr);
		Server.FailNextWith429 = 6;
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(MakePaths(10, "Retry"));
		TestEqual("all locks created despite 429s", CountOutcome(Created, EGitLfsLockOutcome::Succeeded), 10);
		TestEqual("six retries", Client.GetLastStats().Retries, 6);
	}

	// A server that needs credentials: asked once for a whole batch, approved once.
	FGitCredential Expected;
	Expected.Username = "tester";
	Expected.Password = "secret";
	Server.RequiredAuthorization = Expected.ToBasicAuthHeader();
	{
		const auto Credentials = std::make_shared<GitUnrealTests::FFakeCredentialProvider>();
		FGitLfsLockClient Client(MakeSettings(Server, 8), Credentials);
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(MakePaths(40, "Auth"));
		TestEqual("all locks created after authenticating", CountOutcome(Created, EGitLfsLockOutcome::Succeeded), 40);
		TestEqual("credentials asked for once", Credentials->FillCount.load(), 1);
		TestEqual("credentials approved once", Credentials->ApproveCount.load(), 1);
		TestEqual("nothing rejected", Credentials->RejectCount.load(), 0);
	}

	// Credentials up front (lfs.<url>.access = basic): no 401 round trip at all.
	{
		const auto Credentials = std::make_shared<GitUnrealTests::FFakeCredentialProvider>();
		FGitLfsLockClientSettings Settings = MakeSettings(Server, 8);
		Settings.bAuthenticateFirst = true;
		FGitLfsLockClient Client(Settings, Credentials);
		const int UnauthorizedBefore = Server.UnauthorizedCount;
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(MakePaths(10, "AuthFirst"));
		TestEqual("all locks created", CountOutcome(Created, EGitLfsLockOutcome::Succeeded), 10);
		TestEqual("no request went out without credentials", Server.UnauthorizedCount.load(), UnauthorizedBefore);
	}

	// Azure DevOps style: unauthenticated requests get a 302 to a sign-in page. The endpoint also carries a
	// user name, which goes to the credential helper but not into the request URL.
	Server.bRedirectWhenUnauthorized = true;
	{
		const auto Credentials = std::make_shared<GitUnrealTests::FFakeCredentialProvider>();
		FGitLfsLockClientSettings Settings = MakeSettings(Server, 4);
		Settings.EndpointUrl = ReplaceAll(Settings.EndpointUrl, "http://", "http://tester@");
		FGitLfsLockClient Client(Settings, Credentials);
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(MakePaths(5, "Redirect"));
		TestEqual("302 sign-in redirect leads to authentication", CountOutcome(Created, EGitLfsLockOutcome::Succeeded), 5);
		TestEqual("asked once after the redirect", Credentials->FillCount.load(), 1);
		TestTrue("credential helper sees the user name", Contains(Credentials->LastFillUrl, "tester@"));
		TestFalse("requests go to the URL without the user name", Contains(Client.GetSettings().EndpointUrl, "@"));
	}
	Server.bRedirectWhenUnauthorized = false;

	// Wrong password: rejected once, no prompt loop, every result says Unauthorized.
	{
		const auto Credentials = std::make_shared<GitUnrealTests::FFakeCredentialProvider>();
		Credentials->Password = "wrong";
		FGitLfsLockClient Client(MakeSettings(Server, 8), Credentials);
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(MakePaths(20, "BadAuth"));
		TestEqual("every request unauthorized", CountOutcome(Created, EGitLfsLockOutcome::Unauthorized), 20);
		TestEqual("asked for credentials once", Credentials->FillCount.load(), 1);
		TestEqual("bad credential rejected once", Credentials->RejectCount.load(), 1);
		TestEqual("bad credential never approved", Credentials->ApproveCount.load(), 0);
	}

	// No credential provider at all: 401 is reported, not retried forever.
	{
		FGitLfsLockClient Client(MakeSettings(Server, 2), nullptr);
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks(MakePaths(3, "NoAuth"));
		TestTrue("unauthorized without a provider", Created[0].Outcome == EGitLfsLockOutcome::Unauthorized);
	}

	// Nothing listens: connection failures are retried a bounded number of times, then reported.
	{
		FGitLfsLockClientSettings Settings = MakeSettings(Server, 2);
		Settings.EndpointUrl = "http://127.0.0.1:9/info/lfs"; // discard port, nothing there
		Settings.MaxRetries = 1;
		Settings.RequestTimeoutSeconds = 5.0;
		FGitLfsLockClient Client(Settings, nullptr);
		const std::vector<FGitLfsLockResult> Created = Client.CreateLocks({ "Offline.uasset" });
		TestTrue("offline is Failed", Created[0].Outcome == EGitLfsLockOutcome::Failed);
		TestEqual("offline retried once", Client.GetLastStats().Retries, 1);
	}
	return true;
}

namespace
{
	/** Stands in for the SSH provider: temporary access first, then (after a rejection) the helper's answer. */
	class FFakeSshProvider : public IGitCredentialProvider
	{
	public:
		std::string Endpoint;
		std::string Token = "one";
		double ExpiresAt = 0.0;
		int SshFills = 0, HelperFills = 0, Rejects = 0;
		bool bUseHelper = false;
		bool bReadOnly = false;

		bool Fill(const std::string&, FGitCredential& Out, std::string&) override
		{
			Out = FGitCredential();
			if (bUseHelper)
			{
				++HelperFills;
				Out.Username = "tester";
				Out.Password = "secret";
				return true;
			}
			++SshFills;
			Out.bFromSsh = true;
			Out.EndpointUrl = Endpoint;
			Out.Headers = { { "Authorization", "RemoteAuth " + Token } };
			Out.ExpiresAt = ExpiresAt;
			Out.bReadOnly = bReadOnly;
			return true;
		}
		void Approve(const FGitCredential&) override {}
		void Reject(const FGitCredential&) override { ++Rejects; bUseHelper = true; }
	};
}

GITUNREAL_TEST(FLockSshAccessTest, "GitUnreal.Locks.SshAccess")
{
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("mock server started", Server.Start()))
	{
		return false;
	}
	FGitLfsLockClientSettings Settings = MakeSettings(Server, 8);
	Settings.bAuthenticateFirst = true;
	Server.RequiredAuthorization = "RemoteAuth one";

	// The endpoint and header from the SSH server are used, not the configured endpoint.
	const auto Credentials = std::make_shared<FFakeSshProvider>();
	Credentials->Endpoint = Settings.EndpointUrl + "/";
	Settings.EndpointUrl = "http://127.0.0.1:9/info/lfs"; // nothing there
	FGitLfsLockClient Client(Settings, Credentials);
	TestEqual("locked with SSH access", CountOutcome(Client.CreateLocks(MakePaths(20, "Ssh")), EGitLfsLockOutcome::Succeeded), 20);
	TestEqual("asked once", Credentials->SshFills, 1);

	// Access that worked and then runs out is renewed once for the whole batch.
	Server.RequiredAuthorization = "RemoteAuth two";
	Credentials->Token = "two";
	TestEqual("locked after the access ran out", CountOutcome(Client.CreateLocks(MakePaths(20, "Renewed")), EGitLfsLockOutcome::Succeeded), 20);
	TestEqual("renewed once", Credentials->SshFills, 2);
	TestEqual("running out isn't a rejection", Credentials->Rejects, 0);

	// A known expiry is honoured before anything is sent.
	const auto Expiring = std::make_shared<FFakeSshProvider>();
	Expiring->Endpoint = Credentials->Endpoint;
	Expiring->Token = "two";
	Expiring->ExpiresAt = NowSeconds() - 1.0;
	FGitLfsLockClient ExpiringClient(Settings, Expiring);
	const int UnauthorizedBefore = Server.UnauthorizedCount;
	ExpiringClient.CreateLocks({ "Expiring/1.uasset" });
	ExpiringClient.CreateLocks({ "Expiring/2.uasset" });
	TestEqual("expired access is renewed up front", Expiring->SshFills, 2);
	TestEqual("nothing was refused", Server.UnauthorizedCount.load(), UnauthorizedBefore);

	// Access the server never accepts: the credential helper gets its turn, on the configured endpoint.
	FGitCredential Expected;
	Expected.Username = "tester";
	Expected.Password = "secret";
	Server.RequiredAuthorization = Expected.ToBasicAuthHeader();
	const auto Refused = std::make_shared<FFakeSshProvider>();
	FGitLfsLockClientSettings Direct = MakeSettings(Server, 8);
	Direct.bAuthenticateFirst = true;
	FGitLfsLockClient RefusedClient(Direct, Refused);
	TestEqual("locked with the helper's credentials", CountOutcome(RefusedClient.CreateLocks(MakePaths(20, "Helper")), EGitLfsLockOutcome::Succeeded), 20);
	TestEqual("SSH access rejected once", Refused->Rejects, 1);
	TestEqual("helper asked once", Refused->HelperFills, 1);

	// Read-only access: locks are listed, all as other people's, and nothing is sent to change them.
	Server.RequiredAuthorization = "RemoteAuth one";
	Server.bReadOnlyAccess = true;
	const int LocksBefore = Server.LockCount();
	const auto Reader = std::make_shared<FFakeSshProvider>();
	Reader->bReadOnly = true;
	FGitLfsLockClient ReaderClient(Direct, Reader);
	std::vector<FGitLfsLock> Ours, Theirs;
	std::string Error;
	TestTrue("read-only: locks can be read (" + Error + ")", ReaderClient.VerifyLocks(Ours, Theirs, Error));
	TestEqual("read-only: none are ours", Ours.size(), size_t(0));
	TestEqual("read-only: all are listed", static_cast<int>(Theirs.size()), LocksBefore);
	const int RequestsBefore = Server.RequestCount;
	const std::vector<FGitLfsLockResult> Denied = ReaderClient.CreateLocks({ "Reader/1.uasset" });
	TestTrue("read-only: locking is refused", Denied[0].Outcome == EGitLfsLockOutcome::Forbidden);
	TestTrue("read-only: says why: " + Denied[0].Message, Contains(Denied[0].Message, "read-only access"));
	TestEqual("read-only: nothing was sent", Server.RequestCount.load(), RequestsBefore);

	// Write access given since then is noticed at the next lock.
	Reader->bReadOnly = false;
	Server.bReadOnlyAccess = false;
	TestTrue("write access picked up", ReaderClient.CreateLocks({ "Reader/1.uasset" })[0].Succeeded());
	return true;
}

GITUNREAL_TEST(FLockSshSignInTest, "GitUnreal.Locks.SshSignIn")
{
	// The whole path with a script in place of ssh: git runs it, and its reply gives access to the server.
	GitUnrealTests::FTempRepo Temp;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()) || !TestTrue("mock server", Server.Start()))
	{
		return false;
	}
	Server.RequiredAuthorization = "RemoteAuth token";
	Temp.Git({ "remote", "add", "origin", "ssh://git@example.invalid:2222/org/repo.git" });
	Temp.Git({ "config", "core.sshCommand", "sh ./fake-ssh.sh" });
	Temp.WriteFile("fake-ssh.sh",
		"echo x >> calls.txt\n"
		"printf '%s|' \"$@\" > args.txt\n"
		"echo 'a banner' >&2\n"
		"echo '{\"href\":\"" + Server.EndpointUrl() + "\",\"header\":{\"Authorization\":\"RemoteAuth token\"},\"expires_in\":600}'\n");

	FGitLfsLockClientSettings Settings;
	std::string Error;
	if (!TestTrue("settings (" + Error + ")", FGitLfsLockClientSettings::FromRepository(*Temp.Repository, Settings, Error)))
	{
		return false;
	}
	TestTrue("signs in before the first request", Settings.bAuthenticateFirst);
	FGitLfsLockClient Client(Settings, CreateGitCredentialProvider(Temp.Repository, Settings.Ssh));
	TestEqual("locked", CountOutcome(Client.CreateLocks(MakePaths(10)), EGitLfsLockOutcome::Succeeded), 10);
	TestEqual("ssh arguments", Temp.ReadFile("args.txt"), std::string("-p|2222|git@example.invalid|git-lfs-authenticate /org/repo.git upload|"));
	TestEqual("one sign-in", SplitLines(Temp.ReadFile("calls.txt")).size(), size_t(1));

	// ssh fails: the fallback is asked, and ssh isn't tried again at once.
	Temp.WriteFile("fake-ssh.sh", "echo x >> calls.txt\necho 'Permission denied (publickey).' >&2\nexit 255\n");
	const auto Fallback = std::make_shared<GitUnrealTests::FFakeCredentialProvider>();
	FGitSshCredentialProvider Provider(Temp.Repository, Settings.Ssh, Fallback);
	FGitCredential Credential;
	TestTrue("fallback gives credentials", Provider.Fill("https://example.invalid/info/lfs", Credential, Error));
	TestFalse("they aren't SSH access", Credential.bFromSsh);
	Provider.Fill("https://example.invalid/info/lfs", Credential, Error);
	TestEqual("fallback asked both times", Fallback->FillCount.load(), 2);
	TestEqual("ssh tried once more in all", SplitLines(Temp.ReadFile("calls.txt")).size(), size_t(2));

	FGitSshCredentialProvider NoFallback(Temp.Repository, Settings.Ssh, nullptr);
	Error.clear();
	TestFalse("no fallback: fails", NoFallback.Fill("https://example.invalid/info/lfs", Credential, Error));
	TestTrue("the error has ssh's reason: " + Error, Contains(Error, "Permission denied"));

	// With no way to sign in, the reason reaches the lock result, as one line.
	FGitLfsLockClient NoAccess(Settings, std::make_shared<FGitSshCredentialProvider>(Temp.Repository, Settings.Ssh, nullptr));
	const std::vector<FGitLfsLockResult> Refused = NoAccess.CreateLocks({ "A.uasset" });
	TestTrue("lock result is unauthorized", Refused[0].Outcome == EGitLfsLockOutcome::Unauthorized);
	TestEqual("lock result has ssh's reason", Refused[0].Message, std::string("SSH sign-in to git@example.invalid for LFS failed: Permission denied (publickey)"));

	// The server lets us read, not write.
	Temp.WriteFile("fake-ssh.sh",
		"echo x >> calls.txt\n"
		"case \"$*\" in *upload) printf 'Warning: banner\\nerror:\\nerror: not authorized to write.\\nerror:\\n' >&2; exit 1 ;; esac\n"
		"echo '{\"header\":{\"Authorization\":\"RemoteAuth read\"}}'\n");
	FGitSshCredentialProvider Reader(Temp.Repository, Settings.Ssh, nullptr);
	TestTrue("read access", Reader.Fill("https://example.invalid/info/lfs", Credential, Error));
	TestTrue("marked read-only", Credential.bFromSsh && Credential.bReadOnly);
	Temp.WriteFile("fake-ssh.sh", "echo x >> calls.txt\nprintf 'error:\\nerror: no such repository.\\nerror:\\n' >&2\nexit 1\n");
	FGitSshCredentialProvider Nothing(Temp.Repository, Settings.Ssh, nullptr);
	TestFalse("no access at all", Nothing.Fill("https://example.invalid/info/lfs", Credential, Error));
	TestEqual("one clean line", Error, std::string("SSH sign-in to git@example.invalid for LFS failed: no such repository"));
	const size_t CallsSoFar = SplitLines(Temp.ReadFile("calls.txt")).size();

	FGitLfsSshEndpoint Option = Settings.Ssh;
	Option.UserAndHost = "-oProxyCommand=x";
	FGitSshCredentialProvider Injected(Temp.Repository, Option, nullptr);
	TestFalse("a host that looks like an option is refused", Injected.Fill("https://example.invalid/info/lfs", Credential, Error));
	TestEqual("and never reaches ssh", SplitLines(Temp.ReadFile("calls.txt")).size(), CallsSoFar);
	return true;
}

GITUNREAL_TEST(FLockNoApiTest, "GitUnreal.Locks.NoLockingApi")
{
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("mock server started", Server.Start()))
	{
		return false;
	}
	Server.bNoLockingApi = true;
	FGitLfsLockClient Client(MakeSettings(Server), nullptr);
	const std::vector<FGitLfsLockResult> Created = Client.CreateLocks({ "Content/A.uasset" });
	TestTrue("lock fails", Created[0].Outcome == EGitLfsLockOutcome::Failed);
	TestTrue("lock says why: " + Created[0].Message, Contains(Created[0].Message, "no Git LFS file locking"));
	TestEqual("not retried", Client.GetLastStats().Requests, 1);
	std::vector<FGitLfsLock> Ours, Theirs;
	std::string Error;
	TestFalse("reading locks fails", Client.VerifyLocks(Ours, Theirs, Error));
	TestTrue("reading says why: " + Error, Contains(Error, "no Git LFS file locking"));
	return true;
}

GITUNREAL_TEST(FLockRestoreWritableTest, "GitUnreal.Locks.RestoreWritable")
{
	GitUnrealTests::FTempRepo Temp;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()) || !TestTrue("mock server", Server.Start()))
	{
		return false;
	}
	Temp.WriteFile(".gitattributes", "*.uasset lockable\n");
	for (const char* File : { "Held.uasset", "Free.uasset", "New.uasset", "Theirs.uasset", "Notes.txt" })
	{
		Temp.WriteFile(File, "v1");
	}
	Temp.Git({ "add", "-A" });
	Server.AddForeignLock("Theirs.uasset", "someone else");
	auto ReadOnly = [&Temp](const char* File) { return IsReadOnly(JoinPath(Temp.Root, File)); };

	FGitLockManager Manager(Temp.Repository, std::make_shared<FGitLfsLockClient>(MakeSettings(Server), nullptr));
	std::string Error;
	TestTrue("refresh", Manager.Refresh(Error));
	TestTrue("lock", Manager.Lock({ "Held.uasset", "Notes.txt" })[0].Succeeded());
	SetReadOnly(JoinPath(Temp.Root, "Notes.txt"), true);

	// What git-lfs's hook does after every merge. It doesn't know the lock.
	TestTrue("post-merge hook", Temp.Git({ "lfs", "post-merge", "0" }));
	TestTrue("the hook made the held file read-only", ReadOnly("Held.uasset"));

	Manager.RestoreWritable({ "New.uasset", "Theirs.uasset" });
	TestFalse("held: writable", ReadOnly("Held.uasset"));
	TestFalse("new: writable", ReadOnly("New.uasset"));
	TestTrue("not locked: still read-only", ReadOnly("Free.uasset"));
	TestTrue("locked by someone else: still read-only, even if new", ReadOnly("Theirs.uasset"));
	TestTrue("not lockable: untouched", ReadOnly("Notes.txt"));

	// Another branch's locks say nothing about this one.
	SetReadOnly(JoinPath(Temp.Root, "Held.uasset"), true);
	Temp.Git({ "symbolic-ref", "HEAD", "refs/heads/other" });
	Temp.Repository->RefreshBranch(Error);
	Manager.RestoreWritable();
	TestTrue("other branch: left alone", ReadOnly("Held.uasset"));
	TestTrue("refresh on the new branch", Manager.Refresh(Error));
	Manager.RestoreWritable();
	TestFalse("writable once the locks are known", ReadOnly("Held.uasset"));

	// A released lock no longer counts.
	TestTrue("unlock", Manager.Unlock({ "Held.uasset" }, true)[0].Succeeded());
	SetReadOnly(JoinPath(Temp.Root, "Held.uasset"), true);
	Manager.RestoreWritable();
	TestTrue("released: stays read-only", ReadOnly("Held.uasset"));
	return true;
}

GITUNREAL_TEST(FLockManagerTest, "GitUnreal.Locks.Manager")
{
	GitUnrealTests::FTempRepo Temp;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue("temp repo (" + Temp.Error + ")", Temp.IsValid()) || !TestTrue("mock server", Server.Start()))
	{
		return false;
	}
	Server.AddForeignLock("Content/Theirs.uasset", "someone else");

	Temp.WriteFile(".gitattributes", "*.uasset lockable\n");
	Temp.WriteFile("Content/Mine.uasset", "mine");
	Temp.WriteFile("Content/Theirs.uasset", "theirs");
	Temp.WriteFile("Notes.txt", "not lockable");
	// The tests never commit, so every file here is untracked: git reports all of them as uncommitted
	// changes. An ignored file is the way to get a "clean" lockable file (used near the end).

	const std::string MinePath = JoinPath(Temp.Root, "Content/Mine.uasset");
	SetReadOnly(MinePath, true); // as git-lfs leaves unlocked lockable files

	const auto Client = std::make_shared<FGitLfsLockClient>(MakeSettings(Server), nullptr);
	FGitLockManager Manager(Temp.Repository, Client);

	std::vector<FGitLockOpResult> Locked = Manager.Lock({ "Content/Mine.uasset", "Content/Theirs.uasset", "Notes.txt" });
	TestTrue("lock mine", Locked[0].Outcome == EGitLockOpOutcome::Succeeded);
	TestTrue("theirs is locked by other", Locked[1].Outcome == EGitLockOpOutcome::LockedByOther);
	TestEqual("owner reported", Locked[1].OwnerName, std::string("someone else"));
	TestTrue("non-lockable files can still be locked", Locked[2].Outcome == EGitLockOpOutcome::Succeeded);
	TestFalse("locked lockable file is writable", IsReadOnly(MinePath));
	TestFalse("non-lockable file untouched", IsReadOnly(JoinPath(Temp.Root, "Notes.txt")));

	const FGitLockState MineState = Manager.GetState("Content/Mine.uasset");
	TestTrue("cache: mine is ours", MineState.bLocked && MineState.bOurs);
	const FGitLockState CaseState = Manager.GetState("content/mine.uasset");
	TestTrue("cache: case-insensitive match is flagged", CaseState.bLocked && CaseState.bCaseMismatch);

	// Locking again is fine: we already hold it.
	Locked = Manager.Lock({ "Content/Mine.uasset" });
	TestTrue("relock is AlreadyOurs", Locked[0].Outcome == EGitLockOpOutcome::AlreadyOurs);

	// Every file here is untracked (no commits), so git sees uncommitted changes in all of them and
	// unlock must refuse without force. That is the rule that protects unsaved work.
	std::vector<FGitLockOpResult> Unlocked = Manager.Unlock({ "Content/Mine.uasset" });
	TestTrue("unlock refuses a file with uncommitted changes", Unlocked[0].Outcome == EGitLockOpOutcome::RefusedModified);
	TestTrue("still locked after refusal", Manager.GetState("Content/Mine.uasset").bLocked);
	TestFalse("still writable after refusal", IsReadOnly(MinePath));
	Unlocked = Manager.Unlock({ "content/MINE.uasset" });
	TestTrue("the refusal ignores case", Unlocked[0].Outcome == EGitLockOpOutcome::RefusedModified);

	// A path git doesn't report as changed (ignored here) can be unlocked, and becomes read-only.
	Temp.WriteFile(".gitignore", "Content/Mine.uasset\n");
	Unlocked = Manager.Unlock({ "Content/Mine.uasset", "Content/Theirs.uasset", "Content/Never.uasset" });
	TestTrue("unlock mine", Unlocked[0].Outcome == EGitLockOpOutcome::Succeeded);
	TestTrue("unlocked lockable file is read-only again", IsReadOnly(MinePath));
	TestFalse("cache: mine released", Manager.GetState("Content/Mine.uasset").bLocked);
	TestTrue("theirs: untracked here, so refused before ownership is checked", Unlocked[1].Outcome == EGitLockOpOutcome::RefusedModified);
	TestTrue("never locked", Unlocked[2].Outcome == EGitLockOpOutcome::NotLocked);

	// Refresh rebuilds the cache from the server.
	std::string Error;
	TestTrue("refresh", Manager.Refresh(Error));
	TestTrue("refresh: theirs known", Manager.GetState("Content/Theirs.uasset").bLocked);
	TestFalse("refresh: theirs not ours", Manager.GetState("Content/Theirs.uasset").bOurs);
	TestEqual("refresh: one lock of ours (Notes.txt)", Manager.GetOurLocks().size(), size_t(1));

	// Requests follow the branch, and locks read for another branch don't count as read.
	TestEqual("ref of the branch", Server.GetLastRef(), std::string("refs/heads/main"));
	TestTrue("read for this branch", Manager.HasRefreshed() && !Manager.IsForOtherBranch());
	Temp.Git({ "symbolic-ref", "HEAD", "refs/heads/other" });
	Temp.Repository->RefreshBranch(Error);
	TestTrue("branch change noticed", !Manager.HasRefreshed() && Manager.IsForOtherBranch());
	Manager.Lock({ "Content/OnOther.uasset" });
	TestEqual("locking sends the new ref", Server.GetLastRef(), std::string("refs/heads/other"));
	TestTrue("refresh on the new branch", Manager.Refresh(Error) && Manager.HasRefreshed());

	// Giving back a lock that was just taken works even on a changed file, and leaves that file writable.
	const std::string ChangedPath = JoinPath(Temp.Root, "Content/Changed.uasset");
	Temp.WriteFile("Content/Changed.uasset", "untracked, so changed");
	Manager.Lock({ "Content/Changed.uasset", "Content/Mine.uasset" });
	const std::vector<FGitLockOpResult> Back = Manager.ReleaseJustTaken({ "Content/Changed.uasset", "Content/Mine.uasset" });
	TestTrue("both given back", Back[0].Succeeded() && Back[1].Succeeded());
	TestFalse("changed: no lock", Manager.GetState("Content/Changed.uasset").bLocked);
	TestFalse("changed: still writable", IsReadOnly(ChangedPath));
	TestTrue("unchanged: read-only again", IsReadOnly(MinePath));
	return true;
}
