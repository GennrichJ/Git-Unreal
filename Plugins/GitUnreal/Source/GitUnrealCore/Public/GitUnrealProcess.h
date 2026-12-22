#pragma once

#include "GitUnrealCommon.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

/** One child process to run. Arguments are passed separately and quoted for the platform. */
struct FGitProcessRequest
{
	/** Full path to the executable (for example git.exe). */
	std::string Executable;

	/** Arguments, one per entry. Keep file paths out of it: pass them through a pathspec file or stdin (see FGitRepository). */
	std::vector<std::string> Arguments;

	/** Working directory for the child. Empty means the current directory. */
	std::string WorkingDirectory;

	/** Environment variables set (or, with an empty value, removed) for the child, on top of ours. */
	std::vector<std::pair<std::string, std::string>> Environment;

	/** Bytes written to the child's stdin on a separate thread, then stdin is closed. Empty closes stdin at once. */
	std::vector<uint8_t> StdIn;

	/** Kill the child (and its children) after this many seconds. 0 means no limit. */
	double TimeoutSeconds = 0.0;

	/**
	 * When set, stdout is streamed into this file instead of memory (for file contents that can be
	 * gigabytes). The file is replaced. FGitProcessResult::StdOut stays empty.
	 */
	std::string StdOutFile;
};

struct FGitProcessResult
{
	/** False when the process could not be started at all (missing executable, bad working directory). */
	bool bLaunched = false;

	/** True when the process was killed: it ran past TimeoutSeconds (or a test's fault killed it). */
	bool bTimedOut = false;

	/** True when StdOutFile could not be created or written. */
	bool bOutputFileFailed = false;

	/** Process exit code. Only meaningful when bLaunched and not bTimedOut. */
	int ExitCode = -1;

	/** Raw stdout. Kept as bytes so NUL-separated output (-z) survives. */
	std::vector<uint8_t> StdOut;

	/** Raw stderr. git prints warnings here even on success, so never treat non-empty stderr as failure. */
	std::vector<uint8_t> StdErr;

	double DurationSeconds = 0.0;

	/** The command line as launched, for logs. */
	std::string CommandLine;

	bool Succeeded() const { return bLaunched && !bTimedOut && !bOutputFileFailed && ExitCode == 0; }

	/** stdout as text (UTF-8). */
	GITUNREALCORE_API std::string StdOutString() const;

	/** stderr as text (UTF-8), trimmed. */
	GITUNREALCORE_API std::string StdErrString() const;

	/** A one-line description of a failure, for logs and error messages. */
	GITUNREALCORE_API std::string Describe() const;
};

/** A fault for tests to inject into a process run (see FGitProcess::SetFaultHook). */
struct FGitProcessFault
{
	/** Kill the process and its children this many seconds after it starts, as a timeout would. Negative: don't. */
	double KillAfterSeconds = -1.0;

	/** Let the process finish, then report it as failed: the work was done but the answer was lost. */
	bool bFailAfterExit = false;
};

using FGitProcessFaultHook = std::function<FGitProcessFault(const std::vector<std::string>& Arguments)>;

class GITUNREALCORE_API FGitProcess
{
public:
	/**
	 * Fault injection for tests: Hook is asked about every process that starts (by its arguments) and returns
	 * the fault to apply, if any. Pass nullptr to remove it. Never set outside tests.
	 */
	static void SetFaultHook(FGitProcessFaultHook Hook);

	/** Runs the process to completion (or timeout). Safe to call from any thread. Blocks the caller. */
	static FGitProcessResult Run(const FGitProcessRequest& Request);

	/** Quotes one argument so the child sees it unchanged (CommandLineToArgvW / MSVC runtime rules, which Git for Windows follows). */
	static std::string QuoteArgumentWindows(const std::string& Argument);

	/** Joins and quotes arguments into one command-line string. */
	static std::string BuildParameterString(const std::vector<std::string>& Arguments);
};
