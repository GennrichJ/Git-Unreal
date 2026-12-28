// The provider driven through ISourceControlProvider, the way the editor drives it, against throwaway repositories.
// GitUnreal.Provider.* never commits. GitUnreal.Commit.Provider.* commits and pushes to a throwaway bare
// repository, so it only runs through Tools/RunCommitTests.ps1.

#if WITH_DEV_AUTOMATION_TESTS

#include "CoreMinimal.h"
#include "GitUnrealChangelist.h"
#include "GitUnrealMenus.h"
#include "GitUnrealProcess.h"
#include "GitUnrealProvider.h"
#include "GitUnrealRepository.h"
#include "GitUnrealSettings.h"
#include "GitUnrealConversions.h"
#include "GitUnrealTestSupport.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Curves/CurveFloat.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/Level.h"
#include "Engine/LevelStreamingAlwaysLoaded.h"
#include "Engine/TargetPoint.h"
#include "Engine/World.h"
#include "EditorLevelUtils.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "ISourceControlRevision.h"
#include "ISourceControlModule.h"
#include "ISourceControlState.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "LevelInstance/LevelInstanceActor.h"
#include "LevelInstance/LevelInstanceSubsystem.h"
#include "Misc/AutomationTest.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "SourceControlOperations.h"
#include "SourceControlPreferences.h"
#include "ToolMenus.h"
#include "UObject/Package.h"
#include "UObject/PackageReload.h"
#include "UObject/SavePackage.h"

#include <algorithm>

