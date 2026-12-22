#pragma once

// Shared helpers for the GitUnreal core. The core is plain C++20 with no Unreal dependency, so it builds both
// inside the Unreal plugin (as the GitUnrealCore module) and on its own with CMake (tests, the gitunreal CLI,
// GitHub Actions). All strings are UTF-8 std::string; paths use '/' separators.

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

// Unreal's build defines GITUNREALCORE_API as DLLEXPORT or DLLIMPORT, macros from Unreal's platform headers,
// which the core's own files don't include. The CMake build links statically and leaves it empty.
#if defined(_MSC_VER)
#ifndef DLLEXPORT
#define DLLEXPORT __declspec(dllexport)
#endif
#ifndef DLLIMPORT
#define DLLIMPORT __declspec(dllimport)
#endif
#endif
#if defined(_MSC_VER) && defined(GITUNREALCORE_API)
// Unreal build: exported classes hold std members (C4251) or derive from plain interfaces (C4275). Every
// module of the editor is built with the same compiler and runtime, which is the case these warnings are for.
#pragma warning(disable : 4251 4275)
#endif
#ifndef GITUNREALCORE_API
#define GITUNREALCORE_API
#endif

namespace GitUnreal
{
	// ---- Logging. The Unreal module forwards these to UE_LOG; the CLI and tests print them. ----

	enum class ELogLevel : uint8_t
	{
		Verbose,
		Info,
		Warning,
		Error,
	};

	using FLogSink = std::function<void(ELogLevel Level, const std::string& Message)>;

	/** Replaces the log sink (thread-safe). Null drops messages. The default prints warnings and errors to stderr. */
	GITUNREALCORE_API void SetLogSink(FLogSink Sink);
	/** Credentials in URLs are removed (see RedactUrls). */
	GITUNREALCORE_API void Log(ELogLevel Level, const std::string& Message);

	// ---- Text ----

	GITUNREALCORE_API std::string Trim(const std::string& Text);
	GITUNREALCORE_API std::string TrimEnd(const std::string& Text);
	GITUNREALCORE_API bool StartsWith(const std::string& Text, const std::string& Prefix);
	GITUNREALCORE_API bool EndsWith(const std::string& Text, const std::string& Suffix);
	GITUNREALCORE_API bool Contains(const std::string& Text, const std::string& Part);
	/** ASCII lowercase (paths and keys; enough for case-insensitive lock matching on ASCII names). */
	GITUNREALCORE_API std::string ToLowerAscii(const std::string& Text);
	GITUNREALCORE_API bool EqualsIgnoreCaseAscii(const std::string& A, const std::string& B);
	/** Splits on Separator. Empty items are kept unless bSkipEmpty. */
	GITUNREALCORE_API std::vector<std::string> Split(const std::string& Text, char Separator, bool bSkipEmpty = false);
	/** Splits on \n, dropping \r and empty lines. */
	GITUNREALCORE_API std::vector<std::string> SplitLines(const std::string& Text);
	/** Splits on runs of spaces and tabs. */
	GITUNREALCORE_API std::vector<std::string> SplitWhitespace(const std::string& Text);
	GITUNREALCORE_API std::string Join(const std::vector<std::string>& Items, const std::string& Separator);
	GITUNREALCORE_API std::string ReplaceAll(std::string Text, const std::string& From, const std::string& To);
	/** Removes user names and passwords from the URLs in Text (they can be access tokens), for logs and messages. */
	GITUNREALCORE_API std::string RedactUrls(const std::string& Text);
	/** The text before the first newline. */
	GITUNREALCORE_API std::string FirstLine(const std::string& Text);
	/** Parses a decimal integer; Fallback when Text isn't one. Never throws. */
	GITUNREALCORE_API int64_t ParseInt(const std::string& Text, int64_t Fallback = 0);
	/** printf-style formatting into a std::string. */
	GITUNREALCORE_API std::string Format(const char* Pattern, ...);
	GITUNREALCORE_API std::string ToString(const std::vector<uint8_t>& Bytes);
	GITUNREALCORE_API std::vector<uint8_t> ToBytes(const std::string& Text);
	GITUNREALCORE_API std::string Base64Encode(const std::string& Bytes);
	/** 22 characters from [A-Za-z0-9_-], random (for folder names). */
	GITUNREALCORE_API std::string RandomId();

#ifdef _WIN32
	GITUNREALCORE_API std::wstring Utf8ToWide(const std::string& Text);
	GITUNREALCORE_API std::string WideToUtf8(const std::wstring& Text);
#endif

