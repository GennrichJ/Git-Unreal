#include "GitUnrealProcess.h"

#include "GitUnrealWindows.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

std::string FGitProcessResult::StdOutString() const
{
	return GitUnreal::ToString(StdOut);
}

std::string FGitProcessResult::StdErrString() const
{
	return GitUnreal::Trim(GitUnreal::ToString(StdErr));
}

std::string FGitProcessResult::Describe() const
{
	using namespace GitUnreal;
	if (!bLaunched)
	{
		return "could not start: " + CommandLine;
	}
	if (bTimedOut)
	{
		return Format("timed out after %.1f s: ", DurationSeconds) + CommandLine;
	}
	if (bOutputFileFailed)
	{
		return "could not write the output file: " + CommandLine;
	}
	std::string Err = RedactUrls(StdErrString());
	if (Contains(Err, "index.lock") && Contains(Err, "File exists"))
	{
		// Left behind by a git process that was killed (or a crash). It may also belong to a git command
		// running right now, so it's never deleted automatically.
		return Format("exit code %d: ", ExitCode) + CommandLine
			+ " -> another git process seems to be using this repository (.git/index.lock exists). If none is running, for example after a crash, delete .git/index.lock and try again.";
	}
	const size_t LastNewLine = Err.find_last_of('\n');
	if (LastNewLine != std::string::npos)
	{
		// Keep the last line: git prints warnings first and the fatal error last.
		Err = Trim(Err.substr(LastNewLine + 1));
	}
	return Format("exit code %d: ", ExitCode) + CommandLine + (Err.empty() ? std::string() : " -> " + Err);
}

std::string FGitProcess::QuoteArgumentWindows(const std::string& Argument)
{
	bool bNeedsQuotes = Argument.empty();
	for (char C : Argument)
	{
		if (C == ' ' || C == '\t' || C == '\n' || C == '\v' || C == '"')
		{
			bNeedsQuotes = true;
			break;
		}
	}
	if (!bNeedsQuotes)
	{
		return Argument;
	}

	std::string Out;
	Out.reserve(Argument.size() + 8);
	Out.push_back('"');
	size_t Backslashes = 0;
	for (char C : Argument)
	{
		if (C == '\\')
		{
			++Backslashes;
			continue;
		}
		if (C == '"')
		{
			// Backslashes before a quote are doubled, and the quote itself is escaped.
			Out.append(Backslashes * 2 + 1, '\\');
			Out.push_back('"');
		}
		else
		{
			Out.append(Backslashes, '\\');
			Out.push_back(C);
		}
		Backslashes = 0;
	}
	// Backslashes before the closing quote are doubled so they don't escape it.
	Out.append(Backslashes * 2, '\\');
	Out.push_back('"');
	return Out;
}

std::string FGitProcess::BuildParameterString(const std::vector<std::string>& Arguments)
{
	std::string Out;
	for (const std::string& Argument : Arguments)
	{
		if (!Out.empty())
		{
			Out.push_back(' ');
		}
		Out += QuoteArgumentWindows(Argument);
	}
	return Out;
}

namespace
{
	std::mutex& ProcessFaultMutex()
	{
		static std::mutex Mutex;
		return Mutex;
	}

	FGitProcessFaultHook& ProcessFaultHookRef()
	{
		static FGitProcessFaultHook Hook;
		return Hook;
	}