namespace GitUnrealProviderTestsPrivate
{
	/** The throwaway repositories go under the project's Saved folder. */
	const FDelayedAutoRegisterHelper ProviderTestSetRoot(EDelayedRegisterRunPhase::EndOfEngineInit, []()
	{
		GitUnrealTests::SetTestsRoot(GitUnrealUe::ToStd(FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("GitUnrealTests"))));
	});

	/**
	 * Runs an operation asynchronously and ticks the engine and the provider until it completes, the way the
	 * editor's frame loop does.
	 */
	ECommandResult::Type ProviderTestRun(FGitUnrealProvider& Provider, const FSourceControlOperationRef& Operation, const TArray<FString>& Files = TArray<FString>(), const FSourceControlChangelistPtr& Changelist = nullptr)
	{
		TOptional<ECommandResult::Type> Result;
		Provider.Execute(Operation, Changelist, Files, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateLambda([&Result](const FSourceControlOperationRef&, ECommandResult::Type InResult) { Result = InResult; }));
		const double Start = FPlatformTime::Seconds();
		double Last = Start;
		while (!Result.IsSet() && FPlatformTime::Seconds() - Start < 120.0)
		{
			const double Now = FPlatformTime::Seconds();
			FTSTicker::GetCoreTicker().Tick(static_cast<float>(Now - Last));
			Last = Now;
			Provider.Tick();
			FPlatformProcess::Sleep(0.005f);
		}
		return Result.Get(ECommandResult::Failed);
	}

	FSourceControlStatePtr ProviderTestState(FGitUnrealProvider& Provider, const FString& File, bool bUpdate = true)
	{
		if (bUpdate)
		{
			ProviderTestRun(Provider, ISourceControlOperation::Create<FUpdateStatus>(), TArray<FString>{ File });
		}
		TArray<FSourceControlStateRef> States;
		Provider.GetState(TArray<FString>{ File }, States, EStateCacheUsage::Use);
		return States.Num() == 1 ? FSourceControlStatePtr(States[0]) : nullptr;
	}

	FString ProviderTestRead(const FString& Path)
	{
		FString Text;
		FFileHelper::LoadFileToString(Text, *Path);
		return Text;
	}

	/** Saving queues asset validation, which would run after the test, on assets that are gone. Off in this scope, in memory only. */
	struct FProviderTestNoValidation
	{
		FProviderTestNoValidation()
		{
			if (UClass* Class = FindObject<UClass>(nullptr, TEXT("/Script/DataValidation.DataValidationSettings")))
			{
				Settings = Class->GetDefaultObject();
				Property = FindFProperty<FBoolProperty>(Class, TEXT("bValidateOnSave"));
			}
			if (Property)
			{
				bPrevious = Property->GetPropertyValue_InContainer(Settings);
				Property->SetPropertyValue_InContainer(Settings, false);
			}
		}
		~FProviderTestNoValidation()
		{
			if (Property)
			{
				Property->SetPropertyValue_InContainer(Settings, bPrevious);
			}
		}
		UObject* Settings = nullptr;
		const FBoolProperty* Property = nullptr;
		bool bPrevious = false;
	};

	/** An LFS file whose content wasn't downloaded. */
	const std::string ProviderTestPointer = "version https://git-lfs.github.com/spec/v1\noid sha256:" + std::string(64, 'a') + "\nsize 12345\n";

	bool ProviderTestSave(UPackage* Package, UObject* Asset, const FString& Filename)
	{
		FSavePackageArgs Args;
		Args.TopLevelFlags = Asset ? RF_Public | RF_Standalone : RF_Standalone;
		return UPackage::SavePackage(Package, Asset, *Filename, Args);
	}

	/** Lets go of a test's assets, so their files can be deleted. */
	void ProviderTestRelease(const TArray<FString>& PackageNames)
	{
		for (const FString& Name : PackageNames)
		{
			if (UPackage* Package = FindPackage(nullptr, *Name))
			{
				ResetLoaders(Package);
				ForEachObjectWithPackage(Package, [](UObject* Object) { Object->ClearFlags(RF_Standalone); return true; });
			}
		}
	}

	/** The files in the default changelist, relative to Root, as "a|b|c". "(failed)" if it can't be read. */
	FString ProviderTestChangelist(FGitUnrealProvider& Provider, const FString& Root, EStateCacheUsage::Type Usage = EStateCacheUsage::Use)
	{
		TArray<FSourceControlChangelistStateRef> States;
		if (Provider.GetState(Provider.GetChangelists(EStateCacheUsage::Use), States, Usage) != ECommandResult::Succeeded || States.Num() != 1)
		{
			return TEXT("(failed)");
		}
		TArray<FString> Names;
		for (const FSourceControlStateRef& File : States[0]->GetFilesStates())
		{
			FString Name = File->GetFilename();
			Name.RemoveFromStart(Root + TEXT("/"));
			Names.Add(Name);
		}
		return FString::Join(Names, TEXT("|"));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderBasicTest, "GitUnreal.Provider.Basic",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderBasicTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;

	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue(FString::Printf(TEXT("temp repo (%s)"), *GitUnrealUe::ToUe(Temp.Error)), Temp.IsValid()))
	{
		return false;
	}
	Temp.WriteFile(".gitattributes", "*.uasset lockable\n");
	Temp.WriteFile("Notes.txt", "notes");
	Temp.WriteFile("Content/New.uasset", "asset");
	Temp.WriteFile("Content/Sub/Deep.txt", "deep");

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
	Provider.Init();
	if (!TestTrue(TEXT("provider available"), Provider.IsAvailable()))
	{
		return false;
	}
	TestEqual(TEXT("name"), Provider.GetName(), FName("Git-Unreal"));
	TestTrue(TEXT("uses checkout"), Provider.UsesCheckout());
	TestTrue(TEXT("connect"), Provider.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);

	const FString Notes = GitUnrealUe::ToUe(Temp.Root) / TEXT("Notes.txt");
	const FString Asset = GitUnrealUe::ToUe(Temp.Root) / TEXT("Content/New.uasset");
	const FString Deep = GitUnrealUe::ToUe(Temp.Root) / TEXT("Content/Sub/Deep.txt");

	FSourceControlStatePtr State = ProviderTestState(Provider, Notes);
	TestTrue(TEXT("untracked file can be added"), State.IsValid() && State->CanAdd() && !State->IsSourceControlled());

	// A folder request reports the files under it.
	Provider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), TArray<FString>{ GitUnrealUe::ToUe(Temp.Root) / TEXT("Content") });
	State = ProviderTestState(Provider, Deep, false);
	TestTrue(TEXT("file in an untracked folder reported by a folder request"), State.IsValid() && State->CanAdd());

	// Mark for add, then revert: the file is unstaged and stays on disk.
	TestTrue(TEXT("mark for add"), Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ Notes, Asset }) == ECommandResult::Succeeded);
	State = ProviderTestState(Provider, Notes, false);
	TestTrue(TEXT("added"), State.IsValid() && State->IsAdded() && State->IsSourceControlled() && State->CanCheckIn());
	State = ProviderTestState(Provider, Asset, false);
	TestTrue(TEXT("new lockable file: added, editable, no checkout needed"), State.IsValid() && State->IsAdded() && State->CanEdit() && !State->CanCheckout() && State->CanCheckIn());

	// Without a lock server a lockable file is an ordinary file: no checkout is offered, and one that arrives
	// anyway fails rather than reporting a lock it didn't take.
	AddExpectedError(TEXT("no Git LFS lock server"), EAutomationExpectedErrorFlags::Contains, 0);
	TestTrue(TEXT("check out without a lock server fails"), Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ Asset }) == ECommandResult::Failed);
	State = ProviderTestState(Provider, Asset, false);
	TestTrue(TEXT("still added, no checkout offered"), State.IsValid() && State->IsAdded() && !State->CanCheckout());

	TestTrue(TEXT("revert"), Provider.Execute(ISourceControlOperation::Create<FRevert>(), TArray<FString>{ Notes }) == ECommandResult::Succeeded);
	State = ProviderTestState(Provider, Notes, false);
	TestTrue(TEXT("untracked again"), State.IsValid() && State->CanAdd());
	// The editor preference decides whether reverting a new file deletes it (it is backed up either way).
	TestEqual(TEXT("new file kept or deleted as the preference says"), IFileManager::Get().FileExists(*Notes), !USourceControlPreferences::ShouldDeleteNewFilesOnRevert());

	// Files outside the repository are unknown, not errors.
	State = ProviderTestState(Provider, FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Config/BaseEngine.ini")));
	TestTrue(TEXT("outside the repository: unknown"), State.IsValid() && State->IsUnknown());

	// An operation on one must fail, not succeed without doing anything.
	{
		const FString OutsideFile = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Config/BaseEngine.ini"));
		AddExpectedError(TEXT("is not a file in the repository"), EAutomationExpectedErrorFlags::Contains, 0);
		TestTrue(TEXT("check out outside the repository fails"), Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ OutsideFile }) == ECommandResult::Failed);
		TestTrue(TEXT("mark for add fails as a whole"), Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ Deep, OutsideFile }) == ECommandResult::Failed);
		State = ProviderTestState(Provider, Deep);
		TestTrue(TEXT("nothing was added"), State.IsValid() && State->CanAdd());
	}

	TestFalse(TEXT("copy not supported"), Provider.CanExecuteOperation(ISourceControlOperation::Create<FCopy>()));
	AddExpectedError(TEXT("is not supported by Git-Unreal"), EAutomationExpectedErrorFlags::Contains, 1);
	TestTrue(TEXT("unsupported operation fails cleanly"), Provider.Execute(ISourceControlOperation::Create<FCopy>(), TArray<FString>{ Notes }) == ECommandResult::Failed);

	// Asynchronous operations complete through Tick.
	bool bCompleted = false;
	Provider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), TArray<FString>{ Notes }, EConcurrency::Asynchronous,
		FSourceControlOperationComplete::CreateLambda([&bCompleted](const FSourceControlOperationRef&, ECommandResult::Type) { bCompleted = true; }));
	const double Start = FPlatformTime::Seconds();
	while (!bCompleted && FPlatformTime::Seconds() - Start < 30.0)
	{
		Provider.Tick();
		FPlatformProcess::Sleep(0.01f);
	}
	TestTrue(TEXT("async completion"), bCompleted);

	Provider.Close();
	TestFalse(TEXT("closed"), Provider.IsAvailable());

	// Credentials in a remote's URL are never shown (the status text also goes into bug reports).
	Temp.Git({ "remote", "add", "origin", "https://someone:SecretToken@example.invalid/org/repo.git" });
	{
		FGitUnrealProvider WithToken;
		WithToken.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
		WithToken.Init(false);
		const FString StatusText = WithToken.GetStatusText().ToString();
		TestTrue(TEXT("remote shown"), StatusText.Contains(TEXT("https://example.invalid/org/repo.git")));
		TestFalse(TEXT("token not shown"), StatusText.Contains(TEXT("SecretToken")));
		WithToken.Close();
	}
	Temp.Git({ "remote", "remove", "origin" });

	// lfs.url alone (no remote) is enough to enable locking, as it is for git-lfs. Init makes no network calls.
	Temp.Git({ "config", "lfs.url", "http://localhost:1/info/lfs" });
	FGitUnrealProvider WithLfsUrl;
	WithLfsUrl.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
	WithLfsUrl.Init(false);
	TestTrue(FString::Printf(TEXT("locking from lfs.url (%s)"), *WithLfsUrl.GetStatusText().ToString()), !WithLfsUrl.GetStatusText().ToString().Contains(TEXT("Locking: off")));
	WithLfsUrl.Close();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderGameThreadWorkTest, "GitUnreal.Provider.GameThreadWork",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderGameThreadWorkTest::RunTest(const FString& Parameters)
{
	FGitUnrealProvider Provider;

	// Nobody ticks the provider in time: the waiter gives up, and the work must not run afterwards.
	bool bLateRan = false;
	TFuture<bool> TimedOut = Async(EAsyncExecution::Thread, [&Provider, &bLateRan]()
	{
		return Provider.RunOnGameThreadAndWait([&bLateRan]() { bLateRan = true; }, 0.2);
	});
	TestFalse(TEXT("gave up"), TimedOut.Get());
	Provider.Tick();
	TestFalse(TEXT("abandoned work never runs"), bLateRan);

	// Work that already started is waited for, even past the time limit.
	bool bFinished = false;
	TFuture<bool> Slow = Async(EAsyncExecution::Thread, [&Provider, &bFinished]()
	{
		return Provider.RunOnGameThreadAndWait([&bFinished]() { FPlatformProcess::Sleep(2.0f); bFinished = true; }, 1.0);
	});
	while (!Slow.IsReady())
	{
		Provider.Tick();
		FPlatformProcess::Sleep(0.005f);
	}
	TestTrue(TEXT("waited for running work"), Slow.Get() && bFinished);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderChangelistTest, "GitUnreal.Provider.Changelist",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderChangelistTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;

	// What belongs in it, for the states a repository without commits can't produce.
	{
		auto Belongs = [](EGitUnrealWorkingState State, bool bLockedByUs = false, bool bUnpushed = false, const TCHAR* Owner = TEXT(""), bool bNotAtHead = false)
		{
			FGitUnrealFileData Data;
			Data.State = State;
			Data.bLockedByUs = bLockedByUs;
			Data.bUnpushed = bUnpushed;
			Data.LockOwner = Owner;
			Data.bNotAtHead = bNotAtHead;
			return Data.BelongsInChangelist();
		};
		using EState = EGitUnrealWorkingState;
		for (const EState State : { EState::Added, EState::Modified, EState::Deleted, EState::Renamed, EState::Conflicted })
		{
			TestTrue(TEXT("changed files belong"), Belongs(State));
		}
		TestTrue(TEXT("locked by us belongs"), Belongs(EState::Unchanged, true));
		TestTrue(TEXT("unpushed belongs"), Belongs(EState::Unchanged, false, true));
		TestFalse(TEXT("unchanged doesn't"), Belongs(EState::Unchanged));
		TestFalse(TEXT("locked by someone else doesn't"), Belongs(EState::Unchanged, false, false, TEXT("someone")));
		TestFalse(TEXT("out of date doesn't"), Belongs(EState::Unchanged, false, false, TEXT(""), true));
		for (const EState State : { EState::Untracked, EState::Ignored, EState::Unknown })
		{
			TestFalse(TEXT("untracked, ignored and unknown don't, even locked"), Belongs(State, true));
		}
	}

	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue(FString::Printf(TEXT("temp repo (%s)"), *GitUnrealUe::ToUe(Temp.Error)), Temp.IsValid()))
	{
		return false;
	}
	for (const char* File : { "A.txt", "B.txt", "C.txt", "D.txt", "Untracked.txt" })
	{
		Temp.WriteFile(File, "v1");
	}
	const FString Root = GitUnrealUe::ToUe(Temp.Root);
	const FString A = Root / TEXT("A.txt");
	const FString B = Root / TEXT("B.txt");
	const FString C = Root / TEXT("C.txt");
	const FString Untracked = Root / TEXT("Untracked.txt");

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(Root);
	TestEqual(TEXT("not connected: no changelists"), Provider.GetChangelists(EStateCacheUsage::Use).Num(), 0);
	Provider.Init();
	TestTrue(TEXT("uses changelists"), Provider.UsesChangelists());
	const TArray<FSourceControlChangelistRef> Changelists = Provider.GetChangelists(EStateCacheUsage::Use);
	if (!TestEqual(TEXT("one changelist"), Changelists.Num(), 1))
	{
		return false;
	}
	const FSourceControlChangelistRef Default = Changelists[0];
	TestTrue(TEXT("default, not deletable"), Default->IsDefault() && !Default->CanDelete());
	AddExpectedError(TEXT("was refused"), EAutomationExpectedErrorFlags::Contains, 0);
	AddExpectedError(TEXT("is not supported by Git-Unreal"), EAutomationExpectedErrorFlags::Contains, 0);

	auto Revert = []() { return ISourceControlOperation::Create<FRevert>(); };
	TestTrue(TEXT("refused before the first status read"), ProviderTestRun(Provider, Revert(), {}, Default) == ECommandResult::Failed);
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	TestEqual(TEXT("untracked files aren't in it"), ProviderTestChangelist(Provider, Root), FString());
	TestTrue(TEXT("empty: refused"), ProviderTestRun(Provider, Revert(), {}, Default) == ECommandResult::Failed);

	// Listeners (the window) must find the new contents when they are told that states changed.
	FString Seen;
	const FDelegateHandle Handle = Provider.RegisterSourceControlStateChanged_Handle(FSourceControlStateChanged::FDelegate::CreateLambda([&]() { Seen = ProviderTestChangelist(Provider, Root); }));
	TestTrue(TEXT("add A and B"), ProviderTestRun(Provider, ISourceControlOperation::Create<FMarkForAdd>(), { A, B }) == ECommandResult::Succeeded);
	TestEqual(TEXT("added files are in it"), ProviderTestChangelist(Provider, Root), FString(TEXT("A.txt|B.txt")));
	TestEqual(TEXT("listeners see them"), Seen, FString(TEXT("A.txt|B.txt")));
	Temp.WriteFile("A.txt", "v2");
	TSharedRef<FUpdatePendingChangelistsStatus> Refresh = ISourceControlOperation::Create<FUpdatePendingChangelistsStatus>();
	Refresh->SetUpdateAllChangelists(true);
	TestTrue(TEXT("refresh is supported"), Provider.CanExecuteOperation(Refresh));
	TestTrue(TEXT("refresh"), ProviderTestRun(Provider, Refresh) == ECommandResult::Succeeded);
	TestEqual(TEXT("still in it after an edit"), ProviderTestChangelist(Provider, Root), FString(TEXT("A.txt|B.txt")));

	// A changelist that isn't ours.
	const FSourceControlChangelistRef Other = MakeShared<FGitUnrealChangelist, ESPMode::ThreadSafe>();
	TArray<FSourceControlChangelistStateRef> OtherStates;
	TestTrue(TEXT("unknown changelist has no state"), Provider.GetState(TArray<FSourceControlChangelistRef>{ Other }, OtherStates, EStateCacheUsage::Use) == ECommandResult::Failed && OtherStates.Num() == 0);
	TestTrue(TEXT("revert of an unknown changelist refused"), ProviderTestRun(Provider, Revert(), {}, Other) == ECommandResult::Failed);
	TestTrue(TEXT("also with files"), ProviderTestRun(Provider, Revert(), { A }, Other) == ECommandResult::Failed);
	TSharedRef<FUpdatePendingChangelistsStatus> RefreshOther = ISourceControlOperation::Create<FUpdatePendingChangelistsStatus>();
	RefreshOther->SetChangelistsToUpdate(TArray<FSourceControlChangelistRef>{ Other });
	TestTrue(TEXT("refresh of an unknown changelist refused"), ProviderTestRun(Provider, RefreshOther) == ECommandResult::Failed);
	TestTrue(TEXT("refresh of no changelist refused"), ProviderTestRun(Provider, ISourceControlOperation::Create<FUpdatePendingChangelistsStatus>()) == ECommandResult::Failed);

	// Operations the window offers that git has no counterpart for, and ones that need files.
	const TArray<FSourceControlOperationRef> Unsupported = {
		ISourceControlOperation::Create<FNewChangelist>(), ISourceControlOperation::Create<FEditChangelist>(), ISourceControlOperation::Create<FDeleteChangelist>(),
		ISourceControlOperation::Create<FMoveToChangelist>(), ISourceControlOperation::Create<FShelve>(), ISourceControlOperation::Create<FUnshelve>(),
		ISourceControlOperation::Create<FDeleteShelved>() };
	for (const FSourceControlOperationRef& Operation : Unsupported)
	{
		const FString Name = Operation->GetName().ToString();
		TestFalse(Name + TEXT(" not supported"), Provider.CanExecuteOperation(Operation));
		TestTrue(Name + TEXT(" fails"), ProviderTestRun(Provider, Operation, { A }, Default) == ECommandResult::Failed);
		TestTrue(Name + TEXT(" says why"), Operation->GetResultInfo().ErrorMessages.Num() > 0);
	}
	TestTrue(TEXT("check out needs files"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), {}, Default) == ECommandResult::Failed);
	TestEqual(TEXT("nothing changed"), ProviderTestChangelist(Provider, Root, EStateCacheUsage::ForceUpdate), FString(TEXT("A.txt|B.txt")));

	// The files a submit from the window would pick.
	{
		TArray<FString> Files;
		FText Error;
		TestTrue(TEXT("added file can be submitted"), GitUnrealMenus::GetFilesToSubmit(Provider, { A }, Files, Error) && Files.Num() == 1);
		TestFalse(TEXT("nothing to submit"), GitUnrealMenus::GetFilesToSubmit(Provider, { Untracked }, Files, Error));
		TestTrue(TEXT("and says so"), Files.Num() == 0 && !Error.IsEmpty());
	}

	// C arrives while the caller is still busy (no frame in between, as under the submit dialog): the
	// changelist stays as it was shown, and reverting it doesn't touch C.
	TestTrue(TEXT("add C"), Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ C }) == ECommandResult::Succeeded);
	TestEqual(TEXT("contents as shown"), ProviderTestChangelist(Provider, Root), FString(TEXT("A.txt|B.txt")));
	TestTrue(TEXT("revert the changelist"), Provider.Execute(Revert(), Default, TArray<FString>()) == ECommandResult::Succeeded);
	Provider.Tick();
	TestEqual(TEXT("A and B left, C arrived"), ProviderTestChangelist(Provider, Root), FString(TEXT("C.txt")));
	TestEqual(TEXT("listeners were told"), Seen, FString(TEXT("C.txt")));
	const FSourceControlStatePtr StateC = ProviderTestState(Provider, C);
	TestTrue(TEXT("C is still added"), StateC.IsValid() && StateC->IsAdded());

	// ForceUpdate notices changes made outside the editor.
	Temp.Git({ "add", "D.txt" });
	TestEqual(TEXT("force update"), ProviderTestChangelist(Provider, Root, EStateCacheUsage::ForceUpdate), FString(TEXT("C.txt|D.txt")));

	Provider.UnregisterSourceControlStateChanged_Handle(Handle);
	Provider.Close();
	TestTrue(TEXT("closed: no state"), ProviderTestChangelist(Provider, Root) == TEXT("(failed)"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderRevertUnchangedTest, "GitUnreal.Provider.RevertUnchanged",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderRevertUnchangedTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;

	GitUnrealTests::FTempRepo Temp;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue(TEXT("setup"), Temp.IsValid() && Server.Start()))
	{
		return false;
	}
	// Without commits, an ignored file is the way to get one git sees no changes in.
	Temp.WriteFile(".gitattributes", "*.uasset lockable\n*.dat lockable\n");
	Temp.WriteFile(".gitignore", "Clean.uasset\nUnsaved.dat\n");
	for (const char* File : { "Content/Clean.uasset", "Mounted/Unsaved.dat", "Content/Added.uasset" })
	{
		Temp.WriteFile(File, "v1");
	}
	Temp.Git({ "add", "Content/Added.uasset" });
	Temp.Git({ "config", "lfs.url", Server.EndpointUrl() });
	const FString Root = GitUnrealUe::ToUe(Temp.Root);
	const FString Clean = Root / TEXT("Content/Clean.uasset");
	const FString Unsaved = Root / TEXT("Mounted/Unsaved.dat");
	const FString Added = Root / TEXT("Content/Added.uasset");

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(Root);
	Provider.Init();
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	TestTrue(TEXT("check out"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), { Clean, Unsaved, Added }) == ECommandResult::Succeeded);
	TestEqual(TEXT("three locks"), Server.LockCount(), 3);

	// A pull outside the editor: git-lfs's hook makes a file we hold read-only. A status update repairs it.
	FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Clean, true);
	TestTrue(TEXT("status"), ProviderTestRun(Provider, ISourceControlOperation::Create<FUpdateStatus>(), { Clean }) == ECommandResult::Succeeded);
	TestFalse(TEXT("checked out, so writable"), FPlatformFileManager::Get().GetPlatformFile().IsReadOnly(*Clean));

	// The editor holds a version of one of them that isn't saved. (Its extension keeps the asset registry from
	// reading it, and complaining, when the folder is mounted.)
	const FString MountRoot = TEXT("/GitUnrealTestMount/");
	const FString MountFolder = Root / TEXT("Mounted/");
	FPackageName::RegisterMountPoint(MountRoot, MountFolder);
	UPackage* Package = CreatePackage(*(MountRoot + TEXT("Unsaved")));
	Package->SetDirtyFlag(true);

	TestTrue(TEXT("supported"), Provider.CanExecuteOperation(ISourceControlOperation::Create<FRevertUnchanged>()));
	TestTrue(TEXT("revert unchanged"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevertUnchanged>(), { Clean, Unsaved, Added }) == ECommandResult::Succeeded);
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	TestEqual(TEXT("only the unchanged file's lock is released"), Server.LockCount(), 2);
	TestTrue(TEXT("it is read-only again"), PlatformFile.IsReadOnly(*Clean));
	TestFalse(TEXT("the unsaved one stays writable"), PlatformFile.IsReadOnly(*Unsaved));
	TestFalse(TEXT("the added one stays writable"), PlatformFile.IsReadOnly(*Added));

	// Saved again (or closed) without changes.
	Package->SetDirtyFlag(false);
	Package->MarkAsGarbage();
	FPackageName::UnRegisterMountPoint(MountRoot, MountFolder);
	TestTrue(TEXT("again, by changelist"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevertUnchanged>(), {}, Provider.GetChangelists(EStateCacheUsage::Use)[0]) == ECommandResult::Succeeded);
	TestEqual(TEXT("the changelist holds only the added file, which has changes"), Server.LockCount(), 2);
	TestTrue(TEXT("again, by file"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevertUnchanged>(), { Unsaved }) == ECommandResult::Succeeded);
	TestEqual(TEXT("released"), Server.LockCount(), 1);
	TestEqual(TEXT("content untouched"), ProviderTestRead(Added), FString(TEXT("v1")));

	Provider.Close();
	return true;
}

