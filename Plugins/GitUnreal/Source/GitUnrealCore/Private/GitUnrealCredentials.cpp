#include "GitUnrealCredentials.h"

#include "GitUnrealJson.h"
#include "GitUnrealRepository.h"

using namespace GitUnreal;

std::string FGitCredential::ToBasicAuthHeader() const
{
	return "Basic " + Base64Encode(Username + ":" + Password);
}

std::vector<std::pair<std::string, std::string>> FGitCredential::GetRequestHeaders() const
{
	if (bFromSsh)
	{
		return Headers;
	}
	return { { "Authorization", ToBasicAuthHeader() } };
}

std::string FGitCredential::ToHelperInput() const
{
	std::string Out;
	auto AddLine = [&Out](const char* Key, const std::string& Value)
	{
		if (!Value.empty())
		{
			Out += std::string(Key) + "=" + Value + "\n";
		}
	};
	AddLine("protocol", Protocol);
	AddLine("host", Host);
	AddLine("path", Path);
	AddLine("username", Username);
	AddLine("password", Password);
	Out += "\n";
	return Out;
}

FGitCredential FGitCredential::ParseHelperOutput(const std::string& Output)
{
	FGitCredential Credential;
	for (const std::string& Line : SplitLines(Output))
	{
		const size_t Equals = Line.find('=');
		if (Equals == std::string::npos)
		{
			continue;
		}
		const std::string Key = Line.substr(0, Equals);
		const std::string Value = Line.substr(Equals + 1);
		if (Key == "protocol") { Credential.Protocol = Value; }
		else if (Key == "host") { Credential.Host = Value; }
		else if (Key == "path") { Credential.Path = Value; }
		else if (Key == "username") { Credential.Username = Value; }
		else if (Key == "password") { Credential.Password = Value; }
	}
	return Credential;
}

FGitCredential FGitCredential::ForUrl(const std::string& Url, bool bUseHttpPath)
{
	FGitCredential Credential;
	std::string Rest = Url;
	const size_t SchemeEnd = Rest.find("://");
	if (SchemeEnd != std::string::npos)
	{
		Credential.Protocol = ToLowerAscii(Rest.substr(0, SchemeEnd));
		Rest = Rest.substr(SchemeEnd + 3);
	}
	std::string Authority = Rest;
	std::string Path;
	const size_t Slash = Rest.find('/');
	if (Slash != std::string::npos)
	{
		Authority = Rest.substr(0, Slash);
		Path = Rest.substr(Slash + 1);
	}
	const size_t At = Authority.rfind('@');
	if (At != std::string::npos)
	{
		const std::string UserInfo = Authority.substr(0, At);
		const size_t Colon = UserInfo.find(':');
		Credential.Username = Colon == std::string::npos ? UserInfo : UserInfo.substr(0, Colon);
		Authority = Authority.substr(At + 1);
	}
	Credential.Host = Authority;
	if (bUseHttpPath)
	{
		Credential.Path = Path;
	}
	return Credential;
}

FGitCommandCredentialProvider::FGitCommandCredentialProvider(std::shared_ptr<const FGitRepository> InRepository)
	: Repository(std::move(InRepository))
{
}

bool FGitCommandCredentialProvider::Fill(const std::string& Url, FGitCredential& OutCredential, std::string& OutError)
{
	std::string UseHttpPath;
	const bool bUseHttpPath = Repository->GetConfigUrlMatch("credential.useHttpPath", Url, UseHttpPath)
		&& (UseHttpPath == "true" || UseHttpPath == "1" || UseHttpPath == "yes");
	const FGitCredential Request = FGitCredential::ForUrl(Url, bUseHttpPath);

	// Generous timeout: the helper may be showing a sign-in window.
	const FGitProcessResult Result = Repository->RunGitWithStdIn({ "credential", "fill" }, ToBytes(Request.ToHelperInput()), false, 300.0);
	if (!Result.Succeeded())
	{
		OutError = "git credential fill failed for " + Request.Host + " (" + Result.Describe() + ")";
		return false;
	}
	OutCredential = FGitCredential::ParseHelperOutput(Result.StdOutString());
	if (!OutCredential.IsValid())
	{
		OutError = "No credentials available for " + Request.Host + ".";
		return false;
	}
	return true;
}

