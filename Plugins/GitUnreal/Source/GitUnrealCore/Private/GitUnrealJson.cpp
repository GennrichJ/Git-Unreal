#include "GitUnrealJson.h"

#include <cmath>
#include <cstdlib>

FGitJson FGitJson::MakeBool(bool bValue)
{
	FGitJson Value;
	Value.Type = EType::Bool;
	Value.bBool = bValue;
	return Value;
}

FGitJson FGitJson::MakeNumber(double InNumber)
{
	FGitJson Value;
	Value.Type = EType::Number;
	Value.Number = InNumber;
	return Value;
}

FGitJson FGitJson::MakeString(const std::string& InString)
{
	FGitJson Value;
	Value.Type = EType::String;
	Value.StringValue = InString;
	return Value;
}

FGitJson FGitJson::MakeArray()
{
	FGitJson Value;
	Value.Type = EType::Array;
	return Value;
}

FGitJson FGitJson::MakeObject()
{
	FGitJson Value;
	Value.Type = EType::Object;
	return Value;
}

const std::string& FGitJson::AsString() const
{
	static const std::string Empty;
	return Type == EType::String ? StringValue : Empty;
}

const std::vector<FGitJson>& FGitJson::AsArray() const
{
	static const std::vector<FGitJson> Empty;
	return Type == EType::Array ? ArrayValue : Empty;
}

const FGitJson* FGitJson::Find(const std::string& Key) const
{
	if (Type != EType::Object)
	{
		return nullptr;
	}
	for (const std::pair<std::string, FGitJson>& Member : ObjectValue)
	{
		if (Member.first == Key)
		{
			return &Member.second;
		}
	}
	return nullptr;
}

std::string FGitJson::GetString(const std::string& Key) const
{
	const FGitJson* Value = Find(Key);
	if (!Value)
	{
		return std::string();
	}
	if (Value->Type == EType::Number)
	{
		const double Rounded = std::floor(Value->Number);
		return Rounded == Value->Number ? GitUnreal::Format("%.0f", Value->Number) : GitUnreal::Format("%g", Value->Number);
	}
	return Value->AsString();
}

bool FGitJson::GetBool(const std::string& Key, bool bFallback) const
{
	const FGitJson* Value = Find(Key);
	return Value ? Value->AsBool(bFallback) : bFallback;
}

FGitJson& FGitJson::Set(const std::string& Key, FGitJson Value)
{
	if (Type == EType::Null)
	{
		Type = EType::Object;
	}
	for (std::pair<std::string, FGitJson>& Member : ObjectValue)
	{
		if (Member.first == Key)
		{
			Member.second = std::move(Value);
			return *this;
		}
	}
	ObjectValue.emplace_back(Key, std::move(Value));
	return *this;
}

FGitJson& FGitJson::Add(FGitJson Value)
{
	if (Type == EType::Null)
	{
		Type = EType::Array;
	}
	ArrayValue.push_back(std::move(Value));
	return *this;
}

namespace
{
	void JsonDumpString(const std::string& Text, std::string& Out)
	{
		Out.push_back('"');
		for (unsigned char C : Text)
		{
			switch (C)
			{
			case '"': Out += "\\\""; break;
			case '\\': Out += "\\\\"; break;
			case '\b': Out += "\\b"; break;
			case '\f': Out += "\\f"; break;
			case '\n': Out += "\\n"; break;
			case '\r': Out += "\\r"; break;
			case '\t': Out += "\\t"; break;
			default:
				if (C < 0x20)
				{
					Out += GitUnreal::Format("\\u%04x", static_cast<unsigned>(C));
				}
				else
				{
					Out.push_back(static_cast<char>(C)); // UTF-8 passes through
				}
			}
		}
		Out.push_back('"');
	}

