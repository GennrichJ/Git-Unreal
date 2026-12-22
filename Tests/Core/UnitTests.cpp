// Pure unit tests: no git, no network.

#include "TestFramework.h"

#include "GitUnrealCredentials.h"
#include "GitUnrealJson.h"
#include "GitUnrealLockClient.h"
#include "GitUnrealProcess.h"
#include "GitUnrealRepository.h"
#include "GitUnrealStatus.h"

namespace
{
	/** Builds NUL-terminated porcelain output from records. */
	std::vector<uint8_t> MakeStatusOutput(const std::vector<std::string>& Records)
	{
		std::vector<uint8_t> Bytes;
		for (const std::string& Record : Records)
		{
			Bytes.insert(Bytes.end(), Record.begin(), Record.end());
			Bytes.push_back(0);
		}
		return Bytes;
	}
}

GITUNREAL_TEST(FQuoteWindowsTest, "GitUnreal.Unit.QuoteArgumentWindows")
{
	TestEqual("plain", FGitProcess::QuoteArgumentWindows("status"), std::string("status"));
	TestEqual("empty", FGitProcess::QuoteArgumentWindows(""), std::string("\"\""));
	TestEqual("space", FGitProcess::QuoteArgumentWindows("a b"), std::string("\"a b\""));
	TestEqual("quote", FGitProcess::QuoteArgumentWindows("a\"b"), std::string("\"a\\\"b\""));
	TestEqual("backslash not before quote stays", FGitProcess::QuoteArgumentWindows("C:\\a b\\c"), std::string("\"C:\\a b\\c\""));
	TestEqual("trailing backslash doubled", FGitProcess::QuoteArgumentWindows("C:\\a b\\"), std::string("\"C:\\a b\\\\\""));
	TestEqual("backslashes before quote", FGitProcess::QuoteArgumentWindows("a\\\"b"), std::string("\"a\\\\\\\"b\""));
	TestEqual("no quoting without spaces", FGitProcess::QuoteArgumentWindows("C:\\path\\"), std::string("C:\\path\\"));
	return true;
}

GITUNREAL_TEST(FVersionTest, "GitUnreal.Unit.Version")
{
	FGitVersion Version;
	TestTrue("git for windows", FGitVersion::Parse("git version 2.56.1.windows.2", Version));
	TestEqual("major", Version.Major, 2);
	TestEqual("minor", Version.Minor, 56);
	TestEqual("patch", Version.Patch, 1);
	TestTrue("at least 2.35", Version.IsAtLeast(2, 35));
	TestFalse("not at least 2.57", Version.IsAtLeast(2, 57));

	TestTrue("git-lfs", FGitVersion::Parse("git-lfs/3.8.1 (GitHub; windows amd64; go 1.27.3)", Version));
	TestEqual("lfs major", Version.Major, 3);
	TestEqual("lfs minor", Version.Minor, 8);

	TestTrue("apple git", FGitVersion::Parse("git version 2.39.5 (Apple Git-154)", Version));
	TestEqual("apple minor", Version.Minor, 39);
	TestTrue("apple git is new enough", Version.IsAtLeast(FGitLocator::MinGitMajor, FGitLocator::MinGitMinor));
	TestTrue("2.30 parses", FGitVersion::Parse("git version 2.30.0", Version));
	TestFalse("2.30 is too old", Version.IsAtLeast(FGitLocator::MinGitMajor, FGitLocator::MinGitMinor));

	TestFalse("garbage", FGitVersion::Parse("not a version", Version));
	return true;
}