void FGitCommandCredentialProvider::Approve(const FGitCredential& Credential)
{
	Repository->RunGitWithStdIn({ "credential", "approve" }, ToBytes(Credential.ToHelperInput()), false, 60.0);
}

void FGitCommandCredentialProvider::Reject(const FGitCredential& Credential)
{
	Repository->RunGitWithStdIn({ "credential", "reject" }, ToBytes(Credential.ToHelperInput()), false, 60.0);
}

// ---------------------------------------------------------------------------------------------------------
// FGitSshCredentialProvider

namespace
{
	/** How long a failed SSH request keeps us from trying again, so one operation doesn't wait for it twice. */
	const double SshRetrySeconds = 30.0;

	/**
	 * Runs ssh through a git alias. git then supplies the shell and, on Windows, its own ssh, and the command
	 * is the one git itself would use: GIT_SSH_COMMAND, core.sshCommand, GIT_SSH, then ssh. The arguments are
	 * the port ("-" for the default), the host and the remote command.
	 */
	const char* const SshAlias =
		"alias.gitunreal-ssh=!f() { p=$1; shift;"
		" c=${GIT_SSH_COMMAND:-$(git config --get core.sshCommand)};"
		" case \"$c$GIT_SSH\" in *[Pp]link*) o=-P ;; *) o=-p ;; esac;"
		" if [ \"$p\" != - ]; then set -- \"$o\" \"$p\" \"$@\"; fi;"
		" if [ -n \"$c\" ]; then eval \"$c \\\"\\$@\\\"\"; else \"${GIT_SSH:-ssh}\" \"$@\"; fi; }; f";

	/**
	 * The line of ssh's stderr that says what went wrong: the last one with any text. Servers and ssh put
	 * banners, warnings and empty "error:" lines around it.
	 */
	std::string SshReason(const std::string& StdErr)
	{
		std::string Reason;
		for (std::string Line : SplitLines(StdErr))
		{
			Line = Trim(Line);
			for (const char* Prefix : { "remote:", "error:", "fatal:" })
			{
				if (StartsWith(ToLowerAscii(Line), Prefix))
				{
					Line = Trim(Line.substr(std::string(Prefix).size()));
				}
			}
			while (EndsWith(Line, "."))
			{
				Line.pop_back();
			}
			if (!Line.empty() && !StartsWith(ToLowerAscii(Line), "warning:"))
			{
				Reason = Line;
			}
		}
		return Reason;
	}

	bool SshHasLineBreak(const std::string& Text)
	{
		return Text.find_first_of("\r\n") != std::string::npos;
	}
}

FGitSshCredentialProvider::FGitSshCredentialProvider(std::shared_ptr<const FGitRepository> InRepository, const FGitLfsSshEndpoint& InEndpoint, std::shared_ptr<IGitCredentialProvider> InFallback)
	: Repository(std::move(InRepository))
	, Endpoint(InEndpoint)
	, Fallback(std::move(InFallback))
{
}

bool FGitSshCredentialProvider::ParseReply(const std::string& Json, double Now, FGitCredential& OutCredential, std::string& OutError)
{
	FGitJson Reply;
	std::string ParseError;
	if (!FGitJson::Parse(Json, Reply, ParseError) || !Reply.IsObject())
	{
		OutError = "unexpected reply to git-lfs-authenticate"; // never quote the reply: it can hold a token
		return false;
	}
	FGitCredential Credential;
	Credential.bFromSsh = true;
	Credential.EndpointUrl = Reply.GetString("href");
	if (!Credential.EndpointUrl.empty() && !StartsWith(ToLowerAscii(Credential.EndpointUrl), "https://") && !StartsWith(ToLowerAscii(Credential.EndpointUrl), "http://"))
	{
		OutError = "git-lfs-authenticate returned an endpoint that isn't HTTP(S)";
		return false;
	}
	if (const FGitJson* Header = Reply.Find("header"))
	{
		for (const std::pair<std::string, FGitJson>& Member : Header->Members())
		{
			const std::string& Value = Member.second.AsString();
			if (Member.first.empty() || SshHasLineBreak(Member.first) || SshHasLineBreak(Value))
			{
				OutError = "git-lfs-authenticate returned an invalid header";
				return false;
			}
			Credential.Headers.emplace_back(Member.first, Value);
		}
	}
	const FGitJson* ExpiresIn = Reply.Find("expires_in");
	if (ExpiresIn && ExpiresIn->AsNumber() > 0.0)
	{
		Credential.ExpiresAt = Now + ExpiresIn->AsNumber();
	}
	OutCredential = Credential;
	return true;
}