	void JsonDump(const FGitJson& Value, std::string& Out)
	{
		switch (Value.GetType())
		{
		case FGitJson::EType::Null: Out += "null"; break;
		case FGitJson::EType::Bool: Out += Value.AsBool() ? "true" : "false"; break;
		case FGitJson::EType::Number:
		{
			const double Number = Value.AsNumber();
			Out += std::floor(Number) == Number && std::fabs(Number) < 1e15 ? GitUnreal::Format("%.0f", Number) : GitUnreal::Format("%.17g", Number);
			break;
		}
		case FGitJson::EType::String: JsonDumpString(Value.AsString(), Out); break;
		case FGitJson::EType::Array:
		{
			Out.push_back('[');
			bool bFirst = true;
			for (const FGitJson& Item : Value.AsArray())
			{
				if (!bFirst)
				{
					Out.push_back(',');
				}
				bFirst = false;
				JsonDump(Item, Out);
			}
			Out.push_back(']');
			break;
		}
		case FGitJson::EType::Object:
		{
			Out.push_back('{');
			bool bFirst = true;
			for (const std::pair<std::string, FGitJson>& Member : Value.Members())
			{
				if (!bFirst)
				{
					Out.push_back(',');
				}
				bFirst = false;
				JsonDumpString(Member.first, Out);
				Out.push_back(':');
				JsonDump(Member.second, Out);
			}
			Out.push_back('}');
			break;
		}
		}
	}

	struct FJsonParser
	{
		const std::string& Text;
		size_t Pos = 0;
		std::string Error;

		void SkipSpace()
		{
			while (Pos < Text.size() && (Text[Pos] == ' ' || Text[Pos] == '\t' || Text[Pos] == '\r' || Text[Pos] == '\n'))
			{
				++Pos;
			}
		}

		bool Fail(const char* What)
		{
			if (Error.empty())
			{
				Error = GitUnreal::Format("%s at offset %d", What, static_cast<int>(Pos));
			}
			return false;
		}

		bool Literal(const char* Word)
		{
			const std::string W(Word);
			if (Text.compare(Pos, W.size(), W) != 0)
			{
				return Fail("unexpected text");
			}
			Pos += W.size();
			return true;
		}

		static void AppendUtf8(uint32_t Code, std::string& Out)
		{
			if (Code < 0x80)
			{
				Out.push_back(static_cast<char>(Code));
			}
			else if (Code < 0x800)
			{
				Out.push_back(static_cast<char>(0xC0 | (Code >> 6)));
				Out.push_back(static_cast<char>(0x80 | (Code & 0x3F)));
			}
			else if (Code < 0x10000)
			{
				Out.push_back(static_cast<char>(0xE0 | (Code >> 12)));
				Out.push_back(static_cast<char>(0x80 | ((Code >> 6) & 0x3F)));
				Out.push_back(static_cast<char>(0x80 | (Code & 0x3F)));
			}
			else
			{
				Out.push_back(static_cast<char>(0xF0 | (Code >> 18)));
				Out.push_back(static_cast<char>(0x80 | ((Code >> 12) & 0x3F)));
				Out.push_back(static_cast<char>(0x80 | ((Code >> 6) & 0x3F)));
				Out.push_back(static_cast<char>(0x80 | (Code & 0x3F)));
			}
		}

		bool Hex4(uint32_t& Out)
		{
			if (Pos + 4 > Text.size())
			{
				return Fail("short \\u escape");
			}
			Out = 0;
			for (int Index = 0; Index < 4; ++Index)
			{
				const char C = Text[Pos++];
				Out <<= 4;
				if (C >= '0' && C <= '9') { Out |= uint32_t(C - '0'); }
				else if (C >= 'a' && C <= 'f') { Out |= uint32_t(C - 'a' + 10); }
				else if (C >= 'A' && C <= 'F') { Out |= uint32_t(C - 'A' + 10); }
				else { return Fail("bad \\u escape"); }
			}
			return true;
		}

		bool ParseString(std::string& Out)
		{
			++Pos; // opening quote
			while (Pos < Text.size())
			{
				const char C = Text[Pos++];
				if (C == '"')
				{
					return true;
				}
				if (C != '\\')
				{
					Out.push_back(C);
					continue;
				}
				if (Pos >= Text.size())
				{
					break;
				}
				const char E = Text[Pos++];
				switch (E)
				{
				case '"': Out.push_back('"'); break;
				case '\\': Out.push_back('\\'); break;
				case '/': Out.push_back('/'); break;
				case 'b': Out.push_back('\b'); break;
				case 'f': Out.push_back('\f'); break;
				case 'n': Out.push_back('\n'); break;
				case 'r': Out.push_back('\r'); break;
				case 't': Out.push_back('\t'); break;
				case 'u':
				{
					uint32_t Code = 0;
					if (!Hex4(Code))
					{
						return false;
					}
					if (Code >= 0xD800 && Code < 0xDC00 && Pos + 1 < Text.size() && Text[Pos] == '\\' && Text[Pos + 1] == 'u')
					{
						Pos += 2;
						uint32_t Low = 0;
						if (!Hex4(Low))
						{
							return false;
						}
						Code = 0x10000 + ((Code - 0xD800) << 10) + (Low - 0xDC00);
					}
					AppendUtf8(Code, Out);
					break;
				}
				default:
					return Fail("bad escape");
				}
			}
			return Fail("unterminated string");
		}

