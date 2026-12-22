#include "GitUnrealStatus.h"

namespace
{
	/** Splits NUL-terminated records. git terminates every record, including the last, with NUL. */
	std::vector<std::string> StatusSplitRecords(const std::vector<uint8_t>& Output)
	{
		std::vector<std::string> Records;
		size_t Start = 0;
		for (size_t Index = 0; Index < Output.size(); ++Index)
		{
			if (Output[Index] == 0)
			{
				Records.emplace_back(reinterpret_cast<const char*>(Output.data() + Start), Index - Start);
				Start = Index + 1;
			}
		}
		if (Start < Output.size())
		{
			// Unterminated tail: keep it so the caller can report it.
			Records.emplace_back(reinterpret_cast<const char*>(Output.data() + Start), Output.size() - Start);
		}
		return Records;
	}

	/**
	 * Splits off the first FieldCount space-separated fields; the rest of the record (which may contain
	 * spaces) is the path.
	 */
	bool StatusSplitFields(const std::string& Record, int FieldCount, std::vector<std::string>& OutFields, std::string& OutRest)
	{
		size_t Pos = 0;
		for (int Field = 0; Field < FieldCount; ++Field)
		{
			const size_t Space = Record.find(' ', Pos);
			if (Space == std::string::npos)
			{
				return false;
			}
			OutFields.push_back(Record.substr(Pos, Space - Pos));
			Pos = Space + 1;
		}
		OutRest = Record.substr(Pos);
		return !OutRest.empty();
	}

	bool StatusParseXY(const std::string& XY, FGitStatusEntry& Entry)
	{
		if (XY.size() != 2)
		{
			return false;
		}
		Entry.IndexState = XY[0];
		Entry.WorktreeState = XY[1];
		return true;
	}

	void StatusParseHeader(const std::string& Record, FGitBranchStatus& Branch)
	{
		using namespace GitUnreal;
		// Unknown headers are ignored on purpose: git may add new ones.
		if (StartsWith(Record, "# branch.oid "))
		{
			const std::string Value = Record.substr(13);
			Branch.HeadCommit = Value == "(initial)" ? std::string() : Value;
		}
		else if (StartsWith(Record, "# branch.head "))
		{
			const std::string Value = Record.substr(14);
			Branch.bDetached = Value == "(detached)";
			Branch.Branch = Branch.bDetached ? std::string() : Value;
		}
		else if (StartsWith(Record, "# branch.upstream "))
		{
			Branch.Upstream = Record.substr(18);
		}
		else if (StartsWith(Record, "# branch.ab "))
		{
			const std::vector<std::string> Parts = SplitWhitespace(Record.substr(12));
			if (Parts.size() == 2 && Parts[0].size() > 1 && Parts[1].size() > 1)
			{
				Branch.Ahead = static_cast<int>(ParseInt(Parts[0].substr(1)));  // "+3"
				Branch.Behind = static_cast<int>(ParseInt(Parts[1].substr(1))); // "-1"
				Branch.bHasAheadBehind = true;
			}
		}
	}
}

bool FGitStatusParser::Parse(const std::vector<uint8_t>& Output, FGitStatusSnapshot& OutSnapshot, std::string& OutError)
{
	OutSnapshot = FGitStatusSnapshot();
	if (!Output.empty() && Output.back() != 0)
	{
		OutError = "status output is truncated (last record is not NUL-terminated)";
		return false;
	}
	const std::vector<std::string> Records = StatusSplitRecords(Output);

	for (size_t Index = 0; Index < Records.size(); ++Index)
	{
		const std::string& Record = Records[Index];
		if (Record.empty())
		{
			OutError = GitUnreal::Format("empty status record at %d", static_cast<int>(Index));
			return false;
		}

		const char Kind = Record[0];
		if (Kind == '#')
		{
			StatusParseHeader(Record, OutSnapshot.Branch);
			continue;
		}

		FGitStatusEntry Entry;
		std::vector<std::string> Fields;
		std::string Path;
		bool bOk = false;
		switch (Kind)
		{
		case '1':
			// 1 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <path>
			Entry.Kind = EGitStatusEntryKind::Changed;
			bOk = StatusSplitFields(Record, 8, Fields, Path) && StatusParseXY(Fields[1], Entry);
			break;
		case '2':
			// 2 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <X><score> <path>, then the original path as the next record
			Entry.Kind = EGitStatusEntryKind::Renamed;
			bOk = StatusSplitFields(Record, 9, Fields, Path) && StatusParseXY(Fields[1], Entry) && Index + 1 < Records.size();
			if (bOk)
			{
				Entry.OriginalPath = Records[++Index];
				bOk = !Entry.OriginalPath.empty();
			}
			break;
		case 'u':
			// u <XY> <sub> <m1> <m2> <m3> <mW> <h1> <h2> <h3> <path>
			Entry.Kind = EGitStatusEntryKind::Unmerged;
			bOk = StatusSplitFields(Record, 10, Fields, Path) && StatusParseXY(Fields[1], Entry);
			break;
		case '?':
		case '!':
			Entry.Kind = Kind == '?' ? EGitStatusEntryKind::Untracked : EGitStatusEntryKind::Ignored;
			Entry.IndexState = Kind;
			Entry.WorktreeState = Kind;
			bOk = Record.size() > 2 && Record[1] == ' ';
			Path = Record.size() > 2 ? Record.substr(2) : std::string();
			break;
		default:
			break;
		}

		if (!bOk)
		{
			OutError = "could not parse status record: \"" + Record.substr(0, 200) + "\"";
			return false;
		}
		if (Fields.size() > 2)
		{
			Entry.bSubmodule = !GitUnreal::StartsWith(Fields[2], "N");
		}
		Entry.Path = std::move(Path);
		OutSnapshot.Entries.push_back(std::move(Entry));
	}
	return true;
}