bool FGitSshCredentialProvider::AskServer(const char* Operation, FGitCredential& OutCredential, std::string& OutError, bool& bOutRefused)
{
	bOutRefused = false;
	// ssh would read a host starting with '-' as an option.
	if (StartsWith(Endpoint.UserAndHost, "-") || SshHasLineBreak(Endpoint.UserAndHost) || SshHasLineBreak(Endpoint.Path))
	{
		OutError = "invalid SSH host or path in the LFS endpoint";
		return false;
	}
	const double Now = NowSeconds();
	// The time limit is for a host that doesn't answer.
	const FGitProcessResult Result = Repository->RunGit({ "-c", SshAlias, "gitunreal-ssh", Endpoint.Port.empty() ? "-" : Endpoint.Port,
		Endpoint.UserAndHost, "git-lfs-authenticate " + Endpoint.Path + " " + Operation }, false, 60.0);
	if (!Result.Succeeded())
	{
		bOutRefused = Result.bLaunched && !Result.bTimedOut && Result.ExitCode != 255; // 255: ssh itself failed
		const std::string Reason = Result.bTimedOut ? "no answer in time" : SshReason(Result.StdErrString());
		OutError = "SSH sign-in to " + Endpoint.UserAndHost + " for LFS failed: " + (Reason.empty() ? Format("exit code %d", Result.ExitCode) : Reason);
		return false;
	}
	if (!ParseReply(Result.StdOutString(), Now, OutCredential, OutError))
	{
		OutError = "SSH sign-in to " + Endpoint.UserAndHost + " for LFS failed: " + OutError;
		return false;
	}
	return true;
}

bool FGitSshCredentialProvider::Fill(const std::string& Url, FGitCredential& OutCredential, std::string& OutError)
{
	if (NowSeconds() >= SkipSshUntil)
	{
		// "upload" is the access that covers locking.
		bool bRefused = false;
		if (AskServer("upload", OutCredential, LastSshError, bRefused))
		{
			return true;
		}
		// People who may only read the repository can still see who holds which lock.
		std::string ReadError;
		bool bReadRefused = false;
		if (bRefused && AskServer("download", OutCredential, ReadError, bReadRefused))
		{
			OutCredential.bReadOnly = true;
			Log(ELogLevel::Verbose, "Read-only LFS access: " + LastSshError);
			return true;
		}
		SkipSshUntil = NowSeconds() + SshRetrySeconds;
		Log(ELogLevel::Verbose, LastSshError + ". Trying the git credential helper.");
	}
	std::string HelperError;
	if (Fallback && Fallback->Fill(Url, OutCredential, HelperError))
	{
		return true;
	}
	if (!HelperError.empty())
	{
		Log(ELogLevel::Verbose, HelperError);
	}
	OutError = LastSshError + (Fallback ? " (and the git credential helper has no credentials for it)" : "");
	return false;
}

void FGitSshCredentialProvider::Approve(const FGitCredential& Credential)
{
	if (!Credential.bFromSsh && Fallback)
	{
		Fallback->Approve(Credential);
	}
}

void FGitSshCredentialProvider::Reject(const FGitCredential& Credential)
{
	if (Credential.bFromSsh)
	{
		SkipSshUntil = NowSeconds() + SshRetrySeconds; // the next Fill asks the credential helper
		LastSshError = "the server didn't accept the LFS access it gave to " + Endpoint.UserAndHost + " over SSH";
	}
	else if (Fallback)
	{
		Fallback->Reject(Credential);
	}
}

std::shared_ptr<IGitCredentialProvider> CreateGitCredentialProvider(std::shared_ptr<const FGitRepository> Repository, const FGitLfsSshEndpoint& SshEndpoint)
{
	std::shared_ptr<IGitCredentialProvider> Helper = std::make_shared<FGitCommandCredentialProvider>(Repository);
	if (!SshEndpoint.IsSet())
	{
		return Helper;
	}
	return std::make_shared<FGitSshCredentialProvider>(std::move(Repository), SshEndpoint, std::move(Helper));
}
