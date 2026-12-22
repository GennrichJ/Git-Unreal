// Runner for the core tests. See TestFramework.h.

#include "TestFramework.h"

#include "GitUnrealTestSupport.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace GitUnrealTesting
{
	namespace
	{
		FTest* GCurrentTest = nullptr;
		std::mutex GOutputMutex;
		bool GVerbose = false;
	}

	std::vector<FTest*>& AllTests()
	{
		static std::vector<FTest*> Tests;
		return Tests;
	}

	FTest::FTest(const char* InName)
		: Name(InName)
	{
		AllTests().push_back(this);
	}

	bool FTest::TestTrue(const std::string& What, bool bValue)
	{
		if (!bValue)
		{
			AddError(What);
		}
		return bValue;
	}

	void FTest::AddError(const std::string& Message)
	{
		std::lock_guard<std::mutex> Lock(GOutputMutex);
		Errors.push_back(Message);
		std::printf("    error: %s\n", Message.c_str());
	}

	void FTest::AddWarning(const std::string& Message)
	{
		std::lock_guard<std::mutex> Lock(GOutputMutex);
		std::printf("    warning: %s\n", Message.c_str());
	}

	void FTest::AddInfo(const std::string& Message)
	{
		std::lock_guard<std::mutex> Lock(GOutputMutex);
		std::printf("    %s\n", Message.c_str());
	}

	void FTest::Skip(const std::string& Reason)
	{
		bSkipped = true;
		SkipReason = Reason;
	}
}

int main(int ArgCount, char** Args)
{
	using namespace GitUnrealTesting;

	std::string Filter;
	bool bList = false;
	for (int Index = 1; Index < ArgCount; ++Index)
	{
		if (std::strcmp(Args[Index], "--list") == 0)
		{
			bList = true;
		}
		else if (std::strcmp(Args[Index], "--verbose") == 0)
		{
			GVerbose = true;
		}
		else
		{
			Filter = Args[Index];
		}
	}

	std::vector<FTest*> Tests = AllTests();
	std::sort(Tests.begin(), Tests.end(), [](const FTest* A, const FTest* B) { return A->GetName() < B->GetName(); });
	if (bList)
	{
		for (const FTest* Test : Tests)
		{
			if (Filter.empty() || Test->GetName().find(Filter) != std::string::npos)
			{
				std::printf("%s\n", Test->GetName().c_str());
			}
		}
		return 0;
	}

	// Core log lines go to the output, attributed to the running test. Verbose lines only with --verbose.
	GitUnreal::SetLogSink([](GitUnreal::ELogLevel Level, const std::string& Message)
	{
		if (Level == GitUnreal::ELogLevel::Verbose && !GVerbose)
		{
			return;
		}
		static const char* const Names[] = { "verbose", "info", "warning", "error" };
		std::lock_guard<std::mutex> Lock(GOutputMutex);
		std::printf("    [log %s] %s\n", Names[static_cast<int>(Level)], Message.c_str());
	});

	std::printf("Tests root: %s\n", GitUnrealTests::GetTestsRoot().c_str());
	std::printf("Commit tests: %s\n\n", GitUnrealTests::AreCommitTestsAllowed() ? "on" : "off (set GITUNREAL_TEST_COMMITS=1 to run them)");

	int Passed = 0, Failed = 0, Skipped = 0;
	std::vector<std::string> FailedNames;
	for (FTest* Test : Tests)
	{
		if (!Filter.empty() && Test->GetName().find(Filter) == std::string::npos)
		{
			continue;
		}
		std::printf("%s\n", Test->GetName().c_str());
		std::fflush(stdout);
		GCurrentTest = Test;
		const double Start = GitUnreal::NowSeconds();
		const bool bResult = Test->RunTest();
		const double Seconds = GitUnreal::NowSeconds() - Start;
		GCurrentTest = nullptr;

		if (Test->bSkipped && Test->Errors.empty())
		{
			++Skipped;
			std::printf("  SKIP (%s)\n", Test->SkipReason.c_str());
		}
		else if (bResult && Test->Errors.empty())
		{
			++Passed;
			std::printf("  PASS (%.2f s)\n", Seconds);
		}
		else
		{
			++Failed;
			FailedNames.push_back(Test->GetName());
			std::printf("  FAIL (%.2f s)\n", Seconds);
		}
		std::fflush(stdout);
	}

	std::printf("\n%d passed, %d failed, %d skipped\n", Passed, Failed, Skipped);
	for (const std::string& Name : FailedNames)
	{
		std::printf("  failed: %s\n", Name.c_str());
	}
	return Failed == 0 && (Passed + Skipped) > 0 ? 0 : 1;
}