// What happens to loaded assets around a sync, without git doing one: the hooks are called as FGitWorkflow calls them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderSyncRestartTest, "GitUnreal.Provider.SyncRestart",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderSyncRestartTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue(TEXT("temp repo"), Temp.IsValid()))
	{
		return false;
	}
	Temp.WriteFile("Content/Keep.txt", "keep");
	Temp.WriteFile("Content/NotSynced.locktest", "lockable");
	Temp.WriteFile(".gitattributes", "*.locktest lockable\n");
	const FString Content = GitUnrealUe::ToUe(Temp.Root) / TEXT("Content/");
	const FString Mount = TEXT("/GitUnrealSyncTest/");
	FPackageName::RegisterMountPoint(Mount, Content);
	ON_SCOPE_EXIT { FPackageName::UnRegisterMountPoint(Mount, Content); };

	// Two saved, loaded assets: one that can be reloaded, and a Blueprint.
	const FProviderTestNoValidation NoValidation;
	auto Save = [this, &Content](UObject* Asset)
	{
		TestTrue(TEXT("save ") + Asset->GetName(), ProviderTestSave(Asset->GetPackage(), Asset, Content / Asset->GetName() + TEXT(".uasset")));
	};
	UPackage* CurvePackage = CreatePackage(*(Mount + TEXT("Curve")));
	Save(NewObject<UCurveFloat>(CurvePackage, TEXT("Curve"), RF_Public | RF_Standalone));
	UPackage* BlueprintPackage = CreatePackage(*(Mount + TEXT("BP_Sync")));
	UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), BlueprintPackage, TEXT("BP_Sync"), BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	Save(Blueprint);
	const TWeakObjectPtr<UPackage> WeakCurve = CurvePackage;
	const TWeakObjectPtr<UPackage> WeakBlueprint = BlueprintPackage;

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
	Provider.Init();
	TestTrue(TEXT("connect"), Provider.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	TArray<FString> Asked;
	bool bAnswer = false;
	int32 Restarts = 0;
	Provider.SetRestartOverrides([&](const TArray<FString>& Packages) { Asked = Packages; return bAnswer; }, [&]() { ++Restarts; });
	auto IsLoadedAs = [](const TWeakObjectPtr<UPackage>& Package, const FString& Name) { return Package.IsValid() && Package->GetName() == Name; };

	// Sync Content must leave reloading to us.
	const TSharedRef<FSyncPreview> Preview = ISourceControlOperation::Create<FSyncPreview>();
	TestTrue(TEXT("sync preview supported"), Provider.CanExecuteOperation(Preview) && Provider.Execute(Preview, TArray<FString>{ Content }) == ECommandResult::Succeeded);
	TestEqual(TEXT("and names nothing to reload"), Preview->GetAffectedFiles().Num(), 0);

	// An unsaved asset blocks the sync, and nothing is asked.
	TArray<FString> InUse;
	FString Error;
	const TArray<FString> Incoming = { TEXT("Content/Curve.uasset"), TEXT("Content/BP_Sync.uasset"), TEXT("Content/Keep.txt") };
	CurvePackage->SetDirtyFlag(true);
	Provider.BeforeIncomingUpdate(Incoming, InUse, Error);
	TestTrue(TEXT("unsaved asset in use"), InUse.Num() == 1 && InUse[0] == TEXT("Content/Curve.uasset"));
	TestEqual(TEXT("nothing asked"), Asked.Num(), 0);
	CurvePackage->SetDirtyFlag(false);
	InUse.Reset();

	// Without a Blueprint: no question, and the asset is reloaded.
	TestTrue(TEXT("curve only: go ahead"), Provider.BeforeIncomingUpdate({ TEXT("Content/Curve.uasset") }, InUse, Error) && InUse.Num() == 0);
	Provider.AfterIncomingUpdate({ TEXT("Content/Curve.uasset") });
	Provider.Tick();
	TestEqual(TEXT("nothing asked for a curve"), Asked.Num(), 0);
	TestFalse(TEXT("old curve replaced"), IsLoadedAs(WeakCurve, Mount + TEXT("Curve")));
	TestNotNull(TEXT("new curve loaded"), FindObject<UCurveFloat>(nullptr, *(Mount + TEXT("Curve.Curve"))));

	// With one: declining stops the sync.
	TestFalse(TEXT("declined"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	TestTrue(TEXT("asked about the Blueprint only"), Asked.Num() == 1 && Asked[0] == Mount + TEXT("BP_Sync"));
	TestTrue(TEXT("says nothing changed"), Error.Contains(TEXT("nothing was changed")));
	const FString BlueprintFile = Content / TEXT("BP_Sync.uasset");
	TestTrue(TEXT("not stale after declining"), Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ BlueprintFile }) == ECommandResult::Succeeded);

	// Agreed, but then the sync failed, so nothing follows. The next sync must not reload that Blueprint.
	auto FindCurve = [&Mount]() { return FindPackage(nullptr, *(Mount + TEXT("Curve"))); };
	bAnswer = true;
	TestTrue(TEXT("agreed to a sync that fails"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	TWeakObjectPtr<UPackage> OldCurve = FindCurve();
	TestTrue(TEXT("next sync, curve only"), Provider.BeforeIncomingUpdate({ TEXT("Content/Curve.uasset") }, InUse, Error));
	Provider.AfterIncomingUpdate({ TEXT("Content/Curve.uasset") });
	Provider.Tick();
	TestFalse(TEXT("curve reloaded"), IsLoadedAs(OldCurve, Mount + TEXT("Curve")));
	TestTrue(TEXT("Blueprint of the failed sync not reloaded"), IsLoadedAs(WeakBlueprint, Mount + TEXT("BP_Sync")));
	TestEqual(TEXT("and no restart"), Restarts, 0);

	// A sync that starts before the last one's reload ran doesn't lose that reload.
	bAnswer = false;
	OldCurve = FindCurve();
	TestTrue(TEXT("curve again"), Provider.BeforeIncomingUpdate({ TEXT("Content/Curve.uasset") }, InUse, Error));
	Provider.AfterIncomingUpdate({ TEXT("Content/Curve.uasset") });
	TestFalse(TEXT("next sync declined"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	Provider.Tick();
	TestFalse(TEXT("curve still reloaded"), IsLoadedAs(OldCurve, Mount + TEXT("Curve")));

	// During a lighting build the editor can't restart, so the sync is refused without asking, and says why.
	TArray<FString> Notified;
	Provider.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
	bool bBuilding = true;
	Provider.SetBuildRunningOverride([&]() { return bBuilding; });
	bAnswer = true;
	int32 AskedBefore = Asked.Num();
	Error.Reset();
	TestFalse(TEXT("refused during a build"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	TestTrue(TEXT("says why"), Error.Contains(TEXT("build is running")) && Error.Contains(TEXT("Nothing was changed")));
	TestEqual(TEXT("without asking"), Asked.Num(), AskedBefore);
	Provider.Tick();
	TestTrue(TEXT("and shows it"), Notified.Num() == 1 && Notified[0].Contains(TEXT("build is running")));
	TestTrue(TEXT("a curve can still be synced"), Provider.BeforeIncomingUpdate({ TEXT("Content/Curve.uasset") }, InUse, Error));
	Notified.Reset();

	// The same during a play session, which a restart would end.
	bBuilding = false;
	bool bPlaying = true;
	Provider.SetPlayingOverride([&]() { return bPlaying; });
	Error.Reset();
	TestFalse(TEXT("refused while playing"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	TestTrue(TEXT("says to stop playing"), Error.Contains(TEXT("needs an editor restart. Stop playing")) && Error.Contains(TEXT("Nothing was changed")));
	TestEqual(TEXT("without asking either"), Asked.Num(), AskedBefore);
	Provider.Tick();
	TestTrue(TEXT("and shows that"), Notified.Num() == 1 && Notified[0].Contains(TEXT("Stop playing")));
	TestTrue(TEXT("a curve can be synced while playing"), Provider.BeforeIncomingUpdate({ TEXT("Content/Curve.uasset") }, InUse, Error));
	Notified.Reset();
	bPlaying = false;
	{
		// Started after the question.
		FGitUnrealProvider Late;
		Late.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
		Late.Init();
		TestTrue(TEXT("connect for the late play session"), Late.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
		Late.SetRestartOverrides([](const TArray<FString>&) { return true; }, [&]() { ++Restarts; });
		Late.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
		bool bLatePlay = false;
		Late.SetPlayingOverride([&]() { return bLatePlay; });
		TestTrue(TEXT("agreed before playing"), Late.BeforeIncomingUpdate(Incoming, InUse, Error));
		bLatePlay = true;
		AddExpectedError(TEXT("couldn't restart because a play session"), EAutomationExpectedErrorFlags::Contains, 1); // in the message log too
		Late.AfterIncomingUpdate(Incoming);
		Late.Tick();
		Late.Tick();
		TestEqual(TEXT("no restart while playing"), Restarts, 0);
		TestTrue(TEXT("explained while playing"), Notified.Num() == 1 && Notified[0].Contains(TEXT("play session")));
		Late.Close();
	}
	Notified.Reset();
	{
		// Started after the question: the sync is done, so all that's left is to explain. (Its own provider,
		// because these files now count as stale.)
		FGitUnrealProvider Late;
		Late.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
		Late.Init();
		TestTrue(TEXT("connect for the late build"), Late.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
		Late.SetRestartOverrides([](const TArray<FString>&) { return true; }, [&]() { ++Restarts; });
		Late.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
		bool bLateBuild = false;
		Late.SetBuildRunningOverride([&]() { return bLateBuild; });
		TestTrue(TEXT("agreed before the build"), Late.BeforeIncomingUpdate(Incoming, InUse, Error));
		bLateBuild = true;
		AddExpectedError(TEXT("couldn't restart because a lighting"), EAutomationExpectedErrorFlags::Contains, 1); // in the message log too
		Late.AfterIncomingUpdate(Incoming);
		Late.Tick();
		Late.Tick();
		TestEqual(TEXT("no restart during the build"), Restarts, 0);
		TestTrue(TEXT("explained"), Notified.Num() == 1 && Notified[0].Contains(TEXT("couldn't restart")));
		AddExpectedError(TEXT("Restart the editor first"), EAutomationExpectedErrorFlags::Contains, 0);
		TestTrue(TEXT("and the Blueprint is stale"), Late.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ BlueprintFile }) == ECommandResult::Failed);
		Late.Close();
	}
	Notified.Reset();
	bBuilding = false;

	// Agreeing restarts instead of reloading, and until then the old version can't go over the new one.
	bAnswer = true;
	TestTrue(TEXT("agreed"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	Provider.AfterIncomingUpdate(Incoming);
	TestEqual(TEXT("not restarted within the sync"), Restarts, 0);
	Provider.Tick();
	TestEqual(TEXT("restarted once"), Restarts, 1);
	TestTrue(TEXT("Blueprint not reloaded"), IsLoadedAs(WeakBlueprint, Mount + TEXT("BP_Sync")));
	for (const FSourceControlOperationRef& Operation : TArray<FSourceControlOperationRef>{ ISourceControlOperation::Create<FCheckOut>(), ISourceControlOperation::Create<FCheckIn>(), ISourceControlOperation::Create<FMarkForAdd>() })
	{
		TestTrue(Operation->GetName().ToString() + TEXT(" refused until the restart"), Provider.Execute(Operation, TArray<FString>{ BlueprintFile }) == ECommandResult::Failed);
	}
	TestTrue(TEXT("other files still work"), Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ Content / TEXT("Keep.txt") }) == ECommandResult::Succeeded);

	// Why a checkout failed is shown, one frame later: the editor's own message comes first and gives no reason.
	TestEqual(TEXT("not shown yet"), Notified.Num(), 0);
	Provider.Tick();
	TestTrue(TEXT("only the refused checkout is shown"), Notified.Num() == 1 && Notified[0].Contains(TEXT("Restart the editor first")));
	Notified.Reset();
	AddExpectedError(TEXT("no Git LFS lock server"), EAutomationExpectedErrorFlags::Contains, 0);
	TestTrue(TEXT("checkout without a lock server fails"), Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ Content / TEXT("NotSynced.locktest") }) == ECommandResult::Failed);
	Provider.Tick();
	TestTrue(TEXT("and says why"), Notified.Num() == 1 && Notified[0].Contains(TEXT("no Git LFS lock server")));

	Provider.Close();

	// An asset whose LFS content is missing keeps its old version, which can't go over the new one either. (A new
	// provider: the restart above already covers the curve in the old one.)
	FGitUnrealProvider Second;
	Second.SetRepositoryPathOverride(GitUnrealUe::ToUe(Temp.Root));
	Second.Init();
	TestTrue(TEXT("connect again"), Second.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	OldCurve = FindCurve();
	TestTrue(TEXT("curve without content"), Second.BeforeIncomingUpdate({ TEXT("Content/Curve.uasset") }, InUse, Error));
	Temp.WriteFile("Content/Curve.uasset", ProviderTestPointer);
	Second.AfterIncomingUpdate({ TEXT("Content/Curve.uasset") });
	Second.Tick();
	TestTrue(TEXT("not reloaded without its content"), IsLoadedAs(OldCurve, Mount + TEXT("Curve")));
	TestTrue(TEXT("and refused until the restart"), Second.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ Content / TEXT("Curve.uasset") }) == ECommandResult::Failed);
	Second.Close();
	ProviderTestRelease({ Mount + TEXT("Curve"), Mount + TEXT("BP_Sync") });
	return true;
}

// Actors saved as separate files: the open map is reloaded when a sync changes, adds or deletes one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderSyncMapTest, "GitUnreal.Provider.SyncMap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderSyncMapTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue(TEXT("temp repo"), Temp.IsValid()))
	{
		return false;
	}
	Temp.WriteFile("Content/Keep.txt", "keep");
	const FString Root = GitUnrealUe::ToUe(Temp.Root);
	const FString Content = Root / TEXT("Content/");
	const FString Mount = TEXT("/GitUnrealMapTest/");
	const FString MapName = Mount + TEXT("Map");
	FPackageName::RegisterMountPoint(Mount, Content);
	ON_SCOPE_EXIT { FPackageName::UnRegisterMountPoint(Mount, Content); };
	const FProviderTestNoValidation NoValidation;
	IFileManager& Files = IFileManager::Get();

	// A saved map with three actors, each in its own file.
	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	ON_SCOPE_EXIT { UEditorLoadingAndSavingUtils::NewBlankMap(false); }; // runs first: leave the map before it goes
	World->PersistentLevel->ConvertAllActorsToPackaging(true);
	TMap<FString, FString> ActorFiles;
	TArray<AActor*> Spawned;
	for (const TCHAR* Label : { TEXT("Changed"), TEXT("Added"), TEXT("Deleted") })
	{
		Spawned.Add(World->SpawnActor<ATargetPoint>());
		Spawned.Last()->SetActorLabel(Label);
	}
	if (!TestTrue(TEXT("save map"), UEditorLoadingAndSavingUtils::SaveMap(World, MapName)))
	{
		return false;
	}
	for (AActor* Actor : Spawned)
	{
		const FString PackageName = Actor->GetPackage()->GetName();
		if (!TestTrue(TEXT("actor has its own file: ") + PackageName, PackageName.StartsWith(ULevel::GetExternalActorsPath(MapName))))
		{
			return false;
		}
		ActorFiles.Add(Actor->GetActorLabel(), FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(PackageName, TEXT(".uasset"))));
	}

	// The server's version: Changed moved, Added new, Deleted gone. Kept aside; the disk goes back to our version.
	const FString Changed = ActorFiles[TEXT("Changed")], Added = ActorFiles[TEXT("Added")], Deleted = ActorFiles[TEXT("Deleted")];
	const FString Aside = Root / TEXT("Aside/");
	Files.Copy(*(Aside + TEXT("Changed1")), *Changed);
	Spawned[0]->SetActorLocation(FVector(100.0, 0.0, 0.0));
	TestTrue(TEXT("save the moved actor"), ProviderTestSave(Spawned[0]->GetPackage(), nullptr, Changed));
	Files.Copy(*(Aside + TEXT("Changed2")), *Changed);
	UEditorLoadingAndSavingUtils::NewBlankMap(false);
	Files.Copy(*Changed, *(Aside + TEXT("Changed1")));
	Files.Move(*(Aside + TEXT("Added")), *Added);
	IAssetRegistry::GetChecked().ScanModifiedAssetFiles({ Changed, Added, Deleted }); // forget Added

	auto FindActor = [](const TCHAR* Label) -> AActor*
	{
		for (TActorIterator<ATargetPoint> It(GEditor->GetEditorWorldContext().World()); It; ++It)
		{
			if (It->GetActorLabel() == Label)
			{
				return *It;
			}
		}
		return nullptr;
	};
	World = UEditorLoadingAndSavingUtils::LoadMap(MapName);
	if (!TestTrue(TEXT("our version loaded"), World && FindActor(TEXT("Changed")) && FindActor(TEXT("Deleted")) && !FindActor(TEXT("Added"))))
	{
		return false;
	}
	TestEqual(TEXT("not moved yet"), FindActor(TEXT("Changed"))->GetActorLocation().X, 0.0);

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(Root);
	Provider.Init();
	TestTrue(TEXT("connect"), Provider.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	int32 Questions = 0;
	Provider.SetRestartOverrides([&](const TArray<FString>&) { ++Questions; return false; }, [&]() { ++Questions; });
	TArray<FString> Incoming;
	for (const FString& File : { Changed, Added, Deleted })
	{
		Incoming.Add(File.RightChop(Root.Len() + 1));
	}
	TArray<FString> InUse;
	FString Error;

	// Unsaved changes in the map would be lost. The incoming files have none of their own, so the refusal says what has.
	World->GetPackage()->SetDirtyFlag(true);
	TestFalse(TEXT("unsaved map refuses"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	TestTrue(TEXT("and says the map has unsaved changes"), Error.Contains(TEXT("open map has unsaved changes")) && Error.Contains(TEXT("Nothing was changed")));
	TestEqual(TEXT("without naming files as in use"), InUse.Num(), 0);
	World->GetPackage()->SetDirtyFlag(false);
	InUse.Reset();

	const TWeakObjectPtr<UWorld> OldWorld = World;
	TestTrue(TEXT("clean map: go ahead"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error) && InUse.Num() == 0);
	TestTrue(TEXT("files can be replaced"), Files.Copy(*Changed, *(Aside + TEXT("Changed2"))) == COPY_OK && Files.Copy(*Added, *(Aside + TEXT("Added"))) == COPY_OK && Files.Delete(*Deleted));
	Provider.AfterIncomingUpdate(Incoming);
	TestTrue(TEXT("not reloaded within the sync"), GEditor->GetEditorWorldContext().World() == World);
	Provider.Tick();

	UWorld* NewWorld = GEditor->GetEditorWorldContext().World();
	TestEqual(TEXT("same map open"), NewWorld->GetPackage()->GetName(), MapName);
	TestFalse(TEXT("old map gone"), OldWorld.IsValid());
	const AActor* ChangedActor = FindActor(TEXT("Changed"));
	TestTrue(TEXT("changed actor updated"), ChangedActor && ChangedActor->GetActorLocation().X == 100.0);
	TestNotNull(TEXT("added actor appears"), FindActor(TEXT("Added")));
	TestNull(TEXT("deleted actor gone"), FindActor(TEXT("Deleted")));
	TestFalse(TEXT("map has no unsaved changes"), NewWorld->GetPackage()->IsDirty());
	TestEqual(TEXT("no restart needed"), Questions, 0);

	// A map can't be reloaded during a lighting build.
	const FString ChangedRelative = Changed.RightChop(Root.Len() + 1);
	{
		FGitUnrealProvider Building;
		Building.SetRepositoryPathOverride(Root);
		Building.Init();
		TestTrue(TEXT("connect for the build"), Building.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
		TArray<FString> Notified;
		Building.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
		bool bBuilding = true;
		Building.SetBuildRunningOverride([&]() { return bBuilding; });
		TestFalse(TEXT("refused during a build"), Building.BeforeIncomingUpdate({ ChangedRelative }, InUse, Error));
		TestTrue(TEXT("says why"), Error.Contains(TEXT("reload the open map")));
		Building.Tick();
		TestEqual(TEXT("and shows it"), Notified.Num(), 1);
		bBuilding = false;
		TestTrue(TEXT("no build: go ahead"), Building.BeforeIncomingUpdate({ ChangedRelative }, InUse, Error) && InUse.Num() == 0);
		bBuilding = true; // started since
		AddExpectedError(TEXT("couldn't be reloaded because a lighting"), EAutomationExpectedErrorFlags::Contains, 1); // in the message log too
		Building.AfterIncomingUpdate({ ChangedRelative });
		Building.Tick();
		Building.Tick();
		TestTrue(TEXT("map not reloaded during the build"), GEditor->GetEditorWorldContext().World() == NewWorld);
		TestTrue(TEXT("explained"), Notified.Num() == 2 && Notified[1].Contains(TEXT("couldn't be reloaded")));
		Building.Close();
	}

	// Nor during a play session, which that would end.
	{
		FGitUnrealProvider Playing;
		Playing.SetRepositoryPathOverride(Root);
		Playing.Init();
		TestTrue(TEXT("connect for the play session"), Playing.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
		TArray<FString> Notified;
		Playing.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
		bool bPlaying = true;
		Playing.SetPlayingOverride([&]() { return bPlaying; });
		Error.Reset();
		TestFalse(TEXT("refused while playing"), Playing.BeforeIncomingUpdate({ ChangedRelative }, InUse, Error));
		TestTrue(TEXT("says to stop playing"), Error.Contains(TEXT("reload the open map. Stop playing")));
		Playing.Tick();
		TestEqual(TEXT("and shows that"), Notified.Num(), 1);
		bPlaying = false;
		TestTrue(TEXT("not playing: go ahead"), Playing.BeforeIncomingUpdate({ ChangedRelative }, InUse, Error) && InUse.Num() == 0);
		bPlaying = true; // started since
		AddExpectedError(TEXT("couldn't be reloaded because a play session"), EAutomationExpectedErrorFlags::Contains, 1); // in the message log too
		Playing.AfterIncomingUpdate({ ChangedRelative });
		Playing.Tick();
		Playing.Tick();
		TestTrue(TEXT("map not reloaded while playing"), GEditor->GetEditorWorldContext().World() == NewWorld);
		TestTrue(TEXT("explained while playing"), Notified.Num() == 2 && Notified[1].Contains(TEXT("play session")));
		Playing.Close();
	}

	// An actor whose LFS content is missing would drop out of the map, so the map stays as it is.
	TestTrue(TEXT("go ahead again"), Provider.BeforeIncomingUpdate({ ChangedRelative }, InUse, Error) && InUse.Num() == 0);
	Temp.WriteFile(GitUnrealUe::ToStd(ChangedRelative), ProviderTestPointer);
	Provider.AfterIncomingUpdate({ ChangedRelative });
	Provider.Tick();
	TestTrue(TEXT("map not reloaded without its content"), GEditor->GetEditorWorldContext().World() == NewWorld && FindActor(TEXT("Changed")) == ChangedActor);
	AddExpectedError(TEXT("Restart the editor first"), EAutomationExpectedErrorFlags::Contains, 0);
	TestTrue(TEXT("and the actor can't be checked out"), Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ Changed }) == ECommandResult::Failed);
	Provider.Close();

	// The same if it is the map file whose content is missing: its actors were replaced but stay loaded too.
	Files.Copy(*Changed, *(Aside + TEXT("Changed2")));
	FGitUnrealProvider Second;
	Second.SetRepositoryPathOverride(Root);
	Second.Init();
	TestTrue(TEXT("connect again"), Second.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	const FString MapFile = Content + TEXT("Map.umap");
	const TArray<FString> MapAndActor = { TEXT("Content/Map.umap"), ChangedRelative };
	TestTrue(TEXT("go ahead with the map"), Second.BeforeIncomingUpdate(MapAndActor, InUse, Error) && InUse.Num() == 0);
	Temp.WriteFile("Content/Map.umap", ProviderTestPointer);
	Second.AfterIncomingUpdate(MapAndActor);
	Second.Tick();
	TestTrue(TEXT("map not reloaded without its own content"), GEditor->GetEditorWorldContext().World() == NewWorld && FindActor(TEXT("Changed")) == ChangedActor);
	for (const FString& File : { MapFile, Changed })
	{
		TestTrue(TEXT("refused until the restart: ") + File, Second.Execute(ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ File }) == ECommandResult::Failed);
	}
	Second.Close();
	return true;
}

// The open map also contains a sublevel and a level instance, whose actors are saved under their own maps' names.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderSyncLevelsTest, "GitUnreal.Provider.SyncLevels",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderSyncLevelsTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	GitUnrealTests::FTempRepo Temp;
	if (!TestTrue(TEXT("temp repo"), Temp.IsValid()))
	{
		return false;
	}
	const FString Root = GitUnrealUe::ToUe(Temp.Root);
	const FString Content = Root / TEXT("Content/");
	const FString Mount = TEXT("/GitUnrealLevelsTest/");
	IFileManager::Get().MakeDirectory(*Content, true);
	FPackageName::RegisterMountPoint(Mount, Content);
	ON_SCOPE_EXIT { FPackageName::UnRegisterMountPoint(Mount, Content); };
	const FProviderTestNoValidation NoValidation;
	ON_SCOPE_EXIT { UEditorLoadingAndSavingUtils::NewBlankMap(false); };

	IFileManager& Files = IFileManager::Get();
	const FString Aside = Root / TEXT("Aside/");

	// A map with three actors, in our version (Changed at 0, Deleted) and the server's (Changed at 100, Added).
	struct FMapFiles
	{
		FString Changed, Added, Deleted;
	};
	auto MakeMap = [&](const FString& Name) -> FMapFiles
	{
		UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
		World->PersistentLevel->ConvertAllActorsToPackaging(true);
		TArray<AActor*> Actors;
		for (const TCHAR* Label : { TEXT("Changed"), TEXT("Added"), TEXT("Deleted") })
		{
			Actors.Add(World->SpawnActor<ATargetPoint>());
			Actors.Last()->SetActorLabel(Name + Label);
		}
		TestTrue(TEXT("save map ") + Name, UEditorLoadingAndSavingUtils::SaveMap(World, Mount + Name));
		auto FileOf = [](AActor* Actor) { return FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(Actor->GetPackage()->GetName(), TEXT(".uasset"))); };
		const FMapFiles Result = { FileOf(Actors[0]), FileOf(Actors[1]), FileOf(Actors[2]) };
		Files.Copy(*(Aside + Name + TEXT("Changed1")), *Result.Changed);
		Actors[0]->SetActorLocation(FVector(100.0, 0.0, 0.0));
		TestTrue(TEXT("save the moved actor"), ProviderTestSave(Actors[0]->GetPackage(), nullptr, Result.Changed));
		UEditorLoadingAndSavingUtils::NewBlankMap(false);
		Files.Move(*(Aside + Name + TEXT("Changed2")), *Result.Changed);
		Files.Copy(*Result.Changed, *(Aside + Name + TEXT("Changed1")));
		Files.Move(*(Aside + Name + TEXT("Added")), *Result.Added);
		IAssetRegistry::GetChecked().ScanModifiedAssetFiles({ Result.Changed, Result.Added, Result.Deleted });
		return Result;
	};
	const FMapFiles Sub = MakeMap(TEXT("Sub")), Inst = MakeMap(TEXT("Inst")), Other = MakeMap(TEXT("Other"));

	// The open map: Sub as a sublevel, Inst as a level instance.
	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	World->PersistentLevel->ConvertAllActorsToPackaging(true);
	TestTrue(TEXT("level instance"), World->SpawnActor<ALevelInstance>()->SetWorldAsset(TSoftObjectPtr<UWorld>(FSoftObjectPath(Mount + TEXT("Inst.Inst")))));
	TestNotNull(TEXT("sublevel"), UEditorLevelUtils::AddLevelToWorld(World, *(Mount + TEXT("Sub")), ULevelStreamingAlwaysLoaded::StaticClass()));
	TestTrue(TEXT("save the open map"), UEditorLoadingAndSavingUtils::SaveMap(World, Mount + TEXT("Main")));
	UEditorLoadingAndSavingUtils::NewBlankMap(false);
	World = UEditorLoadingAndSavingUtils::LoadMap(Mount + TEXT("Main"));

	auto LoadInstances = []() -> ALevelInstance* // the editor does this over the next frames
	{
		UWorld* Current = GEditor->GetEditorWorldContext().World();
		ALevelInstance* Found = nullptr;
		for (TActorIterator<ALevelInstance> It(Current); It; ++It)
		{
			Found = *It;
			Current->GetSubsystem<ULevelInstanceSubsystem>()->BlockLoadLevelInstance(Found);
		}
		return Found;
	};
	auto FindActor = [](const FString& Label) -> AActor*
	{
		for (TActorIterator<ATargetPoint> It(GEditor->GetEditorWorldContext().World()); It; ++It)
		{
			if (It->GetActorLabel() == Label)
			{
				return *It;
			}
		}
		return nullptr;
	};
	ALevelInstance* Instance = LoadInstances();
	for (const TCHAR* Name : { TEXT("Sub"), TEXT("Inst") })
	{
		const AActor* Changed = FindActor(FString(Name) + TEXT("Changed"));
		if (!TestTrue(FString(TEXT("our version loaded: ")) + Name, Changed && Changed->GetActorLocation().X == 0.0 && FindActor(FString(Name) + TEXT("Deleted")) && !FindActor(FString(Name) + TEXT("Added"))))
		{
			return false;
		}
	}

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(Root);
	Provider.Init();
	TestTrue(TEXT("connect"), Provider.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	int32 Questions = 0, ReloadedActors = 0;
	Provider.SetRestartOverrides([&](const TArray<FString>&) { ++Questions; return false; }, [&]() { ++Questions; });
	const FDelegateHandle Handle = FCoreUObjectDelegates::OnPackageReloaded.AddLambda([&](EPackageReloadPhase Phase, FPackageReloadedEvent* Event)
	{
		ReloadedActors += Phase == EPackageReloadPhase::PrePackageFixup && Event->GetOldPackage() ? 1 : 0;
	});
	ON_SCOPE_EXIT { FCoreUObjectDelegates::OnPackageReloaded.Remove(Handle); };
	auto Relative = [&Root](const TArray<FString>& Paths)
	{
		TArray<FString> Result;
		for (const FString& Path : Paths)
		{
			Result.Add(Path.RightChop(Root.Len() + 1));
		}
		return Result;
	};
	const TArray<FString> Incoming = Relative({ Sub.Changed, Sub.Added, Sub.Deleted, Inst.Changed, Inst.Added, Inst.Deleted });
	TArray<FString> InUse;
	FString Error;

	// Unsaved changes in the sublevel would be lost, whichever level the sync touches. The refusal says what has them,
	// because the incoming files have no local changes of their own, and it is shown as well as logged.
	TArray<FString> Notified;
	Provider.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
	UPackage* SubPackage = FindActor(TEXT("SubChanged"))->GetPackage();
	SubPackage->SetDirtyFlag(true);
	TestFalse(TEXT("unsaved sublevel refuses a level instance's actor"), Provider.BeforeIncomingUpdate(Relative({ Inst.Changed }), InUse, Error));
	TestTrue(TEXT("and says why"), Error.Contains(TEXT("open map has unsaved changes")) && Error.Contains(TEXT("Nothing was changed")) && InUse.Num() == 0);
	Provider.Tick();
	TestTrue(TEXT("and shows it"), Notified.Num() == 1 && Notified[0].Contains(TEXT("open map has unsaved changes")));
	TestFalse(TEXT("and the open map's own file"), Provider.BeforeIncomingUpdate({ TEXT("Content/Main.umap") }, InUse, Error));
	TestTrue(TEXT("says why again"), Error.Contains(TEXT("open map has unsaved changes")) && InUse.Num() == 0);
	Provider.Tick(); // shows that one too
	Notified.Reset();

	// An incoming file that is itself unsaved is a conflict: saving it wouldn't help, so it is named instead.
	Error.Reset();
	Provider.BeforeIncomingUpdate(Relative({ Inst.Changed, Sub.Changed }), InUse, Error);
	TestEqual(TEXT("an unsaved incoming actor is named, and only that"), FString::Join(InUse, TEXT(", ")), Relative({ Sub.Changed })[0]);
	TestFalse(TEXT("without the advice to save the map"), Error.Contains(TEXT("open map has unsaved changes")));
	Provider.Tick();
	TestEqual(TEXT("or a notification with it"), Notified.Num(), 0);
	InUse.Reset();
	SubPackage->SetDirtyFlag(false);

	// Moving the level instance moves the actors in it. Once that is saved, nothing is unsaved.
	Instance->SetActorLocation(FVector(0.0, 50.0, 0.0));
	Instance->PostEditMove(true);
	World->GetSubsystem<ULevelInstanceSubsystem>()->Tick();
	UPackage* InstancePackage = Instance->GetPackage();
	TestTrue(TEXT("save the level instance"), ProviderTestSave(InstancePackage, nullptr, FPackageName::LongPackageNameToFilename(InstancePackage->GetName(), TEXT(".uasset"))));

	TestTrue(TEXT("clean: go ahead"), Provider.BeforeIncomingUpdate(Incoming, InUse, Error));
	TestEqual(TEXT("nothing in use"), FString::Join(InUse, TEXT(", ")), FString());
	for (const TPair<FString, FMapFiles>& Map : { TPair<FString, FMapFiles>(TEXT("Sub"), Sub), TPair<FString, FMapFiles>(TEXT("Inst"), Inst) })
	{
		TestTrue(TEXT("files can be replaced: ") + Map.Key, Files.Copy(*Map.Value.Changed, *(Aside + Map.Key + TEXT("Changed2"))) == COPY_OK
			&& Files.Copy(*Map.Value.Added, *(Aside + Map.Key + TEXT("Added"))) == COPY_OK && Files.Delete(*Map.Value.Deleted));
	}
	const TWeakObjectPtr<UWorld> OldWorld = World;
	Provider.AfterIncomingUpdate(Incoming);
	Provider.Tick();
	TestFalse(TEXT("map reloaded"), OldWorld.IsValid());
	TestEqual(TEXT("no actor reloaded on its own"), ReloadedActors, 0);
	TestEqual(TEXT("same map open"), GEditor->GetEditorWorldContext().World()->GetPackage()->GetName(), Mount + TEXT("Main"));
	LoadInstances();
	for (const TCHAR* Name : { TEXT("Sub"), TEXT("Inst") })
	{
		const AActor* Changed = FindActor(FString(Name) + TEXT("Changed"));
		TestTrue(FString(TEXT("changed actor updated: ")) + Name, Changed && Changed->GetActorLocation().X == 100.0);
		TestNotNull(FString(TEXT("added actor appears: ")) + Name, FindActor(FString(Name) + TEXT("Added")));
		TestNull(FString(TEXT("deleted actor gone: ")) + Name, FindActor(FString(Name) + TEXT("Deleted")));
	}
	TestEqual(TEXT("no restart needed"), Questions, 0);

	// The sublevel's own file counts too. Missing content in a map that isn't open doesn't stop the reload.
	const TWeakObjectPtr<UWorld> SecondWorld = GEditor->GetEditorWorldContext().World();
	const TArray<FString> Second = { TEXT("Content/Sub.umap"), Relative({ Other.Changed })[0] };
	TestTrue(TEXT("go ahead with the sublevel file"), Provider.BeforeIncomingUpdate(Second, InUse, Error) && InUse.Num() == 0);
	Temp.WriteFile(GitUnrealUe::ToStd(Second[1]), ProviderTestPointer);
	Provider.AfterIncomingUpdate(Second);
	Provider.Tick();
	TestFalse(TEXT("map reloaded for its sublevel's file"), SecondWorld.IsValid());
	TestEqual(TEXT("again nothing on its own"), ReloadedActors, 0);
	LoadInstances();

	// Missing content in a level instance does: the actor would drop out.
	UWorld* ThirdWorld = GEditor->GetEditorWorldContext().World();
	const TArray<FString> Third = Relative({ Inst.Changed });
	TestTrue(TEXT("go ahead with the level instance"), Provider.BeforeIncomingUpdate(Third, InUse, Error) && InUse.Num() == 0);
	Temp.WriteFile(GitUnrealUe::ToStd(Third[0]), ProviderTestPointer);
	Provider.AfterIncomingUpdate(Third);
	Provider.Tick();
	TestTrue(TEXT("map not reloaded without its content"), GEditor->GetEditorWorldContext().World() == ThirdWorld && FindActor(TEXT("InstChanged")));

	// Inside "Edit Level Instance" the instance's level is loaded under its own name, into the editor world. A sync
	// that brings one of its files reloads the open map, so an unsaved edit made in the session has to refuse it.
	Files.Copy(*Inst.Changed, *(Aside + TEXT("InstChanged2"))); // with its content again, so the level can load
	ALevelInstance* Editing = LoadInstances();
	ULevelInstanceSubsystem* Subsystem = ThirdWorld->GetSubsystem<ULevelInstanceSubsystem>();
	if (TestTrue(TEXT("the level instance can be edited"), Subsystem->CanEditLevelInstance(Editing)))
	{
		Subsystem->EditLevelInstance(Editing);
	}
	TestTrue(TEXT("editing it"), Subsystem->GetEditingLevelInstance() == Editing);
	AActor* Edited = FindActor(TEXT("InstChanged"));
	if (!TestNotNull(TEXT("its actor is in the editor world while editing"), Edited))
	{
		Subsystem->CommitLevelInstance(Editing, /*bDiscardEdits=*/ true);
		return false;
	}
	Edited->Modify(); // as the editor does before a change: this is what marks the file unsaved
	Edited->SetActorLocation(FVector(0.0, 0.0, 200.0));
	Edited->PostEditMove(true);
	TestTrue(TEXT("the edit leaves its file with unsaved changes"), Edited->GetPackage()->IsDirty());

	InUse.Reset();
	Error.Reset();
	TestFalse(TEXT("a sync of another actor of the instance is refused"), Provider.BeforeIncomingUpdate(Relative({ Inst.Added }), InUse, Error));
	TestTrue(TEXT("and says the map has unsaved changes"), Error.Contains(TEXT("open map has unsaved changes")) && InUse.Num() == 0);
	TestFalse(TEXT("one of the instance's own map file too"), Provider.BeforeIncomingUpdate({ TEXT("Content/Inst.umap") }, InUse, Error));
	TestTrue(TEXT("for the same reason"), Error.Contains(TEXT("open map has unsaved changes")) && InUse.Num() == 0);
	TestTrue(TEXT("a file of none of the open levels still syncs"), Provider.BeforeIncomingUpdate({ TEXT("Content/Keep.txt") }, InUse, Error) && InUse.Num() == 0);

	// Leave the session without saving, as Discard does.
	Subsystem->CommitLevelInstance(Editing, /*bDiscardEdits=*/ true);
	TestNull(TEXT("no longer editing"), Subsystem->GetEditingLevelInstance());
	Provider.Close();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderSettingsTest, "GitUnreal.Provider.Settings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderSettingsTest::RunTest(const FString& Parameters)
{
	UGitUnrealSettings* Settings = GetMutableDefault<UGitUnrealSettings>();
	const int32 Previous = Settings->BackgroundFetchMinutes;
	Settings->BackgroundFetchMinutes = 7;
	TestEqual(TEXT("minutes to seconds"), FGitUnrealProvider::GetBackgroundRefreshSetting(), 420.0);
	Settings->BackgroundFetchMinutes = 0;
	TestEqual(TEXT("0 is off"), FGitUnrealProvider::GetBackgroundRefreshSetting(), 0.0);
	Settings->BackgroundFetchMinutes = -3; // written into the ini file by hand
	TestEqual(TEXT("negative is off"), FGitUnrealProvider::GetBackgroundRefreshSetting(), 0.0);
	Settings->BackgroundFetchMinutes = Previous;
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderRegisteredTest, "GitUnreal.Provider.Registered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderRegisteredTest::RunTest(const FString& Parameters)
{
	// The editor finds the provider by name, as the Revision Control settings dialog does. The host project
	// is itself a git repository, so the provider connects to it; nothing is changed in it.
	ISourceControlModule& Module = ISourceControlModule::Get();
	const FName Previous = Module.GetProvider().GetName();
	Module.SetProvider("Git-Unreal");
	ISourceControlProvider& Provider = Module.GetProvider();
	TestEqual(TEXT("active provider"), Provider.GetName(), FName("Git-Unreal"));
	Provider.Init();
	TestTrue(TEXT("available in the host project"), Provider.IsAvailable());

	const FString ProjectFile = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	const FSourceControlStatePtr State = Provider.GetState(ProjectFile, EStateCacheUsage::ForceUpdate);
	TestTrue(TEXT("project file is under revision control"), State.IsValid() && State->IsSourceControlled());

	// The editor lists neither of these for us; the plugin does, in both menus.
	for (const TCHAR* Name : { TEXT("MainFrame.MainMenu.Tools"), TEXT("StatusBar.ToolBar.SourceControl") })
	{
		UToolMenu* Menu = UToolMenus::Get()->GenerateMenu(Name, FToolMenuContext());
		TestTrue(FString::Printf(TEXT("%s has Submit Content and Sync Content"), Name), Menu && Menu->ContainsEntry("GitUnrealSubmitContent") && Menu->ContainsEntry("GitUnrealSyncContent"));
	}

	Module.SetProvider(Previous);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderCommitTest, "GitUnreal.Commit.Provider.Workflow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderCommitTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	if (!GitUnrealTests::AreCommitTestsAllowed())
	{
		AddWarning(TEXT("Skipped: this test creates commits. Run Tools/RunCommitTests.ps1 to run it."));
		return true;
	}

	GitUnrealTests::FTempBareRepo Origin;
	GitUnrealTests::FTempRepo Me;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue(TEXT("setup"), Origin.IsValid() && Me.IsValid() && Server.Start()))
	{
		return false;
	}
	Me.WriteFile(".gitattributes", "*.uasset lockable\n");
	Me.WriteFile("Content/A.uasset", "a v1");
	Me.WriteFile("Content/B.uasset", "b v1");
	Me.WriteFile("Content/C.uasset", "c v1");
	Me.WriteFile("Shared.txt", "shared v1");
	const bool bPushed = Me.Commit("initial") && Me.AddOrigin(Origin) && Me.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("initial push (%s)"), *GitUnrealUe::ToUe(Me.Error)), bPushed))
	{
		return false;
	}
	// Locks go to the mock server; LFS content isn't used in this test.
	Me.Git({ "config", "lfs.url", Server.EndpointUrl() });
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	for (const TCHAR* File : { TEXT("Content/A.uasset"), TEXT("Content/B.uasset"), TEXT("Content/C.uasset") })
	{
		PlatformFile.SetReadOnly(*(GitUnrealUe::ToUe(Me.Root) / File), true);
	}
	GitUnrealTests::FTempRepo Teammate(Origin);
	if (!TestTrue(FString::Printf(TEXT("teammate (%s)"), *GitUnrealUe::ToUe(Teammate.Error)), Teammate.IsValid()))
	{
		return false;
	}

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(GitUnrealUe::ToUe(Me.Root));
	Provider.Init();
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	const FString A = GitUnrealUe::ToUe(Me.Root) / TEXT("Content/A.uasset");
	const FString B = GitUnrealUe::ToUe(Me.Root) / TEXT("Content/B.uasset");
	const FString C = GitUnrealUe::ToUe(Me.Root) / TEXT("Content/C.uasset");
	const FString Shared = GitUnrealUe::ToUe(Me.Root) / TEXT("Shared.txt");

	FSourceControlStatePtr State = ProviderTestState(Provider, A);
	TestTrue(TEXT("A can be checked out"), State.IsValid() && State->CanCheckout() && !State->IsCheckedOut() && !State->CanEdit());

	// Check out, edit, check in.
	TestTrue(TEXT("check out A"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ A }) == ECommandResult::Succeeded);
	State = ProviderTestState(Provider, A, false);
	TestTrue(TEXT("A checked out"), State.IsValid() && State->IsCheckedOut() && State->CanEdit() && !State->CanCheckout());
	TestFalse(TEXT("A writable"), PlatformFile.IsReadOnly(*A));
	Me.WriteFile("Content/A.uasset", "a v2");
	const TSharedRef<FCheckIn> CheckIn = ISourceControlOperation::Create<FCheckIn>();
	CheckIn->SetDescription(FText::FromString(TEXT("A v2 from the provider")));
	TestTrue(TEXT("check in A"), ProviderTestRun(Provider, CheckIn, TArray<FString>{ A }) == ECommandResult::Succeeded);
	TestTrue(TEXT("success message"), CheckIn->GetSuccessMessage().ToString().Contains(TEXT("Checked in")));
	State = ProviderTestState(Provider, A, false);
	TestTrue(TEXT("A released and clean"), State.IsValid() && !State->IsCheckedOut() && !State->IsModified() && State->CanCheckout());
	TestTrue(TEXT("A read-only"), PlatformFile.IsReadOnly(*A));

	// Someone else's lock.
	Server.AddForeignLock("Content/B.uasset", "someone else");
	ProviderTestRun(Provider, ISourceControlOperation::Create<FUpdateStatus>(), TArray<FString>{ B }); // the cache may be fresh; force below
	{
		const TSharedRef<FUpdateStatus> Update = ISourceControlOperation::Create<FUpdateStatus>();
		Update->SetForceUpdate(true);
		ProviderTestRun(Provider, Update, TArray<FString>{ B });
	}
	State = ProviderTestState(Provider, B, false);
	FString Who;
	TestTrue(TEXT("B checked out by someone else"), State.IsValid() && State->IsCheckedOutOther(&Who) && Who == TEXT("someone else") && !State->CanCheckout());
	AddExpectedError(TEXT("locked by someone else"), EAutomationExpectedErrorFlags::Contains, 0); // the refusal is logged
	TestTrue(TEXT("deleting B refused"), ProviderTestRun(Provider, ISourceControlOperation::Create<FDelete>(), TArray<FString>{ B }) == ECommandResult::Failed);
	TestTrue(TEXT("B still there"), IFileManager::Get().FileExists(*B));

	// The server moves on: C is out of date, can't be checked out until synced. The teammate first pulls our
	// check-in, as a real teammate would, or the server rejects their push.
	TestTrue("teammate pull", Teammate.Repository->RunGit({ "pull", "-q", "--no-rebase" }, true).Succeeded());
	PlatformFile.SetReadOnly(*(GitUnrealUe::ToUe(Teammate.Root) / TEXT("Content/C.uasset")), false);
	Teammate.WriteFile("Content/C.uasset", "c v2, teammate");
	const bool bTeammatePushed = Teammate.Commit("teammate C") && Teammate.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("teammate push (%s)"), *GitUnrealUe::ToUe(Teammate.Error)), bTeammatePushed))
	{
		return false;
	}
	AddExpectedError(TEXT("sync before checking out"), EAutomationExpectedErrorFlags::Contains, 0); // the refusal is logged
	TestTrue(TEXT("check out of stale C refused"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ C }) == ECommandResult::Failed);
	State = ProviderTestState(Provider, C, false);
	TestTrue(TEXT("C not current"), State.IsValid() && !State->IsCurrent() && !State->CanCheckout());
	TestTrue(TEXT("provider knows it's behind"), Provider.IsAtLatestRevision().IsSet() && !Provider.IsAtLatestRevision().GetValue());

	TestTrue(TEXT("sync"), ProviderTestRun(Provider, ISourceControlOperation::Create<FSync>(), TArray<FString>{ C }) == ECommandResult::Succeeded);
	TestEqual(TEXT("C updated"), ProviderTestRead(C), FString(TEXT("c v2, teammate")));
	State = ProviderTestState(Provider, C, false);
	TestTrue(TEXT("C current after sync"), State.IsValid() && State->IsCurrent() && State->CanCheckout());
	TestTrue(TEXT("at latest"), Provider.IsAtLatestRevision().IsSet() && Provider.IsAtLatestRevision().GetValue());

	// A check-in whose push fails: the file stays checked out, has no changes, and is offered for check-in,
	// which pushes the earlier commit and releases the lock.
	TestTrue(TEXT("check out C"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ C }) == ECommandResult::Succeeded);
	Me.WriteFile("Content/C.uasset", "c v3, mine");
	{
		FGitProcess::SetFaultHook([](const std::vector<std::string>& Arguments)
		{
			FGitProcessFault Fault;
			Fault.KillAfterSeconds = std::find(Arguments.begin(), Arguments.end(), "push") != Arguments.end() ? 0.0 : -1.0;
			return Fault;
		});
		ON_SCOPE_EXIT { FGitProcess::SetFaultHook(nullptr); };
		const TSharedRef<FCheckIn> Failing = ISourceControlOperation::Create<FCheckIn>();
		Failing->SetDescription(FText::FromString(TEXT("C v3")));
		AddExpectedError(TEXT("locks are kept"), EAutomationExpectedErrorFlags::Contains, 0);
		TestTrue(TEXT("check-in with a failed push fails"), ProviderTestRun(Provider, Failing, TArray<FString>{ C }) == ECommandResult::Failed);
	}
	State = ProviderTestState(Provider, C);
	TestTrue(TEXT("C: checked out, no changes, can be checked in"), State.IsValid() && State->IsCheckedOut() && !State->IsModified() && State->CanCheckIn());
	TestTrue(TEXT("C: tooltip says it isn't on the server"), State.IsValid() && State->GetDisplayTooltip().ToString().Contains(TEXT("not on the server")));
	{
		const TSharedRef<FCheckIn> Retry = ISourceControlOperation::Create<FCheckIn>();
		Retry->SetDescription(FText::FromString(TEXT("C v3 again")));
		TestTrue(TEXT("checking C in again pushes it"), ProviderTestRun(Provider, Retry, TArray<FString>{ C }) == ECommandResult::Succeeded);
	}
	State = ProviderTestState(Provider, C, false);
	TestTrue(TEXT("C released and clean"), State.IsValid() && !State->IsCheckedOut() && !State->CanCheckIn() && State->CanCheckout());

	// "Keep Files Checked Out" in the submit dialog.
	TestTrue(TEXT("check out C to keep it"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ C }) == ECommandResult::Succeeded);
	TestTrue(TEXT("edit C"), FFileHelper::SaveStringToFile(TEXT("c, kept checked out"), *C));
	{
		const TSharedRef<FCheckIn> Keeping = ISourceControlOperation::Create<FCheckIn>();
		Keeping->SetDescription(FText::FromString(TEXT("C, kept")));
		Keeping->SetKeepCheckedOut(true);
		TestTrue(TEXT("check in and keep"), ProviderTestRun(Provider, Keeping, TArray<FString>{ C }) == ECommandResult::Succeeded);
	}
	State = ProviderTestState(Provider, C, false);
	TestTrue(TEXT("C clean but still checked out"), State.IsValid() && State->IsCheckedOut() && !State->IsModified());
	TestFalse(TEXT("C still writable"), IPlatformFile::GetPlatformPhysical().IsReadOnly(*C));
	TestTrue(TEXT("revert releases C"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevert>(), TArray<FString>{ C }) == ECommandResult::Succeeded);
	State = ProviderTestState(Provider, C, false);
	TestTrue(TEXT("C released"), State.IsValid() && !State->IsCheckedOut());

	// A check-in while the server moved on: pushed, without touching our files, and the newer version shows up.
	TestTrue(TEXT("check out C once more"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ C }) == ECommandResult::Succeeded);
	TestTrue(TEXT("edit C once more"), FFileHelper::SaveStringToFile(TEXT("c, merged on the server"), *C));
	TestTrue("teammate pull again", Teammate.Repository->RunGit({ "pull", "-q", "--no-rebase" }, true).Succeeded());
	PlatformFile.SetReadOnly(*(GitUnrealUe::ToUe(Teammate.Root) / TEXT("Content/A.uasset")), false);
	Teammate.WriteFile("Content/A.uasset", "a v3, teammate");
	if (!TestTrue(TEXT("teammate pushes A"), Teammate.Commit("teammate A") && Teammate.PushToOrigin()))
	{
		return false;
	}
	{
		const TSharedRef<FCheckIn> Behind = ISourceControlOperation::Create<FCheckIn>();
		Behind->SetDescription(FText::FromString(TEXT("C while behind")));
		TestTrue(TEXT("check in while behind"), ProviderTestRun(Provider, Behind, TArray<FString>{ C }) == ECommandResult::Succeeded);
	}
	TestEqual(TEXT("A on disk untouched"), ProviderTestRead(A), FString(TEXT("a v2")));
	State = ProviderTestState(Provider, A, false);
	TestTrue(TEXT("A shown as out of date"), State.IsValid() && !State->IsCurrent());
	State = ProviderTestState(Provider, C, false);
	TestTrue(TEXT("C released and current"), State.IsValid() && !State->IsCheckedOut() && State->IsCurrent());
	TestTrue(TEXT("sync afterwards"), ProviderTestRun(Provider, ISourceControlOperation::Create<FSync>()) == ECommandResult::Succeeded);
	TestEqual(TEXT("A updated by the sync"), ProviderTestRead(A), FString(TEXT("a v3, teammate")));

	// Delete and revert a plain file.
	TestTrue(TEXT("delete Shared.txt"), ProviderTestRun(Provider, ISourceControlOperation::Create<FDelete>(), TArray<FString>{ Shared }) == ECommandResult::Succeeded);
	State = ProviderTestState(Provider, Shared, false);
	TestTrue(TEXT("marked deleted"), State.IsValid() && State->IsDeleted());
	TestTrue(TEXT("revert delete"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevert>(), TArray<FString>{ Shared }) == ECommandResult::Succeeded);
	TestEqual(TEXT("Shared.txt back"), ProviderTestRead(Shared), FString(TEXT("shared v1")));

	// History and diff against the depot.
	{
		const TSharedRef<FUpdateStatus> Update = ISourceControlOperation::Create<FUpdateStatus>();
		Update->SetUpdateHistory(true);
		ProviderTestRun(Provider, Update, TArray<FString>{ A });
	}
	State = ProviderTestState(Provider, A, false);
	TestTrue(TEXT("history of A has 3 commits"), State.IsValid() && State->GetHistorySize() == 3);
	if (State.IsValid() && State->GetHistorySize() == 3)
	{
		const TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> Latest = State->GetHistoryItem(0);
		TestEqual(TEXT("latest description"), Latest->GetDescription(), FString(TEXT("teammate A")));
		TestEqual(TEXT("our description"), State->GetHistoryItem(1)->GetDescription(), FString(TEXT("A v2 from the provider")));
		FString TempFile;
		TestTrue(TEXT("get old revision"), State->GetHistoryItem(2)->Get(TempFile));
		TestEqual(TEXT("old revision content"), ProviderTestRead(TempFile), FString(TEXT("a v1")));
		IFileManager::Get().Delete(*TempFile);
	}

	// History follows a rename (a local commit; nothing is pushed).
	Me.Git({ "mv", "Shared.txt", "Moved.txt" });
	if (TestTrue(FString::Printf(TEXT("rename commit (%s)"), *GitUnrealUe::ToUe(Me.Error)), Me.Commit("rename Shared.txt")))
	{
		const FString Moved = GitUnrealUe::ToUe(Me.Root) / TEXT("Moved.txt");
		const TSharedRef<FUpdateStatus> Update = ISourceControlOperation::Create<FUpdateStatus>();
		Update->SetUpdateHistory(true);
		ProviderTestRun(Provider, Update, TArray<FString>{ Moved });
		State = ProviderTestState(Provider, Moved, false);
		TestTrue(TEXT("history of the renamed file reaches back past the rename"), State.IsValid() && State->GetHistorySize() == 2);
		if (State.IsValid() && State->GetHistorySize() == 2)
		{
			TestEqual(TEXT("rename shows as a move"), State->GetHistoryItem(0)->GetAction(), FString(TEXT("branch")));
			FString TempFile;
			TestTrue(TEXT("get the revision from before the rename"), State->GetHistoryItem(1)->Get(TempFile));
			TestEqual(TEXT("content under the old name"), ProviderTestRead(TempFile), FString(TEXT("shared v1")));
			IFileManager::Get().Delete(*TempFile);
		}
	}

	Provider.Close();
	return true;
}