GITUNREAL_TEST(FCredentialTest, "GitUnreal.Unit.Credentials")
{
	const std::string Url = "https://Org@dev.azure.com/Org/Project/_git/Repo.git/info/lfs";

	const FGitCredential WithoutPath = FGitCredential::ForUrl(Url, false);
	TestEqual("protocol", WithoutPath.Protocol, std::string("https"));
	TestEqual("host", WithoutPath.Host, std::string("dev.azure.com"));
	TestEqual("username from url", WithoutPath.Username, std::string("Org"));
	TestTrue("no path without useHttpPath", WithoutPath.Path.empty());

	const FGitCredential WithPath = FGitCredential::ForUrl(Url, true);
	TestEqual("path with useHttpPath", WithPath.Path, std::string("Org/Project/_git/Repo.git/info/lfs"));

	TestEqual("helper input", WithoutPath.ToHelperInput(), std::string("protocol=https\nhost=dev.azure.com\nusername=Org\n\n"));

	const FGitCredential Parsed = FGitCredential::ParseHelperOutput("protocol=https\nhost=example.com\nusername=me\npassword=p=a=s=s\nwwwauth[]=Basic\n");
	TestEqual("parsed user", Parsed.Username, std::string("me"));
	TestEqual("password keeps '='", Parsed.Password, std::string("p=a=s=s"));
	const FGitCredential ParsedCrLf = FGitCredential::ParseHelperOutput("username=me\r\npassword=pw\r\n");
	TestEqual("CRLF output parses", ParsedCrLf.Password, std::string("pw"));

	FGitCredential Basic;
	Basic.Username = "Aladdin";
	Basic.Password = "open sesame";
	TestEqual("basic header (RFC 7617 example)", Basic.ToBasicAuthHeader(), std::string("Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ=="));
	FGitCredential Unicode;
	Unicode.Username = "test";
	Unicode.Password = "123\xC2\xA3"; // "123£", UTF-8 (RFC 7617 section 2.1 example)
	TestEqual("basic header encodes UTF-8", Unicode.ToBasicAuthHeader(), std::string("Basic dGVzdDoxMjPCow=="));

	const FGitCredential HostPort = FGitCredential::ForUrl("http://localhost:8080/info/lfs", false);
	TestEqual("host keeps port", HostPort.Host, std::string("localhost:8080"));
	return true;
}

GITUNREAL_TEST(FStatusParseTest, "GitUnreal.Unit.StatusParse")
{
	const std::string Zeros = "0000000000000000000000000000000000000000";
	const std::string Hash = "1111111111111111111111111111111111111111";
	const std::vector<uint8_t> Output = MakeStatusOutput({
		"# branch.oid " + Hash,
		"# branch.head main",
		"# branch.upstream origin/main",
		"# branch.ab +2 -3",
		"# some.future.header value",
		"1 .M N... 100644 100644 100644 " + Hash + " " + Hash + " Content/Maps/My Map.umap",
		"1 A. N... 000000 100644 100644 " + Zeros + " " + Hash + " Content/New.uasset",
		"2 R. N... 100644 100644 100644 " + Hash + " " + Hash + " R100 Content/Renamed.uasset",
		"Content/Original.uasset",
		"u UU N... 100644 100644 100644 100644 " + Hash + " " + Hash + " " + Hash + " Content/Conflict.uasset",
		"? Content/Untracked \xC3\xA9.uasset",
		"! Saved/Logs/x.log",
	});

	FGitStatusSnapshot Snapshot;
	std::string Error;
	if (!TestTrue("parses", FGitStatusParser::Parse(Output, Snapshot, Error)))
	{
		AddError(Error);
		return false;
	}
	TestEqual("head", Snapshot.Branch.HeadCommit, Hash);
	TestEqual("branch", Snapshot.Branch.Branch, std::string("main"));
	TestEqual("upstream", Snapshot.Branch.Upstream, std::string("origin/main"));
	TestEqual("ahead", Snapshot.Branch.Ahead, 2);
	TestEqual("behind", Snapshot.Branch.Behind, 3);
	if (!TestEqual("entry count", Snapshot.Entries.size(), size_t(6)))
	{
		return false;
	}

	const FGitStatusEntry& Modified = Snapshot.Entries[0];
	TestEqual("path with space", Modified.Path, std::string("Content/Maps/My Map.umap"));
	TestTrue("modified in worktree", Modified.IsModifiedInWorktree());
	TestFalse("not staged", Modified.IsStaged());

	TestEqual("added index state", Snapshot.Entries[1].IndexState, 'A');
	TestTrue("added is staged", Snapshot.Entries[1].IsStaged());

	const FGitStatusEntry& Renamed = Snapshot.Entries[2];
	TestTrue("rename kind", Renamed.Kind == EGitStatusEntryKind::Renamed);
	TestEqual("rename new path", Renamed.Path, std::string("Content/Renamed.uasset"));
	TestEqual("rename original path", Renamed.OriginalPath, std::string("Content/Original.uasset"));

	TestTrue("conflict", Snapshot.Entries[3].IsConflicted());
	TestEqual("untracked unicode path", Snapshot.Entries[4].Path, std::string("Content/Untracked \xC3\xA9.uasset"));
	TestTrue("untracked kind", Snapshot.Entries[4].Kind == EGitStatusEntryKind::Untracked);
	TestTrue("ignored kind", Snapshot.Entries[5].Kind == EGitStatusEntryKind::Ignored);

	// Detached HEAD and an unborn branch.
	TestTrue("detached parses", FGitStatusParser::Parse(MakeStatusOutput({ "# branch.oid (initial)", "# branch.head (detached)" }), Snapshot, Error));
	TestTrue("detached", Snapshot.Branch.bDetached);
	TestTrue("initial has no head commit", Snapshot.Branch.HeadCommit.empty());

	// Empty output is a clean tree.
	TestTrue("empty parses", FGitStatusParser::Parse(std::vector<uint8_t>(), Snapshot, Error));
	TestEqual("empty has no entries", Snapshot.Entries.size(), size_t(0));

	// Anything unexpected is an error, never silently "clean".
	TestFalse("unknown record kind", FGitStatusParser::Parse(MakeStatusOutput({ "X what" }), Snapshot, Error));
	TestFalse("short ordinary record", FGitStatusParser::Parse(MakeStatusOutput({ "1 .M N..." }), Snapshot, Error));
	TestFalse("rename without original path", FGitStatusParser::Parse(MakeStatusOutput({ "2 R. N... 100644 100644 100644 " + Hash + " " + Hash + " R100 a" }), Snapshot, Error));
	std::vector<uint8_t> Truncated = MakeStatusOutput({ "? a.uasset" });
	Truncated.pop_back();
	TestFalse("truncated output", FGitStatusParser::Parse(Truncated, Snapshot, Error));
	return true;
}