		bool ParseValue(FGitJson& Out, int Depth)
		{
			if (Depth > 200)
			{
				return Fail("nested too deeply");
			}
			SkipSpace();
			if (Pos >= Text.size())
			{
				return Fail("unexpected end");
			}
			const char C = Text[Pos];
			if (C == '{')
			{
				++Pos;
				Out = FGitJson::MakeObject();
				SkipSpace();
				if (Pos < Text.size() && Text[Pos] == '}')
				{
					++Pos;
					return true;
				}
				while (true)
				{
					SkipSpace();
					if (Pos >= Text.size() || Text[Pos] != '"')
					{
						return Fail("expected a key");
					}
					std::string Key;
					if (!ParseString(Key))
					{
						return false;
					}
					SkipSpace();
					if (Pos >= Text.size() || Text[Pos] != ':')
					{
						return Fail("expected ':'");
					}
					++Pos;
					FGitJson Member;
					if (!ParseValue(Member, Depth + 1))
					{
						return false;
					}
					Out.Set(Key, std::move(Member));
					SkipSpace();
					if (Pos < Text.size() && Text[Pos] == ',')
					{
						++Pos;
						continue;
					}
					if (Pos < Text.size() && Text[Pos] == '}')
					{
						++Pos;
						return true;
					}
					return Fail("expected ',' or '}'");
				}
			}
			if (C == '[')
			{
				++Pos;
				Out = FGitJson::MakeArray();
				SkipSpace();
				if (Pos < Text.size() && Text[Pos] == ']')
				{
					++Pos;
					return true;
				}
				while (true)
				{
					FGitJson Item;
					if (!ParseValue(Item, Depth + 1))
					{
						return false;
					}
					Out.Add(std::move(Item));
					SkipSpace();
					if (Pos < Text.size() && Text[Pos] == ',')
					{
						++Pos;
						continue;
					}
					if (Pos < Text.size() && Text[Pos] == ']')
					{
						++Pos;
						return true;
					}
					return Fail("expected ',' or ']'");
				}
			}
			if (C == '"')
			{
				std::string Value;
				if (!ParseString(Value))
				{
					return false;
				}
				Out = FGitJson::MakeString(Value);
				return true;
			}
			if (C == 't')
			{
				Out = FGitJson::MakeBool(true);
				return Literal("true");
			}
			if (C == 'f')
			{
				Out = FGitJson::MakeBool(false);
				return Literal("false");
			}
			if (C == 'n')
			{
				Out = FGitJson();
				return Literal("null");
			}
			if (C == '-' || (C >= '0' && C <= '9'))
			{
				const char* Start = Text.c_str() + Pos;
				char* End = nullptr;
				const double Value = std::strtod(Start, &End);
				if (!End || End == Start)
				{
					return Fail("bad number");
				}
				Pos += static_cast<size_t>(End - Start);
				Out = FGitJson::MakeNumber(Value);
				return true;
			}
			return Fail("unexpected character");
		}
	};
}

std::string FGitJson::Dump() const
{
	std::string Out;
	JsonDump(*this, Out);
	return Out;
}

bool FGitJson::Parse(const std::string& Text, FGitJson& Out, std::string& OutError)
{
	FJsonParser Parser{ Text };
	FGitJson Value;
	if (!Parser.ParseValue(Value, 0))
	{
		Out = FGitJson();
		OutError = Parser.Error;
		return false;
	}
	Parser.SkipSpace();
	if (Parser.Pos != Text.size())
	{
		Out = FGitJson();
		OutError = GitUnreal::Format("unexpected text after the value at offset %d", static_cast<int>(Parser.Pos));
		return false;
	}
	Out = std::move(Value);
	return true;
}