	FGitProcessFault ProcessFaultFor(const std::vector<std::string>& Arguments)
	{
		std::lock_guard<std::mutex> Lock(ProcessFaultMutex());
		return ProcessFaultHookRef() ? ProcessFaultHookRef()(Arguments) : FGitProcessFault();
	}

#ifdef _WIN32
	/** Our environment with the request's changes applied, as a CreateProcessW block (sorted, case-insensitive names). */
	std::wstring ProcessEnvironmentBlock(const std::vector<std::pair<std::string, std::string>>& Changes)
	{
		struct FLess
		{
			bool operator()(const std::wstring& A, const std::wstring& B) const { return _wcsicmp(A.c_str(), B.c_str()) < 0; }
		};
		std::map<std::wstring, std::wstring, FLess> Variables;
		if (wchar_t* Strings = GetEnvironmentStringsW())
		{
			for (const wchar_t* Entry = Strings; *Entry; Entry += wcslen(Entry) + 1)
			{
				const std::wstring Item(Entry);
				const size_t Equals = Item.find(L'=', 1); // names like "=C:" start with '='
				if (Equals != std::wstring::npos)
				{
					Variables[Item.substr(0, Equals)] = Item.substr(Equals + 1);
				}
			}
			FreeEnvironmentStringsW(Strings);
		}
		for (const std::pair<std::string, std::string>& Change : Changes)
		{
			const std::wstring Name = GitUnreal::Utf8ToWide(Change.first);
			if (Change.second.empty())
			{
				Variables.erase(Name);
			}
			else
			{
				Variables[Name] = GitUnreal::Utf8ToWide(Change.second);
			}
		}
		std::wstring Block;
		for (const auto& Variable : Variables)
		{
			Block += Variable.first + L"=" + Variable.second;
			Block.push_back(L'\0');
		}
		Block.push_back(L'\0');
		return Block;
	}

	void ProcessCloseHandle(HANDLE& Handle)
	{
		if (Handle && Handle != INVALID_HANDLE_VALUE)
		{
			CloseHandle(Handle);
		}
		Handle = nullptr;
	}

	/** Reads a pipe to the end, into Out or (when File is set) into the file. */
	void ProcessReadPipe(HANDLE Pipe, std::vector<uint8_t>& Out, FILE* File, bool& bFileFailed, std::atomic<bool>& bDone)
	{
		std::vector<uint8_t> Buffer(64 * 1024);
		while (true)
		{
			DWORD Read = 0;
			if (!ReadFile(Pipe, Buffer.data(), static_cast<DWORD>(Buffer.size()), &Read, nullptr) || Read == 0)
			{
				break; // EOF (every writer closed), or cancelled
			}
			if (File)
			{
				bFileFailed |= std::fwrite(Buffer.data(), 1, Read, File) != Read;
			}
			else
			{
				Out.insert(Out.end(), Buffer.data(), Buffer.data() + Read);
			}
		}
		bDone = true;
	}
#endif
}

void FGitProcess::SetFaultHook(FGitProcessFaultHook Hook)
{
	std::lock_guard<std::mutex> Lock(ProcessFaultMutex());
	ProcessFaultHookRef() = std::move(Hook);
}

#ifdef _WIN32

