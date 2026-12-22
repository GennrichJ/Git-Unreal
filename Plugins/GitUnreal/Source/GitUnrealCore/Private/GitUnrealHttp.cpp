#include "GitUnrealHttp.h"

#include "GitUnrealWindows.h"

#include <algorithm>
#include <cstdlib>

#ifdef _WIN32

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <winhttp.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace
{
	using namespace GitUnreal;

	struct FWinHttpHandle
	{
		HINTERNET Handle = nullptr;
		explicit FWinHttpHandle(HINTERNET InHandle) : Handle(InHandle) {}
		~FWinHttpHandle() { if (Handle) { WinHttpCloseHandle(Handle); } }
		FWinHttpHandle(const FWinHttpHandle&) = delete;
		FWinHttpHandle& operator=(const FWinHttpHandle&) = delete;
		explicit operator bool() const { return Handle != nullptr; }
	};

	std::string HttpLastErrorText(const char* Step)
	{
		return Format("%s failed (WinHTTP error %lu)", Step, static_cast<unsigned long>(GetLastError()));
	}

	std::string HttpQueryHeader(HINTERNET Request, DWORD InfoLevel, const wchar_t* Name = WINHTTP_HEADER_NAME_BY_INDEX)
	{
		DWORD Size = 0;
		WinHttpQueryHeaders(Request, InfoLevel, Name, WINHTTP_NO_OUTPUT_BUFFER, &Size, WINHTTP_NO_HEADER_INDEX);
		if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || Size == 0)
		{
			return std::string();
		}
		std::wstring Buffer(Size / sizeof(wchar_t) + 1, L'\0');
		if (!WinHttpQueryHeaders(Request, InfoLevel, Name, &Buffer[0], &Size, WINHTTP_NO_HEADER_INDEX))
		{
			return std::string();
		}
		Buffer.resize(Size / sizeof(wchar_t));
		return WideToUtf8(Buffer);
	}

	class FWinHttpTransport : public IGitHttpTransport
	{
	public:
		FWinHttpTransport()
		{
			// Automatic proxy: the system's WinHTTP/IE settings and WPAD, like other Windows apps.
			Session = WinHttpOpen(L"GitUnreal/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
			if (!Session)
			{
				Log(ELogLevel::Error, HttpLastErrorText("WinHttpOpen"));
				return;
			}
			// Several requests in flight to the same host must not queue behind the default per-server limit.
			DWORD MaxConnections = 128;
			WinHttpSetOption(Session, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &MaxConnections, sizeof(MaxConnections));
			WinHttpSetOption(Session, WINHTTP_OPTION_MAX_CONNS_PER_1_0_SERVER, &MaxConnections, sizeof(MaxConnections));
		}

		~FWinHttpTransport() override
		{
			if (Session)
			{
				WinHttpCloseHandle(Session);
			}
		}

		const char* GetName() const override { return "WinHTTP"; }

		FGitHttpResponse Send(const FGitHttpRequest& In) override
		{
			FGitHttpResponse Out;
			if (!Session)
			{
				Out.Error = "WinHTTP session could not be created";
				return Out;
			}

			const std::wstring Url = Utf8ToWide(In.Url);
			URL_COMPONENTS Parts = {};
			Parts.dwStructSize = sizeof(Parts);
			Parts.dwSchemeLength = static_cast<DWORD>(-1);
			Parts.dwHostNameLength = static_cast<DWORD>(-1);
			Parts.dwUrlPathLength = static_cast<DWORD>(-1);
			Parts.dwExtraInfoLength = static_cast<DWORD>(-1);
			if (!WinHttpCrackUrl(Url.c_str(), 0, 0, &Parts))
			{
				Out.Error = HttpLastErrorText("WinHttpCrackUrl");
				return Out;
			}
			const std::wstring Host(Parts.lpszHostName, Parts.dwHostNameLength);
			const std::wstring PathAndQuery = std::wstring(Parts.lpszUrlPath, Parts.dwUrlPathLength) + std::wstring(Parts.lpszExtraInfo ? Parts.lpszExtraInfo : L"", Parts.dwExtraInfoLength);
			const bool bSecure = Parts.nScheme == INTERNET_SCHEME_HTTPS;

			FWinHttpHandle Connection(WinHttpConnect(Session, Host.c_str(), Parts.nPort, 0));
			if (!Connection)
			{
				Out.Error = HttpLastErrorText("WinHttpConnect");
				return Out;
			}
			const std::wstring Verb = Utf8ToWide(In.Verb);
			FWinHttpHandle Request(WinHttpOpenRequest(Connection.Handle, Verb.c_str(), PathAndQuery.c_str(), nullptr, WINHTTP_NO_REFERER,
				WINHTTP_DEFAULT_ACCEPT_TYPES, bSecure ? WINHTTP_FLAG_SECURE : 0));
			if (!Request)
			{
				Out.Error = HttpLastErrorText("WinHttpOpenRequest");
				return Out;
			}
			// Never follow redirects, never send Windows logon credentials on our behalf.
			DWORD RedirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
			WinHttpSetOption(Request.Handle, WINHTTP_OPTION_REDIRECT_POLICY, &RedirectPolicy, sizeof(RedirectPolicy));
			DWORD AutoLogon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
			WinHttpSetOption(Request.Handle, WINHTTP_OPTION_AUTOLOGON_POLICY, &AutoLogon, sizeof(AutoLogon));
			const int TimeoutMs = static_cast<int>(std::min(std::max(In.TimeoutSeconds, 1.0), 600.0) * 1000.0);
			WinHttpSetTimeouts(Request.Handle, TimeoutMs, TimeoutMs, TimeoutMs, TimeoutMs);

			std::wstring HeaderBlock;
			for (const std::pair<std::string, std::string>& Header : In.Headers)
			{
				HeaderBlock += Utf8ToWide(Header.first) + L": " + Utf8ToWide(Header.second) + L"\r\n";
			}

			const DWORD BodyLength = static_cast<DWORD>(In.Body.size());
			if (!WinHttpSendRequest(Request.Handle,
					HeaderBlock.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : HeaderBlock.c_str(), HeaderBlock.empty() ? 0 : static_cast<DWORD>(-1L),
					BodyLength > 0 ? const_cast<char*>(In.Body.data()) : WINHTTP_NO_REQUEST_DATA, BodyLength, BodyLength, 0)
				|| !WinHttpReceiveResponse(Request.Handle, nullptr))
			{
				Out.Error = HttpLastErrorText("WinHttpSendRequest");
				return Out;
			}

			DWORD StatusCode = 0;
			DWORD StatusSize = sizeof(StatusCode);
			WinHttpQueryHeaders(Request.Handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &StatusCode, &StatusSize, WINHTTP_NO_HEADER_INDEX);
			Out.ContentType = HttpQueryHeader(Request.Handle, WINHTTP_QUERY_CONTENT_TYPE);
			const std::string RetryAfter = Trim(HttpQueryHeader(Request.Handle, WINHTTP_QUERY_CUSTOM, L"Retry-After"));
			if (!RetryAfter.empty() && RetryAfter.find_first_not_of("0123456789.") == std::string::npos)
			{
				Out.RetryAfterSeconds = std::atof(RetryAfter.c_str());
			}

			std::string Body;
			for (;;)
			{
				DWORD Available = 0;
				if (!WinHttpQueryDataAvailable(Request.Handle, &Available))
				{
					Out.Error = HttpLastErrorText("WinHttpQueryDataAvailable");
					return Out; // Status stays 0: a cut-off body must not look like a complete answer
				}
				if (Available == 0)
				{
					break;
				}
				const size_t Offset = Body.size();
				Body.resize(Offset + Available);
				DWORD Read = 0;
				if (!WinHttpReadData(Request.Handle, &Body[Offset], Available, &Read))
				{
					Out.Error = HttpLastErrorText("WinHttpReadData");
					return Out;
				}
				Body.resize(Offset + Read);
			}

			Out.Status = static_cast<int>(StatusCode);
			Out.Body = std::move(Body);
			return Out;
		}

	private:
		HINTERNET Session = nullptr;
	};
}

std::shared_ptr<IGitHttpTransport> CreateDefaultGitHttpTransport()
{
	return std::make_shared<FWinHttpTransport>();
}

#else
#error GitUnreal's core runs on Windows for now; an HTTP transport for Mac and Linux is still to come.
#endif