GITUNREAL_TEST(FJsonTest, "GitUnreal.Unit.Json")
{
	FGitJson Value;
	std::string Error;
	const std::string Text = "{\"lock\":{\"id\":\"12\",\"path\":\"Content/A b.uasset\",\"owner\":{\"name\":\"J\\u00e9r\\u00f4me \\\"JJ\\\"\"}},"
		"\"n\":42,\"f\":1.5,\"neg\":-3e2,\"ok\":true,\"no\":false,\"nothing\":null,\"list\":[1,\"two\",{}],\"emoji\":\"\\ud83d\\ude00\"}";
	if (!TestTrue("parses", FGitJson::Parse(Text, Value, Error)))
	{
		AddError(Error);
		return false;
	}
	const FGitJson* Lock = Value.Find("lock");
	TestTrue("object member", Lock && Lock->IsObject());
	TestEqual("string member", Lock ? Lock->GetString("path") : std::string(), std::string("Content/A b.uasset"));
	const FGitJson* Owner = Lock ? Lock->Find("owner") : nullptr;
	TestEqual("unicode and quote escapes", Owner ? Owner->GetString("name") : std::string(), std::string("J\xC3\xA9r\xC3\xB4me \"JJ\""));
	TestEqual("integer as string", Value.GetString("n"), std::string("42"));
	TestEqual("number", Value.Find("f") ? Value.Find("f")->AsNumber() : 0.0, 1.5);
	TestEqual("exponent", Value.Find("neg") ? Value.Find("neg")->AsNumber() : 0.0, -300.0);
	TestTrue("true", Value.GetBool("ok"));
	TestFalse("false", Value.GetBool("no", true));
	TestTrue("null", Value.Find("nothing") && Value.Find("nothing")->IsNull());
	TestEqual("array", Value.Find("list") ? Value.Find("list")->AsArray().size() : size_t(0), size_t(3));
	TestEqual("surrogate pair", Value.GetString("emoji"), std::string("\xF0\x9F\x98\x80"));
	TestTrue("missing member", Value.Find("missing") == nullptr);

	// Round trip.
	FGitJson Again;
	TestTrue("dump parses again", FGitJson::Parse(Value.Dump(), Again, Error));
	TestEqual("round trip", Again.Dump(), Value.Dump());

	FGitJson Built = FGitJson::MakeObject();
	Built.Set("path", "a\"b\\c\n").Set("force", true).Set("limit", 100);
	TestEqual("builder", Built.Dump(), std::string("{\"path\":\"a\\\"b\\\\c\\n\",\"force\":true,\"limit\":100}"));

	// Malformed input fails.
	for (const char* Bad : { "", "{", "{\"a\":}", "[1,]", "{\"a\" 1}", "\"open", "tru", "{} extra", "<html>sign in</html>" })
	{
		TestFalse(std::string("rejects ") + Bad, FGitJson::Parse(Bad, Value, Error));
	}
	return true;
}

GITUNREAL_TEST(FUrlEncodeTest, "GitUnreal.Unit.UrlEncode")
{
	TestEqual("unreserved kept", FGitLfsLockClient::UrlEncode("AZaz09-_.~"), std::string("AZaz09-_.~"));
	TestEqual("slash and space", FGitLfsLockClient::UrlEncode("refs/heads/my branch"), std::string("refs%2Fheads%2Fmy%20branch"));
	TestEqual("UTF-8 bytes", FGitLfsLockClient::UrlEncode("\xC3\xA9"), std::string("%C3%A9"));
	return true;
}

