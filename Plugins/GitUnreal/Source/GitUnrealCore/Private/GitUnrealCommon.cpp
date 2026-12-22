#include "GitUnrealCommon.h"

#include "GitUnrealWindows.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <thread>

namespace GitUnreal
{
	namespace
	{
		std::mutex& LogMutex()
		{
			static std::mutex Mutex;
			return Mutex;
		}

		FLogSink& LogSinkRef()
		{
			static FLogSink Sink = [](ELogLevel Level, const std::string& Message)
			{
				if (Level >= ELogLevel::Warning)
				{
					std::fprintf(stderr, "%s: %s\n", Level == ELogLevel::Error ? "error" : "warning", Message.c_str());
				}
			};
			return Sink;
		}

		std::filesystem::path FsPath(const std::string& Path)
		{
#ifdef _WIN32
			return std::filesystem::path(Utf8ToWide(Path));
#else
			return std::filesystem::path(Path);
#endif
		}

		std::string FromFsPath(const std::filesystem::path& Path)
		{
#ifdef _WIN32
			return NormalizePath(WideToUtf8(Path.wstring()));
#else
			return NormalizePath(Path.string());
#endif
		}

		bool CommonIsSpace(char C)
		{
			return C == ' ' || C == '\t' || C == '\r' || C == '\n' || C == '\v' || C == '\f';
		}
	}

	void SetLogSink(FLogSink Sink)
	{
		std::lock_guard<std::mutex> Lock(LogMutex());
		LogSinkRef() = std::move(Sink);
	}

	void Log(ELogLevel Level, const std::string& Message)
	{
		FLogSink Sink;
		{
			std::lock_guard<std::mutex> Lock(LogMutex());
			Sink = LogSinkRef();
		}
		if (Sink)
		{
			Sink(Level, RedactUrls(Message));
		}
	}

	std::string Trim(const std::string& Text)
	{
		size_t Start = 0;
		while (Start < Text.size() && CommonIsSpace(Text[Start]))
		{
			++Start;
		}
		size_t End = Text.size();
		while (End > Start && CommonIsSpace(Text[End - 1]))
		{
			--End;
		}
		return Text.substr(Start, End - Start);
	}

	std::string TrimEnd(const std::string& Text)
	{
		size_t End = Text.size();
		while (End > 0 && CommonIsSpace(Text[End - 1]))
		{
			--End;
		}
		return Text.substr(0, End);
	}

	bool StartsWith(const std::string& Text, const std::string& Prefix)
	{
		return Text.size() >= Prefix.size() && Text.compare(0, Prefix.size(), Prefix) == 0;
	}

	bool EndsWith(const std::string& Text, const std::string& Suffix)
	{
		return Text.size() >= Suffix.size() && Text.compare(Text.size() - Suffix.size(), Suffix.size(), Suffix) == 0;
	}

	bool Contains(const std::string& Text, const std::string& Part)
	{
		return Text.find(Part) != std::string::npos;
	}

	std::string ToLowerAscii(const std::string& Text)
	{
		std::string Out = Text;
		for (char& C : Out)
		{
			if (C >= 'A' && C <= 'Z')
			{
				C = static_cast<char>(C - 'A' + 'a');
			}
		}
		return Out;
	}

	bool EqualsIgnoreCaseAscii(const std::string& A, const std::string& B)
	{
		return A.size() == B.size() && ToLowerAscii(A) == ToLowerAscii(B);
	}

	std::vector<std::string> Split(const std::string& Text, char Separator, bool bSkipEmpty)
	{
		std::vector<std::string> Out;
		size_t Start = 0;
		while (true)
		{
			const size_t End = Text.find(Separator, Start);
			const std::string Item = Text.substr(Start, End == std::string::npos ? std::string::npos : End - Start);
			if (!bSkipEmpty || !Item.empty())
			{
				Out.push_back(Item);
			}
			if (End == std::string::npos)
			{
				break;
			}
			Start = End + 1;
		}
		return Out;
	}

	std::vector<std::string> SplitLines(const std::string& Text)
	{
		std::vector<std::string> Out;
		for (std::string Line : Split(Text, '\n'))
		{
			if (!Line.empty() && Line.back() == '\r')
			{
				Line.pop_back();
			}
			if (!Line.empty())
			{
				Out.push_back(Line);
			}
		}
		return Out;
	}

