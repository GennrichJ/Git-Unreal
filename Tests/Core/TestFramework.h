#pragma once

// A small test framework for the core tests, with no dependencies. Tests read like Unreal automation tests
// (TestTrue, TestEqual, AddError, ...) so the two suites stay easy to compare.
//
//   GITUNREAL_TEST(FMyTest, "GitUnreal.Area.Name")
//   {
//       TestTrue("it works", Works());
//       return true;
//   }
//
// Run: GitUnrealTests [filter] [--list] [--verbose]. The filter is a substring of the test name.

#include "GitUnrealCommon.h"

#include <string>
#include <type_traits>
#include <vector>

namespace GitUnrealTesting
{
	class FTest
	{
	public:
		explicit FTest(const char* InName);
		virtual ~FTest() = default;

		/** The test body. Returning false counts as a failure (with or without errors added). */
		virtual bool RunTest() = 0;

		const std::string& GetName() const { return Name; }

		bool TestTrue(const std::string& What, bool bValue);
		bool TestFalse(const std::string& What, bool bValue) { return TestTrue(What, !bValue); }

		template<typename A, typename B>
		bool TestEqual(const std::string& What, const A& Actual, const B& Expected)
		{
			if (Actual == Expected)
			{
				return true;
			}
			AddError(What + ": expected " + Show(Expected) + ", got " + Show(Actual));
			return false;
		}

		template<typename A, typename B>
		bool TestNotEqual(const std::string& What, const A& Actual, const B& NotExpected)
		{
			if (!(Actual == NotExpected))
			{
				return true;
			}
			AddError(What + ": did not expect " + Show(Actual));
			return false;
		}

		void AddError(const std::string& Message);
		void AddWarning(const std::string& Message);
		void AddInfo(const std::string& Message);

		/** Marks the test skipped (for example a commit test without GITUNREAL_TEST_COMMITS). Return true after it. */
		void Skip(const std::string& Reason);

		// Results, read by the runner.
		std::vector<std::string> Errors;
		bool bSkipped = false;
		std::string SkipReason;

	private:
		static std::string Show(const std::string& Value) { return "\"" + Value + "\""; }
		static std::string Show(const char* Value) { return "\"" + std::string(Value) + "\""; }
		static std::string Show(char Value) { return std::string("'") + Value + "'"; }
		static std::string Show(bool Value) { return Value ? "true" : "false"; }
		template<typename T>
		static std::string Show(const T& Value)
		{
			if constexpr (std::is_enum_v<T>)
			{
				return std::to_string(static_cast<long long>(Value));
			}
			else if constexpr (std::is_arithmetic_v<T>)
			{
				return std::to_string(Value);
			}
			else
			{
				return "(value)";
			}
		}

		std::string Name;
	};

	std::vector<FTest*>& AllTests();
}

#define GITUNREAL_TEST(ClassName, TestName)                                         \
	class ClassName : public GitUnrealTesting::FTest                                \
	{                                                                               \
	public:                                                                         \
		ClassName() : FTest(TestName) {}                                            \
		bool RunTest() override;                                                    \
	};                                                                              \
	static ClassName ClassName##Instance;                                           \
	bool ClassName::RunTest()
