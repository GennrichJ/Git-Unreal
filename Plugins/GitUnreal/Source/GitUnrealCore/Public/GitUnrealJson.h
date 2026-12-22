#pragma once

#include "GitUnrealCommon.h"

#include <string>
#include <utility>
#include <vector>

/**
 * A small JSON value: enough for the Git LFS locking API (and the tests' mock of it). Never throws; Parse
 * reports malformed input. Objects keep their keys in order.
 */
class GITUNREALCORE_API FGitJson
{
public:
	enum class EType : uint8_t { Null, Bool, Number, String, Array, Object };

	FGitJson() = default;
	static FGitJson MakeBool(bool bValue);
	static FGitJson MakeNumber(double Value);
	static FGitJson MakeString(const std::string& Value);
	static FGitJson MakeArray();
	static FGitJson MakeObject();

	EType GetType() const { return Type; }
	bool IsNull() const { return Type == EType::Null; }
	bool IsObject() const { return Type == EType::Object; }
	bool IsArray() const { return Type == EType::Array; }
	bool IsString() const { return Type == EType::String; }

	/** The value if it has that type, otherwise the fallback. */
	bool AsBool(bool bFallback = false) const { return Type == EType::Bool ? bBool : bFallback; }
	double AsNumber(double Fallback = 0.0) const { return Type == EType::Number ? Number : Fallback; }
	const std::string& AsString() const;
	const std::vector<FGitJson>& AsArray() const;

	/** Object member, or null if absent or not an object. */
	const FGitJson* Find(const std::string& Key) const;
	/** Object member as a string (empty when absent or not a string). Numbers are converted. */
	std::string GetString(const std::string& Key) const;
	bool GetBool(const std::string& Key, bool bFallback = false) const;
	const std::vector<std::pair<std::string, FGitJson>>& Members() const { return ObjectValue; }

	/** Builders. Set replaces an existing key. Both turn a null value into an object/array. */
	FGitJson& Set(const std::string& Key, FGitJson Value);
	FGitJson& Set(const std::string& Key, const std::string& Value) { return Set(Key, MakeString(Value)); }
	FGitJson& Set(const std::string& Key, const char* Value) { return Set(Key, MakeString(Value)); }
	FGitJson& Set(const std::string& Key, bool bValue) { return Set(Key, MakeBool(bValue)); }
	FGitJson& Set(const std::string& Key, int Value) { return Set(Key, MakeNumber(static_cast<double>(Value))); }
	FGitJson& Add(FGitJson Value);

	/** Compact JSON text (UTF-8). */
	std::string Dump() const;

	/** Parses UTF-8 JSON text. On failure returns false, sets OutError and leaves Out null. */
	static bool Parse(const std::string& Text, FGitJson& Out, std::string& OutError);

private:
	EType Type = EType::Null;
	bool bBool = false;
	double Number = 0.0;
	std::string StringValue;
	std::vector<FGitJson> ArrayValue;
	std::vector<std::pair<std::string, FGitJson>> ObjectValue;
};