	std::vector<std::string> SplitWhitespace(const std::string& Text)
	{
		std::vector<std::string> Out;
		std::string Current;
		for (char C : Text)
		{
			if (CommonIsSpace(C))
			{
				if (!Current.empty())
				{
					Out.push_back(Current);
					Current.clear();
				}
			}
			else
			{
				Current.push_back(C);
			}
		}
		if (!Current.empty())
		{
			Out.push_back(Current);
		}
		return Out;
	}

	std::string Join(const std::vector<std::string>& Items, const std::string& Separator)
	{
		std::string Out;
		for (size_t Index = 0; Index < Items.size(); ++Index)
		{
			if (Index > 0)
			{
				Out += Separator;
			}
			Out += Items[Index];
		}
		return Out;
	}

	std::string ReplaceAll(std::string Text, const std::string& From, const std::string& To)
	{
		if (From.empty())
		{
			return Text;
		}
		size_t Pos = 0;
		while ((Pos = Text.find(From, Pos)) != std::string::npos)
		{
			Text.replace(Pos, From.size(), To);
			Pos += To.size();
		}
		return Text;
	}

	std::string RedactUrls(const std::string& Text)
	{
		std::string Out;
		size_t Pos = 0;
		for (;;)
		{
			const size_t SchemeEnd = Text.find("://", Pos);
			if (SchemeEnd == std::string::npos)
			{
				return Out + Text.substr(Pos);
			}
			const size_t Start = SchemeEnd + 3;
			const size_t End = std::min(Text.find_first_of("/?# \t\r\n\"'", Start), Text.size());
			Out += Text.substr(Pos, Start - Pos);
			Pos = Start;
			const size_t At = Text.substr(Start, End - Start).rfind('@');
			if (At != std::string::npos)
			{
				// Over HTTP the user name alone can be a token. Over SSH it's needed to make sense of the URL.
				const std::string UserInfo = Text.substr(Start, At);
				if (EndsWith(ToLowerAscii(Out.substr(0, Out.size() - 3)), "ssh"))
				{
					Out += UserInfo.substr(0, UserInfo.find(':')) + "@";
				}
				Pos = Start + At + 1;
			}
		}
	}

	std::string FirstLine(const std::string& Text)
	{
		const size_t NewLine = Text.find('\n');
		return Trim(NewLine == std::string::npos ? Text : Text.substr(0, NewLine));
	}

	int64_t ParseInt(const std::string& Text, int64_t Fallback)
	{
		const std::string Trimmed = Trim(Text);
		if (Trimmed.empty())
		{
			return Fallback;
		}
		char* End = nullptr;
		const long long Value = std::strtoll(Trimmed.c_str(), &End, 10);
		return End && End != Trimmed.c_str() ? static_cast<int64_t>(Value) : Fallback;
	}

	std::string Format(const char* Pattern, ...)
	{
		va_list Args;
		va_start(Args, Pattern);
		va_list Copy;
		va_copy(Copy, Args);
		const int Length = std::vsnprintf(nullptr, 0, Pattern, Copy);
		va_end(Copy);
		std::string Out;
		if (Length > 0)
		{
			Out.resize(static_cast<size_t>(Length) + 1);
			std::vsnprintf(&Out[0], Out.size(), Pattern, Args);
			Out.resize(static_cast<size_t>(Length));
		}
		va_end(Args);
		return Out;
	}

	std::string ToString(const std::vector<uint8_t>& Bytes)
	{
		return std::string(Bytes.begin(), Bytes.end());
	}

	std::vector<uint8_t> ToBytes(const std::string& Text)
	{
		return std::vector<uint8_t>(Text.begin(), Text.end());
	}