	// ---- Paths and files (UTF-8 paths, '/' or '\' accepted) ----

	/** '\' to '/', no trailing '/' (except a drive root such as "C:/"). */
	GITUNREALCORE_API std::string NormalizePath(const std::string& Path);
	GITUNREALCORE_API std::string JoinPath(const std::string& A, const std::string& B);
	GITUNREALCORE_API std::string GetFileName(const std::string& Path);
	GITUNREALCORE_API std::string GetParentPath(const std::string& Path);
	/** Absolute, normalized path. */
	GITUNREALCORE_API std::string AbsolutePath(const std::string& Path);
	/** Same file on this platform (case-insensitive on Windows). Both should be normalized. */
	GITUNREALCORE_API bool SamePath(const std::string& A, const std::string& B);

	GITUNREALCORE_API bool FileExists(const std::string& Path);
	GITUNREALCORE_API bool DirectoryExists(const std::string& Path);
	GITUNREALCORE_API bool ReadFileBytes(const std::string& Path, std::vector<uint8_t>& OutBytes);
	GITUNREALCORE_API bool ReadFileText(const std::string& Path, std::string& OutText);
	/** Creates parent folders. Replaces the file. */
	GITUNREALCORE_API bool WriteFileText(const std::string& Path, const std::string& Text);
	GITUNREALCORE_API bool MakeDirectories(const std::string& Path);
	/** Deletes a file, clearing its read-only flag first. True if it's gone (or never existed). */
	GITUNREALCORE_API bool RemoveFile(const std::string& Path);
	/** Deletes a folder tree, clearing read-only flags. True if it's gone. */
	GITUNREALCORE_API bool DeleteDirectoryTree(const std::string& Path);
	/** Copies a file, creating the destination's folders. Replaces the destination. */
	GITUNREALCORE_API bool CopyFileTo(const std::string& From, const std::string& To);
	/** Renames or moves, replacing the destination. */
	GITUNREALCORE_API bool MoveFileTo(const std::string& From, const std::string& To);
	GITUNREALCORE_API bool IsReadOnly(const std::string& Path);
	GITUNREALCORE_API bool SetReadOnly(const std::string& Path, bool bReadOnly);
	GITUNREALCORE_API int64_t FileSize(const std::string& Path);
	/** All files under Folder (recursive) whose name equals Name, or every file if Name is empty. */
	GITUNREALCORE_API std::vector<std::string> FindFiles(const std::string& Folder, const std::string& Name = std::string());

	// ---- Environment and time ----

	GITUNREALCORE_API std::string GetEnv(const std::string& Name);
	GITUNREALCORE_API void SetEnv(const std::string& Name, const std::string& Value);
	/** Seconds on a monotonic clock. */
	GITUNREALCORE_API double NowSeconds();
	GITUNREALCORE_API void SleepSeconds(double Seconds);
	/** Local time as yyyymmdd-hhmmss (for backup folder names). */
	GITUNREALCORE_API std::string LocalTimestamp();

	// ---- Path sets ----

	/**
	 * Orders repository paths ignoring ASCII case. Path sets and maps use it so that a case-only difference
	 * still counts as the same file, as it is on Windows and Mac. The guards that use them (refuse to
	 * overwrite, refuse to unlock) then err on the safe side.
	 */
	struct FPathLess
	{
		GITUNREALCORE_API bool operator()(const std::string& A, const std::string& B) const;
	};
}

/** A set of repository-relative paths, case ignored (see GitUnreal::FPathLess). */
using FGitPathSet = std::set<std::string, GitUnreal::FPathLess>;

/** A map keyed by repository-relative paths, case ignored. */
template<typename ValueType>
using TGitPathMap = std::map<std::string, ValueType, GitUnreal::FPathLess>;