GITUNREAL_TEST(FRedactUrlsTest, "GitUnreal.Unit.RedactUrls")
{
	using GitUnreal::RedactUrls;
	TestEqual("user and token", RedactUrls("https://user:token@host/org/repo.git"), std::string("https://host/org/repo.git"));
	TestEqual("token as the user name", RedactUrls("https://token@host:8080/repo"), std::string("https://host:8080/repo"));
	TestEqual("'@' in the password", RedactUrls("https://user:to@ken@host/repo"), std::string("https://host/repo"));
	TestEqual("several, inside text", RedactUrls("a 'http://u:p@one/x' b https://t@two"), std::string("a 'http://one/x' b https://two"));
	TestEqual("ssh keeps the user", RedactUrls("ssh://git:secret@host:22/repo"), std::string("ssh://git@host:22/repo"));
	TestEqual("scp-style address unchanged", RedactUrls("git@host:org/repo.git"), std::string("git@host:org/repo.git"));
	TestEqual("'@' in the path unchanged", RedactUrls("https://host/a@b"), std::string("https://host/a@b"));
	TestEqual("no URL", RedactUrls("me@example.com ://"), std::string("me@example.com ://"));

	FGitProcessResult Failed;
	Failed.bLaunched = true;
	Failed.ExitCode = 128;
	Failed.StdErr = GitUnreal::ToBytes("fatal: unable to access 'https://user:token@host/repo'");
	TestFalse("git's errors are redacted", GitUnreal::Contains(Failed.Describe(), "token"));
	return true;
}

GITUNREAL_TEST(FPathSetTest, "GitUnreal.Unit.PathSet")
{
	FGitPathSet Paths = { "Content/Foo.uasset" };
	TestTrue("same case", Paths.count("Content/Foo.uasset") == 1);
	TestTrue("other case", Paths.count("content/FOO.uasset") == 1);
	TestTrue("different file", Paths.count("Content/Foo2.uasset") == 0);
	Paths.insert("CONTENT/foo.uasset");
	TestEqual("case variants are one entry", Paths.size(), size_t(1));
	return true;
}

GITUNREAL_TEST(FDescribeTest, "GitUnreal.Unit.Describe")
{
	FGitProcessResult Result;
	Result.bLaunched = true;
	Result.ExitCode = 128;
	Result.CommandLine = "git.exe commit";
	const std::string Err = "warning: something\nfatal: Unable to create 'C:/r/.git/index.lock': File exists.\n";
	Result.StdErr.assign(Err.begin(), Err.end());
	TestTrue("index.lock advice", GitUnreal::Contains(Result.Describe(), "delete .git/index.lock"));

	const std::string Other = "warning: first\nfatal: last line\n";
	Result.StdErr.assign(Other.begin(), Other.end());
	TestEqual("keeps the last stderr line", Result.Describe(), std::string("exit code 128: git.exe commit -> fatal: last line"));
	return true;
}

GITUNREAL_TEST(FSshReplyTest, "GitUnreal.Credentials.SshReply")
{
	FGitCredential Credential;
	std::string Error;
	TestTrue("full reply", FGitSshCredentialProvider::ParseReply(
		"{\"href\":\"https://lfs.example.com/org/repo\",\"header\":{\"Authorization\":\"RemoteAuth abc\",\"X-Extra\":\"1\"},\"expires_in\":600}", 1000.0, Credential, Error));
	TestTrue("marked as SSH access", Credential.bFromSsh);
	TestEqual("endpoint", Credential.EndpointUrl, std::string("https://lfs.example.com/org/repo"));
	TestEqual("expiry", Credential.ExpiresAt, 1600.0);
	const auto Headers = Credential.GetRequestHeaders();
	TestEqual("headers", Headers.size(), size_t(2));
	TestEqual("authorization", Headers.empty() ? std::string() : Headers[0].second, std::string("RemoteAuth abc"));

	TestTrue("endpoint and expiry are optional", FGitSshCredentialProvider::ParseReply("{\"header\":{\"Authorization\":\"x\"}}", 1000.0, Credential, Error));
	TestTrue("no endpoint, no expiry", Credential.EndpointUrl.empty() && Credential.ExpiresAt == 0.0);

	TestFalse("not JSON", FGitSshCredentialProvider::ParseReply("secret-token", 0.0, Credential, Error));
	TestFalse("the error doesn't quote the reply", GitUnreal::Contains(Error, "secret-token"));
	TestFalse("not HTTP", FGitSshCredentialProvider::ParseReply("{\"href\":\"file:///etc\"}", 0.0, Credential, Error));
	TestFalse("header injection", FGitSshCredentialProvider::ParseReply("{\"header\":{\"A\":\"x\\r\\nB: y\"}}", 0.0, Credential, Error));
	return true;
}
