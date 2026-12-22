#pragma once

// Shared by the commit, workflow and fault tests.

#include "TestFramework.h"

#include "GitUnrealLockManager.h"
#include "GitUnrealRepository.h"
#include "GitUnrealStatus.h"
#include "GitUnrealTestSupport.h"
#include "GitUnrealWorkflow.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>

namespace GitUnrealCommitTests
{
	/** Skips the test unless commits are allowed. */
	inline bool SkipUnlessCommitsAllowed(GitUnrealTesting::FTest& Test)
	{
		if (GitUnrealTests::AreCommitTestsAllowed())
		{
			return false;
		}
		Test.Skip("creates commits; set GITUNREAL_TEST_COMMITS=1 (Tools/RunCommitTests.ps1) to run it");
		return true;
	}

	inline std::string Read(const GitUnrealTests::FTempRepo& Repo, const std::string& Path)
	{
		return Repo.ReadFile(Path);
	}

	inline bool Exists(const GitUnrealTests::FTempRepo& Repo, const std::string& Path)
	{
		return GitUnreal::FileExists(GitUnreal::JoinPath(Repo.Root, Path));
	}

	inline std::string GitOutput(const GitUnrealTests::FTempRepo& Repo, const std::vector<std::string>& Arguments)
	{
		return GitUnreal::Trim(Repo.Repository->RunGit(Arguments).StdOutString());
	}

	inline std::vector<std::string> CommitFiles(const GitUnrealTests::FTempRepo& Repo, const std::string& Commit)
	{
		const FGitProcessResult Result = Repo.Repository->RunGit({ "show", "-z", "--name-only", "--no-renames", "--format=", Commit });
		std::vector<std::string> Files;
		for (const std::string& File : FGitRepository::SplitNulSeparated(Result.StdOut))
		{
			const size_t First = File.find_first_not_of('\n');
			if (First != std::string::npos)
			{
				Files.push_back(File.substr(First));
			}
		}
		std::sort(Files.begin(), Files.end());
		return Files;
	}

	inline std::optional<FGitStatusEntry> Entry(const GitUnrealTests::FTempRepo& Repo, const std::string& Path)
	{
		FGitStatusSnapshot Snapshot;
		std::string Error;
		Repo.Repository->GetStatus(Snapshot, Error);
		for (const FGitStatusEntry& Item : Snapshot.Entries)
		{
			if (Item.Path == Path)
			{
				return Item;
			}
		}
		return std::nullopt;
	}

	/** Paths compare as the workflow compares them: case ignored. */
	inline bool Has(const std::vector<std::string>& Paths, const std::string& Path)
	{
		for (const std::string& Item : Paths)
		{
			if (GitUnreal::EqualsIgnoreCaseAscii(Item, Path))
			{
				return true;
			}
		}
		return false;
	}

	inline bool AnyContains(const std::vector<std::string>& Messages, const std::string& Part)
	{
		for (const std::string& Message : Messages)
		{
			if (GitUnreal::Contains(Message, Part))
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * A "server" (bare repository), our clone with an initial pushed commit, a teammate's clone, and a
	 * mock lock server for us.
	 */
	struct FWorkflowFixture
	{
		GitUnrealTests::FTempBareRepo Origin;
		GitUnrealTests::FTempRepo Me;
		std::unique_ptr<GitUnrealTests::FTempRepo> Teammate;
		GitUnrealTests::FMockLfsServer Server;
		std::shared_ptr<FGitLockManager> Locks;
		std::unique_ptr<FGitWorkflow> Workflow;
		std::string Error;
		/** Lock request retries (fault tests lower it, so a failing server fails fast). */
		int MaxLockRetries = 5;

		bool Setup()
		{
			if (!Origin.IsValid() || !Me.IsValid() || !Server.Start())
			{
				Error = "setup: " + Origin.Error + " " + Me.Error;
				return false;
			}
			Me.WriteFile(".gitattributes", "*.uasset lockable\n");
			Me.WriteFile("Content/A.uasset", "a v1");
			Me.WriteFile("Content/B.uasset", "b v1");
			Me.WriteFile("Content/C.uasset", "c v1");
			Me.WriteFile("Shared.txt", "shared v1");
			Me.WriteFile("Notes.txt", "notes v1");
			Me.WriteFile("Other.txt", "other v1");
			if (!Me.Commit("initial") || !Me.AddOrigin(Origin) || !Me.PushToOrigin())
			{
				Error = "initial push: " + Me.Error;
				return false;
			}
			for (const char* Asset : { "Content/A.uasset", "Content/B.uasset", "Content/C.uasset" })
			{
				GitUnreal::SetReadOnly(GitUnreal::JoinPath(Me.Root, Asset), true); // as git-lfs leaves unlocked lockable files
			}

			Teammate = std::make_unique<GitUnrealTests::FTempRepo>(Origin);
			if (!Teammate->IsValid())
			{
				Error = "teammate clone: " + Teammate->Error;
				return false;
			}

			FGitLfsLockClientSettings Settings;
			Settings.EndpointUrl = Server.EndpointUrl();
			Settings.RefName = "refs/heads/main";
			Settings.MaxRetries = MaxLockRetries;
			Locks = std::make_shared<FGitLockManager>(Me.Repository, std::make_shared<FGitLfsLockClient>(Settings, nullptr));

			FGitWorkflowSettings WorkflowSettings;
			WorkflowSettings.BackupRoot = GitUnreal::JoinPath(Me.Repository->GetGitDir(), "gitunreal-test-backup"); // inside .git: deleted with the repo
			Workflow = std::make_unique<FGitWorkflow>(Me.Repository, Locks, WorkflowSettings);
			return true;
		}

		/** The teammate changes files and pushes. */
		bool TeammatePushes(const std::map<std::string, std::string>& Files)
		{
			for (const auto& File : Files)
			{
				GitUnreal::SetReadOnly(GitUnreal::JoinPath(Teammate->Root, File.first), false);
				Teammate->WriteFile(File.first, File.second);
			}
			if (!Teammate->Commit("teammate change") || !Teammate->PushToOrigin())
			{
				Error = "teammate push: " + Teammate->Error;
				return false;
			}
			return true;
		}
	};
}