// The crash this guards against: checking in a map while the server had newer versions of loaded Blueprints
// synced them and reloaded them, which crashed the editor.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderLoadedBlueprintCommitTest, "GitUnreal.Commit.Provider.LoadedBlueprint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderLoadedBlueprintCommitTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	if (!GitUnrealTests::AreCommitTestsAllowed())
	{
		AddWarning(TEXT("Skipped: this test creates commits. Run Tools/RunCommitTests.ps1 to run it."));
		return true;
	}
	GitUnrealTests::FTempBareRepo Origin;
	GitUnrealTests::FTempRepo Me;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue(TEXT("setup"), Origin.IsValid() && Me.IsValid() && Server.Start()))
	{
		return false;
	}
	const FString Content = GitUnrealUe::ToUe(Me.Root) / TEXT("Content/");
	const FString Mount = TEXT("/GitUnrealBlueprintTest/");
	const FString BlueprintName = Mount + TEXT("BP_Loaded");
	const FString BlueprintFile = Content + TEXT("BP_Loaded.uasset");
	const FString MapFile = Content + TEXT("Map.umap");
	FPackageName::RegisterMountPoint(Mount, Content);
	ON_SCOPE_EXIT { FPackageName::UnRegisterMountPoint(Mount, Content); };
	const FProviderTestNoValidation NoValidation;

	// An open map that uses a Blueprint.
	UPackage* BlueprintPackage = CreatePackage(*BlueprintName);
	UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), BlueprintPackage, TEXT("BP_Loaded"), BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	TestTrue(TEXT("save Blueprint"), ProviderTestSave(BlueprintPackage, Blueprint, BlueprintFile));
	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	ON_SCOPE_EXIT
	{
		UEditorLoadingAndSavingUtils::NewBlankMap(false);
		ProviderTestRelease({ BlueprintName });
	};
	AActor* Actor = World->SpawnActor<AActor>(Blueprint->GeneratedClass);
	if (!TestTrue(TEXT("save map"), Actor && UEditorLoadingAndSavingUtils::SaveMap(World, Mount + TEXT("Map"))))
	{
		return false;
	}

	Me.WriteFile(".gitattributes", "*.uasset lockable -text\n*.umap lockable -text\n");
	const bool bPushed = Me.Commit("initial") && Me.AddOrigin(Origin) && Me.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("initial push (%s)"), *GitUnrealUe::ToUe(Me.Error)), bPushed))
	{
		return false;
	}
	Me.Git({ "config", "lfs.url", Server.EndpointUrl() });
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	PlatformFile.SetReadOnly(*BlueprintFile, true);
	PlatformFile.SetReadOnly(*MapFile, true);
	GitUnrealTests::FTempRepo Teammate(Origin);
	if (!TestTrue(FString::Printf(TEXT("teammate (%s)"), *GitUnrealUe::ToUe(Teammate.Error)), Teammate.IsValid()))
	{
		return false;
	}
	PlatformFile.SetReadOnly(*(GitUnrealUe::ToUe(Teammate.Root) / TEXT("Content/BP_Loaded.uasset")), false);
	Teammate.WriteFile("Content/BP_Loaded.uasset", "newer Blueprint"); // never loaded here
	if (!TestTrue(TEXT("teammate pushes the Blueprint"), Teammate.Commit("newer Blueprint") && Teammate.PushToOrigin()))
	{
		return false;
	}

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(GitUnrealUe::ToUe(Me.Root));
	Provider.Init();
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	int32 Asked = 0, Restarts = 0;
	bool bAnswer = false;
	Provider.SetRestartOverrides([&](const TArray<FString>&) { ++Asked; return bAnswer; }, [&]() { ++Restarts; });
	int32 Reloads = 0;
	const FDelegateHandle Handle = FCoreUObjectDelegates::OnPackageReloaded.AddLambda([&](EPackageReloadPhase, FPackageReloadedEvent*) { ++Reloads; });
	ON_SCOPE_EXIT { FCoreUObjectDelegates::OnPackageReloaded.Remove(Handle); };
	const std::string OldBytes = Me.ReadFile("Content/BP_Loaded.uasset");
	const UClass* OldClass = Blueprint->GeneratedClass;

	// Check the map in while behind: nothing is synced, asked or reloaded.
	TestTrue(TEXT("check out the map"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ MapFile }) == ECommandResult::Succeeded);
	Actor->SetActorLocation(FVector(100.0, 0.0, 0.0));
	TestTrue(TEXT("save the change"), UEditorLoadingAndSavingUtils::SaveMap(World, Mount + TEXT("Map")));
	TArray<FString> Notified;
	Provider.SetNotifyOverride([&](const FText& Message) { Notified.Add(Message.ToString()); });
	const TSharedRef<FCheckIn> CheckIn = ISourceControlOperation::Create<FCheckIn>();
	CheckIn->SetDescription(FText::FromString(TEXT("map")));
	TestTrue(TEXT("check in the map"), ProviderTestRun(Provider, CheckIn, TArray<FString>{ MapFile }) == ECommandResult::Succeeded);
	Provider.Tick(); // anything queued for a later frame
	TestTrue(TEXT("told once that it was merged"), Notified.Num() == 1 && Notified[0].Contains(TEXT("until you sync")));
	TestTrue(TEXT("Blueprint file untouched"), Me.ReadFile("Content/BP_Loaded.uasset") == OldBytes);
	TestTrue(TEXT("nothing asked, reloaded or restarted"), Asked == 0 && Reloads == 0 && Restarts == 0);
	TestTrue(TEXT("map still open, using the same class"), GEditor->GetEditorWorldContext().World() == World && Actor->GetClass() == OldClass);
	FSourceControlStatePtr State = ProviderTestState(Provider, BlueprintFile, false);
	TestTrue(TEXT("Blueprint shown as out of date"), State.IsValid() && !State->IsCurrent());
	State = ProviderTestState(Provider, MapFile, false);
	TestTrue(TEXT("map released"), State.IsValid() && !State->IsCheckedOut() && !State->IsModified());

	// Sync, declining the restart, and then agreeing to it.
	AddExpectedError(TEXT("cancelled; nothing was changed"), EAutomationExpectedErrorFlags::Contains, 0);
	TestTrue(TEXT("declined sync fails"), ProviderTestRun(Provider, ISourceControlOperation::Create<FSync>()) == ECommandResult::Failed);
	TestTrue(TEXT("asked, and nothing changed"), Asked == 1 && Me.ReadFile("Content/BP_Loaded.uasset") == OldBytes);
	bAnswer = true;
	TestTrue(TEXT("agreed sync succeeds"), ProviderTestRun(Provider, ISourceControlOperation::Create<FSync>()) == ECommandResult::Succeeded);
	Provider.Tick();
	TestTrue(TEXT("new Blueprint on disk"), Me.ReadFile("Content/BP_Loaded.uasset") == "newer Blueprint");
	TestTrue(TEXT("restarted instead of reloading"), Restarts == 1 && Reloads == 0);

	// No longer behind: an ordinary check-in says nothing.
	Notified.Reset();
	const FString NoteFile = GitUnrealUe::ToUe(Me.Root) / TEXT("Note.txt");
	Me.WriteFile("Note.txt", "note");
	TestTrue(TEXT("add a file"), ProviderTestRun(Provider, ISourceControlOperation::Create<FMarkForAdd>(), TArray<FString>{ NoteFile }) == ECommandResult::Succeeded);
	const TSharedRef<FCheckIn> SecondCheckIn = ISourceControlOperation::Create<FCheckIn>();
	SecondCheckIn->SetDescription(FText::FromString(TEXT("note")));
	TestTrue(TEXT("check it in"), ProviderTestRun(Provider, SecondCheckIn, TArray<FString>{ NoteFile }) == ECommandResult::Succeeded);
	Provider.Tick();
	TestEqual(TEXT("nothing shown when up to date"), Notified.Num(), 0);
	AddExpectedError(TEXT("Restart the editor first"), EAutomationExpectedErrorFlags::Contains, 0);
	TestTrue(TEXT("no checkout until the restart"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ BlueprintFile }) == ECommandResult::Failed);
	Provider.Close();
	return true;
}

