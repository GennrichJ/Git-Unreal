#pragma once

// The core (GitUnrealCore) is plain C++: UTF-8 std::string paths and messages. The editor speaks FString.
// These convert at the boundary.

#include "CoreMinimal.h"
#include "Containers/StringConv.h"

#include <string>
#include <vector>

namespace GitUnrealUe
{
	inline std::string ToStd(const FString& Text)
	{
		const FTCHARToUTF8 Utf8(*Text, Text.Len());
		return std::string(Utf8.Get(), Utf8.Length());
	}

	inline FString ToUe(const std::string& Text)
	{
		const FUTF8ToTCHAR Wide(Text.data(), static_cast<int32>(Text.size()));
		return FString::ConstructFromPtrSize(Wide.Get(), Wide.Length());
	}

	inline std::vector<std::string> ToStd(const TArray<FString>& Texts)
	{
		std::vector<std::string> Result;
		Result.reserve(Texts.Num());
		for (const FString& Text : Texts)
		{
			Result.push_back(ToStd(Text));
		}
		return Result;
	}

	template <typename TContainer>
	TArray<FString> ToUeArray(const TContainer& Texts)
	{
		TArray<FString> Result;
		Result.Reserve(static_cast<int32>(Texts.size()));
		for (const std::string& Text : Texts)
		{
			Result.Add(ToUe(Text));
		}
		return Result;
	}
}
