#pragma once

#include "GitUnrealCommon.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

class FGitRepository;

/** Where an SSH remote's LFS server is asked for access. Not set for HTTP(S) endpoints. */
struct FGitLfsSshEndpoint
{
	/** "git@host" or "host". */
	std::string UserAndHost;
	/** Empty for the default port. */
	std::string Port;
	/** The repository as the SSH server knows it. */
	std::string Path;

	bool IsSet() const { return !UserAndHost.empty(); }
};

/** One credential in git's credential-helper format, or temporary access given by an SSH server. */
struct GITUNREALCORE_API FGitCredential
{
	std::string Protocol;
	std::string Host;
	std::string Path;
	std::string Username;
	std::string Password;

	/** From `git-lfs-authenticate` over SSH. Such access is temporary and never goes to a credential helper. */
	bool bFromSsh = false;
	/** bFromSsh: the server gave read access only: locks can be listed, not taken or released. */
	bool bReadOnly = false;
	/** bFromSsh: the headers to send with each request. */
	std::vector<std::pair<std::string, std::string>> Headers;
	/** bFromSsh: the LFS endpoint to use instead of the configured one. Empty: the configured one. */
	std::string EndpointUrl;
	/** bFromSsh: when it expires, on the GitUnreal::NowSeconds clock. 0 when the server didn't say. */
	double ExpiresAt = 0.0;

	/** The headers that authenticate a request: Headers, or basic authentication. */
	std::vector<std::pair<std::string, std::string>> GetRequestHeaders() const;

	bool IsValid() const { return !Username.empty() || !Password.empty(); }

	/** "Basic <base64>" for an Authorization header (UTF-8, as git-lfs encodes it). */
	std::string ToBasicAuthHeader() const;

	/** The key=value lines git credential reads, ending with a blank line. Includes the password if set. */
	std::string ToHelperInput() const;

	/** Parses key=value lines from `git credential fill`. Unknown keys are ignored. */
	static FGitCredential ParseHelperOutput(const std::string& Output);

	/**
	 * The credential request for a URL, as git-lfs builds it: protocol and host always, the URL's user
	 * name if it has one, and the path only when bUseHttpPath (credential.useHttpPath) is set.
	 */
	static FGitCredential ForUrl(const std::string& Url, bool bUseHttpPath);
};

/** Where the lock client gets credentials. The real one asks git; tests use a fake. */
class IGitCredentialProvider
{
public:
	virtual ~IGitCredentialProvider() = default;

	/** Gets credentials for Url. May show a sign-in window (Git Credential Manager). Blocking. */
	virtual bool Fill(const std::string& Url, FGitCredential& OutCredential, std::string& OutError) = 0;

	/** Tells the helper the credential worked, so it can store it. */
	virtual void Approve(const FGitCredential& Credential) = 0;

	/** Tells the helper the credential was rejected, so it can forget it. */
	virtual void Reject(const FGitCredential& Credential) = 0;
};

/** Credentials from `git credential fill/approve/reject`, honouring credential.useHttpPath like git-lfs. */
class GITUNREALCORE_API FGitCommandCredentialProvider : public IGitCredentialProvider
{
public:
	explicit FGitCommandCredentialProvider(std::shared_ptr<const FGitRepository> InRepository);

	bool Fill(const std::string& Url, FGitCredential& OutCredential, std::string& OutError) override;
	void Approve(const FGitCredential& Credential) override;
	void Reject(const FGitCredential& Credential) override;

private:
	std::shared_ptr<const FGitRepository> Repository;
};

/**
 * Access for repositories whose remote uses SSH, as git-lfs gets it: `ssh <host> git-lfs-authenticate <path>
 * upload` returns the headers (and maybe the endpoint) to use for a while. When the server refuses that,
 * `download` is tried, for read-only access. When SSH fails altogether, the fallback (the credential helper)
 * is asked instead. The lock client never calls it from two threads at once.
 */
class GITUNREALCORE_API FGitSshCredentialProvider : public IGitCredentialProvider
{
public:
	FGitSshCredentialProvider(std::shared_ptr<const FGitRepository> InRepository, const FGitLfsSshEndpoint& InEndpoint, std::shared_ptr<IGitCredentialProvider> InFallback);

	bool Fill(const std::string& Url, FGitCredential& OutCredential, std::string& OutError) override;
	void Approve(const FGitCredential& Credential) override;
	void Reject(const FGitCredential& Credential) override;

	/** Reads the JSON reply of `git-lfs-authenticate`. Now is the time it was asked, for the expiry. */
	static bool ParseReply(const std::string& Json, double Now, FGitCredential& OutCredential, std::string& OutError);

private:
	/** Operation is "upload" or "download". bOutRefused: ssh got through, and the server said no. */
	bool AskServer(const char* Operation, FGitCredential& OutCredential, std::string& OutError, bool& bOutRefused);

	std::shared_ptr<const FGitRepository> Repository;
	FGitLfsSshEndpoint Endpoint;
	std::shared_ptr<IGitCredentialProvider> Fallback;
	/** Don't ask over SSH before this time (NowSeconds): it just failed, or its answer was rejected. */
	double SkipSshUntil = 0.0;
	/** Why, for errors reported until then. */
	std::string LastSshError;
};

/** The provider for a repository: the credential helper, with SSH first when the endpoint came from an SSH URL. */
GITUNREALCORE_API std::shared_ptr<IGitCredentialProvider> CreateGitCredentialProvider(std::shared_ptr<const FGitRepository> Repository, const FGitLfsSshEndpoint& SshEndpoint);