FGitProcessResult FGitProcess::Run(const FGitProcessRequest& Request)
{
	using namespace GitUnreal;

	FGitProcessResult Result;
	const std::string Parameters = BuildParameterString(Request.Arguments);
	Result.CommandLine = RedactUrls(GetFileName(Request.Executable) + " " + Parameters); // only for messages

	// Pipes: the child's ends are inheritable, ours are not. Only the child's three ends are passed to it
	// (PROC_THREAD_ATTRIBUTE_HANDLE_LIST): with several processes starting at once on different threads,
	// a child that inherited another child's pipe would keep it open, and that pipe would never reach EOF.
	SECURITY_ATTRIBUTES Inheritable{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
	HANDLE OutRead = nullptr, OutWrite = nullptr, ErrRead = nullptr, ErrWrite = nullptr, InRead = nullptr, InWrite = nullptr;
	if (!CreatePipe(&OutRead, &OutWrite, &Inheritable, 0) || !CreatePipe(&ErrRead, &ErrWrite, &Inheritable, 0) || !CreatePipe(&InRead, &InWrite, &Inheritable, 0))
	{
		Log(ELogLevel::Error, "Could not create pipes for: " + Result.CommandLine);
		for (HANDLE* Handle : { &OutRead, &OutWrite, &ErrRead, &ErrWrite, &InRead, &InWrite })
		{
			ProcessCloseHandle(*Handle);
		}
		return Result;
	}
	SetHandleInformation(OutRead, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(ErrRead, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(InWrite, HANDLE_FLAG_INHERIT, 0);

	HANDLE ChildHandles[3] = { InRead, OutWrite, ErrWrite };
	SIZE_T AttributeSize = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &AttributeSize);
	std::vector<uint8_t> AttributeStorage(AttributeSize);
	LPPROC_THREAD_ATTRIBUTE_LIST Attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(AttributeStorage.data());
	const bool bAttributes = InitializeProcThreadAttributeList(Attributes, 1, 0, &AttributeSize)
		&& UpdateProcThreadAttribute(Attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, ChildHandles, sizeof(ChildHandles), nullptr, nullptr);

	STARTUPINFOEXW Startup{};
	Startup.StartupInfo.cb = sizeof(Startup);
	Startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	Startup.StartupInfo.hStdInput = InRead;
	Startup.StartupInfo.hStdOutput = OutWrite;
	Startup.StartupInfo.hStdError = ErrWrite;
	Startup.lpAttributeList = bAttributes ? Attributes : nullptr;

	std::wstring CommandLine = Utf8ToWide(QuoteArgumentWindows(Request.Executable) + " " + Parameters);
	std::wstring Environment = ProcessEnvironmentBlock(Request.Environment);
	const std::wstring Executable = Utf8ToWide(Request.Executable);
	const std::wstring WorkingDirectory = Utf8ToWide(Request.WorkingDirectory);

	// The child starts suspended and joins a job before it runs, so a kill takes its children (git-lfs,
	// hooks, remote helpers) with it.
	HANDLE Job = CreateJobObjectW(nullptr, nullptr);
	PROCESS_INFORMATION Process{};
	const double StartTime = NowSeconds();
	const BOOL bCreated = bAttributes && CreateProcessW(
		Executable.c_str(),
		&CommandLine[0],
		nullptr,
		nullptr,
		TRUE,
		EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
		&Environment[0],
		WorkingDirectory.empty() ? nullptr : WorkingDirectory.c_str(),
		&Startup.StartupInfo,
		&Process);
	if (bAttributes)
	{
		DeleteProcThreadAttributeList(Attributes);
	}

	// The child has its own copies of its ends now. Closing ours means a write to its stdin fails instead of
	// blocking forever if it exits without reading, and our reads reach EOF when it (and its children) exit.
	ProcessCloseHandle(InRead);
	ProcessCloseHandle(OutWrite);
	ProcessCloseHandle(ErrWrite);

	if (!bCreated)
	{
		ProcessCloseHandle(OutRead);
		ProcessCloseHandle(ErrRead);
		ProcessCloseHandle(InWrite);
		ProcessCloseHandle(Job);
		Result.DurationSeconds = NowSeconds() - StartTime;
		return Result;
	}
	if (Job)
	{
		AssignProcessToJobObject(Job, Process.hProcess);
	}
	ResumeThread(Process.hThread);
	ProcessCloseHandle(Process.hThread);
	Result.bLaunched = true;
	const FGitProcessFault Fault = ProcessFaultFor(Request.Arguments);

	// stdin on its own thread: a child that writes a lot before it finishes reading its input would
	// otherwise deadlock against us (both sides blocked on full pipes).
	std::thread StdInWriter;
	if (!Request.StdIn.empty())
	{
		HANDLE Pipe = InWrite;
		InWrite = nullptr;
		StdInWriter = std::thread([Pipe, &Request]()
		{
			size_t Offset = 0;
			while (Offset < Request.StdIn.size())
			{
				DWORD Written = 0;
				const DWORD Chunk = static_cast<DWORD>(std::min<size_t>(Request.StdIn.size() - Offset, size_t(1) << 20));
				if (!WriteFile(Pipe, Request.StdIn.data() + Offset, Chunk, &Written, nullptr) || Written == 0)
				{
					break; // the child closed its stdin or exited
				}
				Offset += Written;
			}
			CloseHandle(Pipe);
		});
	}
	else
	{
		ProcessCloseHandle(InWrite);
	}

	FILE* OutFile = nullptr;
	if (!Request.StdOutFile.empty())
	{
		if (_wfopen_s(&OutFile, Utf8ToWide(Request.StdOutFile).c_str(), L"wb") != 0)
		{
			OutFile = nullptr;
		}
		Result.bOutputFileFailed = OutFile == nullptr;
	}
	bool bOutFileFailed = false;
	bool bErrFileFailed = false;
	std::atomic<bool> bOutDone{ false };
	std::atomic<bool> bErrDone{ false };
	std::thread OutReader([&]() { ProcessReadPipe(OutRead, Result.StdOut, OutFile, bOutFileFailed, bOutDone); });
	std::thread ErrReader([&]() { ProcessReadPipe(ErrRead, Result.StdErr, nullptr, bErrFileFailed, bErrDone); });

	while (WaitForSingleObject(Process.hProcess, 10) == WAIT_TIMEOUT)
	{
		const double Elapsed = NowSeconds() - StartTime;
		const bool bFaultKill = Fault.KillAfterSeconds >= 0.0 && Elapsed >= Fault.KillAfterSeconds;
		if (bFaultKill || (Request.TimeoutSeconds > 0.0 && Elapsed > Request.TimeoutSeconds))
		{
			if (bFaultKill)
			{
				Log(ELogLevel::Warning, "Fault injection: killing " + Result.CommandLine);
			}
			// On Windows a killed process's exit code is whatever we pass here, so the result is marked by
			// bTimedOut, never by the exit code.
			if (!Job || !TerminateJobObject(Job, 1))
			{
				TerminateProcess(Process.hProcess, 1);
			}
			WaitForSingleObject(Process.hProcess, 5000);
			Result.bTimedOut = true;
			break;
		}
	}

	// The readers stop at EOF, which comes once every process holding the pipe has exited. A background
	// process git left behind (auto gc) could hold it open, so after a grace period stop waiting.
	const double ExitTime = NowSeconds();
	while ((!bOutDone || !bErrDone) && NowSeconds() - ExitTime < 10.0)
	{
		SleepSeconds(0.002);
	}
	if (!bOutDone)
	{
		CancelSynchronousIo(OutReader.native_handle());
	}
	if (!bErrDone)
	{
		CancelSynchronousIo(ErrReader.native_handle());
	}
	OutReader.join();
	ErrReader.join();
	if (StdInWriter.joinable())
	{
		StdInWriter.join();
	}
	ProcessCloseHandle(OutRead);
	ProcessCloseHandle(ErrRead);
	if (OutFile)
	{
		Result.bOutputFileFailed |= bOutFileFailed;
		Result.bOutputFileFailed |= std::fclose(OutFile) != 0;
	}

	if (!Result.bTimedOut)
	{
		DWORD ExitCode = 1;
		GetExitCodeProcess(Process.hProcess, &ExitCode);
		Result.ExitCode = static_cast<int>(ExitCode);
	}
	ProcessCloseHandle(Process.hProcess);
	ProcessCloseHandle(Job);

	if (Fault.bFailAfterExit && !Result.bTimedOut)
	{
		Log(ELogLevel::Warning, Format("Fault injection: reporting failure after %s finished (exit %d)", Result.CommandLine.c_str(), Result.ExitCode));
		Result.ExitCode = 128;
		const std::string Lost = "\nfatal: the connection was lost (fault injection)\n";
		Result.StdErr.insert(Result.StdErr.end(), Lost.begin(), Lost.end());
	}
	Result.DurationSeconds = NowSeconds() - StartTime;
	Log(ELogLevel::Verbose, Format("%.1f ms, exit %d: %s", Result.DurationSeconds * 1000.0, Result.ExitCode, Result.CommandLine.c_str()));
	return Result;
}

#else
#error GitUnreal's core runs on Windows for now; Mac and Linux process support is still to come.
#endif