	std::string Base64Encode(const std::string& Bytes)
	{
		static const char* Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string Out;
		Out.reserve((Bytes.size() + 2) / 3 * 4);
		size_t Index = 0;
		while (Index + 2 < Bytes.size())
		{
			const uint32_t Triple = (uint32_t(uint8_t(Bytes[Index])) << 16) | (uint32_t(uint8_t(Bytes[Index + 1])) << 8) | uint32_t(uint8_t(Bytes[Index + 2]));
			Out.push_back(Alphabet[(Triple >> 18) & 63]);
			Out.push_back(Alphabet[(Triple >> 12) & 63]);
			Out.push_back(Alphabet[(Triple >> 6) & 63]);
			Out.push_back(Alphabet[Triple & 63]);
			Index += 3;
		}
		const size_t Left = Bytes.size() - Index;
		if (Left > 0)
		{
			const uint32_t Triple = (uint32_t(uint8_t(Bytes[Index])) << 16) | (Left > 1 ? uint32_t(uint8_t(Bytes[Index + 1])) << 8 : 0);
			Out.push_back(Alphabet[(Triple >> 18) & 63]);
			Out.push_back(Alphabet[(Triple >> 12) & 63]);
			Out.push_back(Left > 1 ? Alphabet[(Triple >> 6) & 63] : '=');
			Out.push_back('=');
		}
		return Out;
	}

	std::string RandomId()
	{
		static const char* Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
		static std::mutex Mutex;
		static std::mt19937_64 Engine{ std::random_device{}() ^ static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) };
		std::lock_guard<std::mutex> Lock(Mutex);
		std::string Out;
		for (int Index = 0; Index < 22; ++Index)
		{
			Out.push_back(Alphabet[Engine() & 63]);
		}
		return Out;
	}

#ifdef _WIN32
	std::wstring Utf8ToWide(const std::string& Text)
	{
		if (Text.empty())
		{
			return std::wstring();
		}
		const int Length = MultiByteToWideChar(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()), nullptr, 0);
		std::wstring Out(static_cast<size_t>(Length), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()), &Out[0], Length);
		return Out;
	}

	std::string WideToUtf8(const std::wstring& Text)
	{
		if (Text.empty())
		{
			return std::string();
		}
		const int Length = WideCharToMultiByte(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()), nullptr, 0, nullptr, nullptr);
		std::string Out(static_cast<size_t>(Length), '\0');
		WideCharToMultiByte(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()), &Out[0], Length, nullptr, nullptr);
		return Out;
	}