// A real sync that brings an actor of the open map without its LFS content.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderMissingContentCommitTest, "GitUnreal.Commit.Provider.MissingContent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderMissingContentCommitTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	if (!GitUnrealTests::AreCommitTestsAllowed())
	{
		AddWarning(TEXT("Skipped: this test creates commits. Run Tools/RunCommitTests.ps1 to run it."));
		return true;
	}
	GitUnrealTests::FTempBareRepo Origin;
	GitUnrealTests::FTempRepo Me;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue(TEXT("setup"), Origin.IsValid() && Me.IsValid() && Server.Start()))
	{
		return false;
	}
	const FString Root = GitUnrealUe::ToUe(Me.Root);
	const FString Content = Root / TEXT("Content/");
	const FString Mount = TEXT("/GitUnrealMissingTest/");
	FPackageName::RegisterMountPoint(Mount, Content);
	ON_SCOPE_EXIT { FPackageName::UnRegisterMountPoint(Mount, Content); };
	const FProviderTestNoValidation NoValidation;

	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	ON_SCOPE_EXIT { UEditorLoadingAndSavingUtils::NewBlankMap(false); };
	World->PersistentLevel->ConvertAllActorsToPackaging(true);
	const TWeakObjectPtr<AActor> Actor = World->SpawnActor<ATargetPoint>();
	if (!TestTrue(TEXT("save map"), UEditorLoadingAndSavingUtils::SaveMap(World, Mount + TEXT("Map"))))
	{
		return false;
	}
	const FString ActorFile = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(Actor->GetPackage()->GetName(), TEXT(".uasset")));
	const std::string ActorRelative = GitUnrealUe::ToStd(ActorFile.RightChop(Root.Len() + 1));

	Me.WriteFile(".gitattributes", "*.uasset lockable -text\n*.umap lockable -text\n");
	const bool bPushed = Me.Commit("initial") && Me.AddOrigin(Origin) && Me.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("initial push (%s)"), *GitUnrealUe::ToUe(Me.Error)), bPushed))
	{
		return false;
	}
	Me.Git({ "config", "lfs.url", Server.EndpointUrl() });
	Me.Git({ "config", "lfs.fetchexclude", "*" }); // git-lfs leaves the pointer instead of downloading
	GitUnrealTests::FTempRepo Teammate(Origin);
	if (!TestTrue(FString::Printf(TEXT("teammate (%s)"), *GitUnrealUe::ToUe(Teammate.Error)), Teammate.IsValid()))
	{
		return false;
	}
	FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*(GitUnrealUe::ToUe(Teammate.Root) / GitUnrealUe::ToUe(ActorRelative)), false);
	Teammate.DisableLfs(); // its pre-push hook refuses missing content
	Teammate.WriteFile(".gitattributes", "*.uasset lockable -text\n*.umap lockable -text\n" + ActorRelative + " filter=lfs\n");
	Teammate.WriteFile(ActorRelative, ProviderTestPointer);
	const bool bTeammatePushed = Teammate.Commit("newer actor") && Teammate.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("teammate pushes the actor (%s)"), *GitUnrealUe::ToUe(Teammate.Error)), bTeammatePushed))
	{
		return false;
	}

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(Root);
	Provider.Init();
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	AddExpectedError(TEXT("have no content yet"), EAutomationExpectedErrorFlags::Contains, 0);
	AddExpectedError(TEXT("Restart the editor first"), EAutomationExpectedErrorFlags::Contains, 0);
	TestTrue(TEXT("sync reports the missing content"), ProviderTestRun(Provider, ISourceControlOperation::Create<FSync>()) == ECommandResult::Failed);
	Provider.Tick();
	TestTrue(TEXT("the actor file is a pointer"), Me.ReadFile(ActorRelative) == ProviderTestPointer);
	TestTrue(TEXT("map not reloaded, actor still in it"), GEditor->GetEditorWorldContext().World() == World && Actor.IsValid());
	TestTrue(TEXT("read-only again"), IFileManager::Get().IsReadOnly(*ActorFile));
	TestTrue(TEXT("no checkout until the restart"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ ActorFile }) == ECommandResult::Failed);
	Provider.Close();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderChangelistCommitTest, "GitUnreal.Commit.Provider.Changelist",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderChangelistCommitTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	if (!GitUnrealTests::AreCommitTestsAllowed())
	{
		AddWarning(TEXT("Skipped: this test creates commits. Run Tools/RunCommitTests.ps1 to run it."));
		return true;
	}

	GitUnrealTests::FTempBareRepo Origin;
	GitUnrealTests::FTempRepo Me;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue(TEXT("setup"), Origin.IsValid() && Me.IsValid() && Server.Start()))
	{
		return false;
	}
	Me.WriteFile(".gitattributes", "*.uasset lockable\n");
	for (const char* File : { "A.uasset", "B.uasset", "Deleted.txt", "Later.txt", "Plain.txt" })
	{
		Me.WriteFile(File, "v1");
	}
	const bool bPushed = Me.Commit("initial") && Me.AddOrigin(Origin) && Me.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("initial push (%s)"), *GitUnrealUe::ToUe(Me.Error)), bPushed))
	{
		return false;
	}
	Me.Git({ "config", "lfs.url", Server.EndpointUrl() });
	Server.AddForeignLock("B.uasset", "someone else");
	const FString Root = GitUnrealUe::ToUe(Me.Root);
	const FString A = Root / TEXT("A.uasset");
	const FString Deleted = Root / TEXT("Deleted.txt");
	const FString Plain = Root / TEXT("Plain.txt");

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(Root);
	Provider.Init();
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	TestEqual(TEXT("empty; someone else's lock isn't in it"), ProviderTestChangelist(Provider, Root), FString());
	const FSourceControlChangelistRef Default = Provider.GetChangelists(EStateCacheUsage::Use)[0];
	auto MakeCheckIn = [](const TCHAR* Description)
	{
		const TSharedRef<FCheckIn> Operation = ISourceControlOperation::Create<FCheckIn>();
		Operation->SetDescription(FText::FromString(Description));
		return Operation;
	};

	// Check out, modify, and revert through the changelist: gone from it, and the lock is released.
	TestTrue(TEXT("check out A"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), { A }) == ECommandResult::Succeeded);
	TestEqual(TEXT("checked out is in it"), ProviderTestChangelist(Provider, Root), FString(TEXT("A.uasset")));
	Me.WriteFile("A.uasset", "v2");
	TestTrue(TEXT("revert"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevert>(), {}, Default) == ECommandResult::Succeeded);
	TestEqual(TEXT("empty after the revert"), ProviderTestChangelist(Provider, Root), FString());
	TestEqual(TEXT("A is back"), ProviderTestRead(A), FString(TEXT("v1")));
	TestEqual(TEXT("only the other lock is left"), Server.LockCount(), 1);

	// Submit it without a file list, while a file it didn't show has changed.
	TestTrue(TEXT("check out A again"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), { A }) == ECommandResult::Succeeded);
	Me.WriteFile("A.uasset", "v2");
	Me.WriteFile("New.txt", "new");
	TestTrue(TEXT("add"), ProviderTestRun(Provider, ISourceControlOperation::Create<FMarkForAdd>(), { Root / TEXT("New.txt") }) == ECommandResult::Succeeded);
	TestTrue(TEXT("delete"), ProviderTestRun(Provider, ISourceControlOperation::Create<FDelete>(), { Deleted }) == ECommandResult::Succeeded);
	TestEqual(TEXT("modified, new and deleted"), ProviderTestChangelist(Provider, Root), FString(TEXT("A.uasset|Deleted.txt|New.txt")));
	Me.WriteFile("Later.txt", "v2, not shown");
	TestTrue(TEXT("submit the changelist"), ProviderTestRun(Provider, MakeCheckIn(TEXT("changelist")), {}, Default) == ECommandResult::Succeeded);
	TestEqual(TEXT("only the unseen file is left"), ProviderTestChangelist(Provider, Root), FString(TEXT("Later.txt")));
	TestEqual(TEXT("lock released"), Server.LockCount(), 1);
	const FGitProcessResult Committed = Me.Repository->RunGit({ "show", "--name-only", "--format=", "origin/main" });
	TestEqual(TEXT("exactly the shown files were pushed"), GitUnrealUe::ToUe(Committed.StdOutString()).TrimStartAndEnd().Replace(TEXT("\n"), TEXT("|")), FString(TEXT("A.uasset|Deleted.txt|New.txt")));
	TestTrue(TEXT("revert Later.txt"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevert>(), {}, Default) == ECommandResult::Succeeded);

	// Changed without a checkout: a submit of selected files says so instead of leaving it out.
	IPlatformFile::GetPlatformPhysical().SetReadOnly(*A, false);
	Me.WriteFile("A.uasset", "v3");
	Me.WriteFile("Plain.txt", "v2");
	ProviderTestRun(Provider, ISourceControlOperation::Create<FUpdateStatus>());
	{
		TArray<FString> Files;
		FText Error;
		TestFalse(TEXT("A blocks the submit"), GitUnrealMenus::GetFilesToSubmit(Provider, { A, Plain }, Files, Error));
		TestTrue(TEXT("names it"), Files.Num() == 0 && Error.ToString().Contains(TEXT("A.uasset")));
	}
	TestTrue(TEXT("revert A"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevert>(), { A }) == ECommandResult::Succeeded);

	// A failed push keeps the file in the changelist; once pushed, even outside the editor, it leaves.
	{
		FGitProcess::SetFaultHook([](const std::vector<std::string>& Arguments)
		{
			FGitProcessFault Fault;
			Fault.KillAfterSeconds = std::find(Arguments.begin(), Arguments.end(), "push") != Arguments.end() ? 0.0 : -1.0;
			return Fault;
		});
		ON_SCOPE_EXIT { FGitProcess::SetFaultHook(nullptr); };
		AddExpectedError(TEXT("not pushed"), EAutomationExpectedErrorFlags::Contains, 0);
		AddExpectedError(TEXT("not on the server yet"), EAutomationExpectedErrorFlags::Contains, 0);
		TestTrue(TEXT("submit with a failed push fails"), ProviderTestRun(Provider, MakeCheckIn(TEXT("plain")), {}, Default) == ECommandResult::Failed);
	}
	TestEqual(TEXT("unpushed is in it"), ProviderTestChangelist(Provider, Root), FString(TEXT("Plain.txt")));
	TestTrue(TEXT("push outside the editor"), Me.PushToOrigin());
	ProviderTestRun(Provider, ISourceControlOperation::Create<FUpdateStatus>());
	TestEqual(TEXT("empty once pushed"), ProviderTestChangelist(Provider, Root), FString());

	// Revert Unchanged on the whole changelist gives up the checkout of A, and leaves the edit alone.
	TestTrue(TEXT("check out A again"), ProviderTestRun(Provider, ISourceControlOperation::Create<FCheckOut>(), { A }) == ECommandResult::Succeeded);
	Me.WriteFile("Plain.txt", "an edit to keep");
	TestEqual(TEXT("both listed"), ProviderTestChangelist(Provider, Root, EStateCacheUsage::ForceUpdate), FString(TEXT("A.uasset|Plain.txt")));
	TestTrue(TEXT("revert unchanged"), ProviderTestRun(Provider, ISourceControlOperation::Create<FRevertUnchanged>(), {}, Provider.GetChangelists(EStateCacheUsage::Use)[0]) == ECommandResult::Succeeded);
	TestEqual(TEXT("only the edit is left"), ProviderTestChangelist(Provider, Root), FString(TEXT("Plain.txt")));
	TestEqual(TEXT("the edit is untouched"), ProviderTestRead(Plain), FString(TEXT("an edit to keep")));

	Provider.Close();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProviderBackgroundTest, "GitUnreal.Commit.Provider.BackgroundRefresh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProviderBackgroundTest::RunTest(const FString& Parameters)
{
	using namespace GitUnrealProviderTestsPrivate;
	if (!GitUnrealTests::AreCommitTestsAllowed())
	{
		AddWarning(TEXT("Skipped: this test creates commits. Run Tools/RunCommitTests.ps1 to run it."));
		return true;
	}

	GitUnrealTests::FTempBareRepo Origin;
	GitUnrealTests::FTempRepo Me;
	GitUnrealTests::FMockLfsServer Server;
	if (!TestTrue(TEXT("setup"), Origin.IsValid() && Me.IsValid() && Server.Start()))
	{
		return false;
	}
	Me.WriteFile(".gitattributes", "*.uasset lockable\n");
	Me.WriteFile("Content/A.uasset", "a v1");
	Me.WriteFile("Content/B.uasset", "b v1");
	const bool bPushed = Me.Commit("initial") && Me.AddOrigin(Origin) && Me.PushToOrigin();
	if (!TestTrue(FString::Printf(TEXT("initial push (%s)"), *GitUnrealUe::ToUe(Me.Error)), bPushed))
	{
		return false;
	}
	Me.Git({ "config", "lfs.url", Server.EndpointUrl() });
	GitUnrealTests::FTempRepo Teammate(Origin);
	if (!TestTrue(FString::Printf(TEXT("teammate (%s)"), *GitUnrealUe::ToUe(Teammate.Error)), Teammate.IsValid()))
	{
		return false;
	}

	FGitUnrealProvider Provider;
	Provider.SetRepositoryPathOverride(GitUnrealUe::ToUe(Me.Root));
	Provider.SetBackgroundRefreshSeconds(1.0);
	Provider.Init();
	TestTrue(TEXT("connect"), ProviderTestRun(Provider, ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	const FString A = GitUnrealUe::ToUe(Me.Root) / TEXT("Content/A.uasset");
	const FString B = GitUnrealUe::ToUe(Me.Root) / TEXT("Content/B.uasset");
	FSourceControlStatePtr StateA = ProviderTestState(Provider, A);
	FSourceControlStatePtr StateB = ProviderTestState(Provider, B);
	TestTrue(TEXT("both files free and current"), StateA.IsValid() && StateB.IsValid() && StateA->IsCurrent() && StateB->CanCheckout());

	// A teammate pushes A and locks B. Nobody asks the provider for anything; it only ticks.
	Teammate.WriteFile("Content/A.uasset", "a v2, teammate");
	if (!TestTrue(TEXT("teammate push"), Teammate.Commit("teammate A") && Teammate.PushToOrigin()))
	{
		return false;
	}
	Server.AddForeignLock("Content/B.uasset", "someone else");
	bool bSeen = false;
	const double Start = FPlatformTime::Seconds();
	while (!bSeen && FPlatformTime::Seconds() - Start < 30.0)
	{
		Provider.Tick();
		StateA = ProviderTestState(Provider, A, false);
		StateB = ProviderTestState(Provider, B, false);
		bSeen = StateA.IsValid() && !StateA->IsCurrent() && StateB.IsValid() && StateB->IsCheckedOutOther();
		FPlatformProcess::Sleep(0.01f);
	}
	TestTrue(TEXT("the newer version and the lock show up on their own"), bSeen);
	TestEqual(TEXT("the working copy is untouched"), ProviderTestRead(A), FString(TEXT("a v1")));

	Provider.Close();
	return true;
}

#endif
