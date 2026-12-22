#pragma once

#include "GitUnrealCommon.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

struct FGitHttpRequest
{
	std::string Verb;
	std::string Url;
	std::vector<std::pair<std::string, std::string>> Headers;
	/** UTF-8. */
	std::string Body;
	double TimeoutSeconds = 60.0;
};

struct FGitHttpResponse
{
	/** HTTP status, 0 when no response arrived (connection, TLS or timeout failure). */
	int Status = 0;
	/** UTF-8. */
	std::string Body;
	std::string ContentType;
	/** Retry-After in seconds, 0 when absent. */
	double RetryAfterSeconds = 0.0;
	/** Transport error for Status 0. */
	std::string Error;
};

/**
 * Blocking HTTP transport. Thread-safe: called from several worker threads at once.
 * Implementations must not follow redirects (from an LFS API a redirect means "sign in"; the lock client
 * also treats an HTML page as that) and must never add credentials of their own (no Windows integrated auth).
 */
class IGitHttpTransport
{
public:
	virtual ~IGitHttpTransport() = default;
	virtual FGitHttpResponse Send(const FGitHttpRequest& Request) = 0;
	virtual const char* GetName() const = 0;
};

/**
 * The transport for this platform: WinHTTP on Windows (Windows TLS, system proxy and certificate store).
 *
 * Why not OpenSSL-based clients (libcurl, Unreal's HTTP module): some networks reset their TLS handshakes
 * while Windows TLS and git-lfs (Go TLS) work. See Docs/Core.md.
 */
GITUNREALCORE_API std::shared_ptr<IGitHttpTransport> CreateDefaultGitHttpTransport();