#endif

	std::string NormalizePath(const std::string& Path)
	{
		std::string Out = ReplaceAll(Path, "\\", "/");
		while (Out.size() > 1 && Out.back() == '/' && !(Out.size() == 3 && Out[1] == ':'))
		{
			Out.pop_back();
		}
		return Out;
	}

	std::string JoinPath(const std::string& A, const std::string& B)
	{
		if (A.empty())
		{
			return NormalizePath(B);
		}
		if (B.empty())
		{
			return NormalizePath(A);
		}
		std::string Left = NormalizePath(A);
		std::string Right = ReplaceAll(B, "\\", "/");
		while (!Right.empty() && Right.front() == '/')
		{
			Right.erase(0, 1);
		}
		return NormalizePath(Left.back() == '/' ? Left + Right : Left + "/" + Right);
	}

	std::string GetFileName(const std::string& Path)
	{
		const std::string Normal = NormalizePath(Path);
		const size_t Slash = Normal.find_last_of('/');
		return Slash == std::string::npos ? Normal : Normal.substr(Slash + 1);
	}

	std::string GetParentPath(const std::string& Path)
	{
		const std::string Normal = NormalizePath(Path);
		const size_t Slash = Normal.find_last_of('/');
		if (Slash == std::string::npos)
		{
			return std::string();
		}
		if (Slash == 2 && Normal.size() > 1 && Normal[1] == ':')
		{
			return Normal.substr(0, 3); // "C:/"
		}
		return Normal.substr(0, Slash);
	}

	std::string AbsolutePath(const std::string& Path)
	{
		std::error_code Error;
		const std::filesystem::path Absolute = std::filesystem::absolute(FsPath(Path), Error);
		return Error ? NormalizePath(Path) : FromFsPath(Absolute.lexically_normal());
	}

	bool SamePath(const std::string& A, const std::string& B)
	{
#ifdef _WIN32
		return EqualsIgnoreCaseAscii(NormalizePath(A), NormalizePath(B));
#else
		return NormalizePath(A) == NormalizePath(B);
#endif
	}

	bool FileExists(const std::string& Path)
	{
		std::error_code Error;
		return std::filesystem::is_regular_file(FsPath(Path), Error);
	}

	bool DirectoryExists(const std::string& Path)
	{
		std::error_code Error;
		return std::filesystem::is_directory(FsPath(Path), Error);
	}

	bool ReadFileBytes(const std::string& Path, std::vector<uint8_t>& OutBytes)
	{
		OutBytes.clear();
		std::ifstream Stream(FsPath(Path), std::ios::binary);
		if (!Stream)
		{
			return false;
		}
		Stream.seekg(0, std::ios::end);
		const std::streamoff Size = Stream.tellg();
		Stream.seekg(0, std::ios::beg);
		if (Size < 0)
		{
			return false;
		}
		OutBytes.resize(static_cast<size_t>(Size));
		if (Size > 0)
		{
			Stream.read(reinterpret_cast<char*>(OutBytes.data()), Size);
		}
		return static_cast<bool>(Stream) || Stream.eof();
	}

	bool ReadFileText(const std::string& Path, std::string& OutText)
	{
		std::vector<uint8_t> Bytes;
		if (!ReadFileBytes(Path, Bytes))
		{
			OutText.clear();
			return false;
		}
		OutText = ToString(Bytes);
		if (StartsWith(OutText, "\xEF\xBB\xBF"))
		{
			OutText.erase(0, 3); // UTF-8 BOM
		}
		return true;
	}

	bool WriteFileText(const std::string& Path, const std::string& Text)
	{
		const std::string Parent = GetParentPath(Path);
		if (!Parent.empty())
		{
			MakeDirectories(Parent);
		}
		std::ofstream Stream(FsPath(Path), std::ios::binary | std::ios::trunc);
		if (!Stream)
		{
			return false;
		}
		Stream.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		Stream.close();
		return !Stream.fail();
	}

	bool MakeDirectories(const std::string& Path)
	{
		std::error_code Error;
		std::filesystem::create_directories(FsPath(Path), Error);
		return DirectoryExists(Path);
	}

	bool RemoveFile(const std::string& Path)
	{
		if (!FileExists(Path))
		{
			return true;
		}
		SetReadOnly(Path, false);
		std::error_code Error;
		std::filesystem::remove(FsPath(Path), Error);
		return !FileExists(Path);
	}

	bool DeleteDirectoryTree(const std::string& Path)
	{
		if (!DirectoryExists(Path))
		{
			return true;
		}
		for (const std::string& File : FindFiles(Path))
		{
			SetReadOnly(File, false); // git makes its object files read-only
		}
		std::error_code Error;
		std::filesystem::remove_all(FsPath(Path), Error);
		return !DirectoryExists(Path);
	}

	bool CopyFileTo(const std::string& From, const std::string& To)
	{
		const std::string Parent = GetParentPath(To);
		if (!Parent.empty())
		{
			MakeDirectories(Parent);
		}
		if (FileExists(To))
		{
			SetReadOnly(To, false);
		}
		std::error_code Error;
		std::filesystem::copy_file(FsPath(From), FsPath(To), std::filesystem::copy_options::overwrite_existing, Error);
		return !Error;
	}

	bool MoveFileTo(const std::string& From, const std::string& To)
	{
		if (FileExists(To))
		{
			SetReadOnly(To, false);
		}
		std::error_code Error;
		std::filesystem::rename(FsPath(From), FsPath(To), Error);
		return !Error;
	}

	bool IsReadOnly(const std::string& Path)
	{
#ifdef _WIN32
		const DWORD Attributes = GetFileAttributesW(Utf8ToWide(Path).c_str());
		return Attributes != INVALID_FILE_ATTRIBUTES && (Attributes & FILE_ATTRIBUTE_READONLY) != 0;
#else
		std::error_code Error;
		const std::filesystem::perms Perms = std::filesystem::status(FsPath(Path), Error).permissions();
		return !Error && (Perms & std::filesystem::perms::owner_write) == std::filesystem::perms::none;
#endif
	}

	bool SetReadOnly(const std::string& Path, bool bReadOnly)
	{
#ifdef _WIN32
		const std::wstring Wide = Utf8ToWide(Path);
		const DWORD Attributes = GetFileAttributesW(Wide.c_str());
		if (Attributes == INVALID_FILE_ATTRIBUTES)
		{
			return false;
		}
		const DWORD NewAttributes = bReadOnly ? (Attributes | FILE_ATTRIBUTE_READONLY) : (Attributes & ~DWORD(FILE_ATTRIBUTE_READONLY));
		return NewAttributes == Attributes || SetFileAttributesW(Wide.c_str(), NewAttributes) != 0;
#else
		std::error_code Error;
		const std::filesystem::perms Write = std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
		std::filesystem::permissions(FsPath(Path), bReadOnly ? Write : std::filesystem::perms::owner_write,
			bReadOnly ? std::filesystem::perm_options::remove : std::filesystem::perm_options::add, Error);
		return !Error;
#endif
	}

	int64_t FileSize(const std::string& Path)
	{
		std::error_code Error;
		const uintmax_t Size = std::filesystem::file_size(FsPath(Path), Error);
		return Error ? -1 : static_cast<int64_t>(Size);
	}

	std::vector<std::string> FindFiles(const std::string& Folder, const std::string& Name)
	{
		std::vector<std::string> Out;
		std::error_code Error;
		std::filesystem::recursive_directory_iterator It(FsPath(Folder), std::filesystem::directory_options::skip_permission_denied, Error);
		const std::filesystem::recursive_directory_iterator End;
		while (!Error && It != End)
		{
			std::error_code EntryError;
			if (It->is_regular_file(EntryError))
			{
				const std::string Path = FromFsPath(It->path());
				if (Name.empty() || GetFileName(Path) == Name)
				{
					Out.push_back(Path);
				}
			}
			It.increment(Error);
		}
		std::sort(Out.begin(), Out.end());
		return Out;
	}

	std::string GetEnv(const std::string& Name)
	{
#ifdef _WIN32
		const std::wstring WideName = Utf8ToWide(Name);
		const DWORD Length = GetEnvironmentVariableW(WideName.c_str(), nullptr, 0);
		if (Length == 0)
		{
			return std::string();
		}
		std::wstring Value(Length, L'\0');
		const DWORD Written = GetEnvironmentVariableW(WideName.c_str(), &Value[0], Length);
		Value.resize(Written);
		return WideToUtf8(Value);
#else
		const char* Value = std::getenv(Name.c_str());
		return Value ? std::string(Value) : std::string();
#endif
	}

	void SetEnv(const std::string& Name, const std::string& Value)
	{
#ifdef _WIN32
		SetEnvironmentVariableW(Utf8ToWide(Name).c_str(), Value.empty() ? nullptr : Utf8ToWide(Value).c_str());
#else
		if (Value.empty())
		{
			unsetenv(Name.c_str());
		}
		else
		{
			setenv(Name.c_str(), Value.c_str(), 1);
		}
#endif
	}

	double NowSeconds()
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	void SleepSeconds(double Seconds)
	{
		if (Seconds > 0.0)
		{
			std::this_thread::sleep_for(std::chrono::duration<double>(Seconds));
		}
	}

	std::string LocalTimestamp()
	{
		const std::time_t Now = std::time(nullptr);
		std::tm Local{};
#ifdef _WIN32
		localtime_s(&Local, &Now);
#else
		localtime_r(&Now, &Local);
#endif
		char Buffer[32];
		std::strftime(Buffer, sizeof(Buffer), "%Y%m%d-%H%M%S", &Local);
		return Buffer;
	}
}

bool GitUnreal::FPathLess::operator()(const std::string& A, const std::string& B) const
{
	const size_t Count = A.size() < B.size() ? A.size() : B.size();
	for (size_t Index = 0; Index < Count; ++Index)
	{
		unsigned char CA = static_cast<unsigned char>(A[Index]);
		unsigned char CB = static_cast<unsigned char>(B[Index]);
		if (CA >= 'A' && CA <= 'Z')
		{
			CA = static_cast<unsigned char>(CA - 'A' + 'a');
		}
		if (CB >= 'A' && CB <= 'Z')
		{
			CB = static_cast<unsigned char>(CB - 'A' + 'a');
		}
		if (CA != CB)
		{
			return CA < CB;
		}
	}
	return A.size() < B.size();
}
