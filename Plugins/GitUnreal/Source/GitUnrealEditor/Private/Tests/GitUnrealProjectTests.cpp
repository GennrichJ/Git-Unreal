// A read-only check of GitUnreal against the project it is installed in (for trying it on a real
// project). It switches the editor's provider to GitUnreal for the duration of the test and back afterwards,
// connects (reads the locks from the server), reads status and history, and extracts one old revision to a
// temporary file. It never locks, commits, fetches or changes files in the repository.

#if WITH_DEV_AUTOMATION_TESTS

#include "CoreMinimal.h"
#include "HAL/FileManager.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlRevision.h"
#include "ISourceControlState.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/SecureHash.h"
#include "Misc/Paths.h"
#include "SourceControlOperations.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProjectReadOnlyTest, "GitUnreal.Project.ReadOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProjectReadOnlyTest::RunTest(const FString& Parameters)
{
	ISourceControlModule& Module = ISourceControlModule::Get();
	const FName Previous = Module.GetProvider().GetName();
	Module.SetProvider("Git-Unreal");
	ISourceControlProvider& Provider = Module.GetProvider();
	ON_SCOPE_EXIT
	{
		Module.SetProvider(Previous);
	};

	// Results go to the log as well as the test report, so a headless run can be read from the log.
	auto Report = [this](const FString& Text)
	{
		AddInfo(Text);
		UE_LOG(LogTemp, Display, TEXT("GitUnreal.Project: %s"), *Text);
	};
	auto Timed = [&Report](const TCHAR* What, TFunctionRef<bool()> Work)
	{
		const double Start = FPlatformTime::Seconds();
		const bool bOk = Work();
		Report(FString::Printf(TEXT("%s: %.2f s%s"), What, FPlatformTime::Seconds() - Start, bOk ? TEXT("") : TEXT(" (FAILED)")));
		return bOk;
	};

	Provider.Init();
	if (!TestTrue(TEXT("available"), Provider.IsAvailable()))
	{
		return false;
	}
	TestTrue(TEXT("connect"), Timed(TEXT("Connect (reads locks from the server)"), [&Provider]()
	{
		return Provider.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded;
	}));
	Report(Provider.GetStatusText().ToString());

	// File sets of increasing size: the first N packages under Content.
	TArray<FString> Packages;
	IFileManager::Get().FindFilesRecursive(Packages, *FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir()), TEXT("*.uasset"), true, false);
	Packages.Sort();
	for (const int32 Count : { 20, 100, 300 })
	{
		TArray<FString> Files(Packages.GetData(), FMath::Min(Count, Packages.Num()));
		const FString What = FString::Printf(TEXT("UpdateStatus, %d files"), Files.Num());
		TestTrue(What, Timed(*What, [&Provider, &Files]()
		{
			return Provider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), Files) == ECommandResult::Succeeded;
		}));
	}
	TestTrue(TEXT("status of Content"), Timed(TEXT("UpdateStatus, Content folder"), [&Provider]()
	{
		return Provider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), TArray<FString>{ FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir()) }) == ECommandResult::Succeeded;
	}));

	// What the cache knows now.
	int32 Changed = 0, Ours = 0, Others = 0, Stale = 0;
	for (const FSourceControlStateRef& State : Provider.GetCachedStateByPredicate([](const FSourceControlStateRef&) { return true; }))
	{
		Changed += State->IsModified() ? 1 : 0;
		Ours += State->IsCheckedOut() && !State->IsModified() ? 1 : 0;
		Others += State->IsCheckedOutOther() ? 1 : 0;
		Stale += !State->IsCurrent() ? 1 : 0;
	}
	Report(FString::Printf(TEXT("Cache: %d changed, %d checked out by you (unchanged), %d checked out by others, %d with newer versions on the server"), Changed, Ours, Others, Stale));
	const TOptional<bool> AtLatest = Provider.IsAtLatestRevision();
	Report(FString::Printf(TEXT("At latest revision (as of the last fetch): %s"), AtLatest.IsSet() ? (AtLatest.GetValue() ? TEXT("yes") : TEXT("no")) : TEXT("unknown")));

	// History of two assets, and one old revision extracted (an LFS file must come out as content).
	for (int32 Index = 0; Index < FMath::Min(2, Packages.Num()); ++Index)
	{
		const FString& File = Packages[Index * (Packages.Num() / 2)];
		const TSharedRef<FUpdateStatus> Update = ISourceControlOperation::Create<FUpdateStatus>();
		Update->SetUpdateHistory(true);
		const FString What = FString::Printf(TEXT("History of %s"), *FPaths::GetCleanFilename(File));
		Timed(*What, [&Provider, &Update, &File]() { return Provider.Execute(Update, TArray<FString>{ File }) == ECommandResult::Succeeded; });
		const FSourceControlStatePtr State = Provider.GetState(File, EStateCacheUsage::Use);
		if (!TestTrue(TEXT("state"), State.IsValid()) || !TestTrue(FString::Printf(TEXT("%s has history"), *File), State->GetHistorySize() > 0))
		{
			continue;
		}
		const TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> Oldest = State->GetHistoryItem(State->GetHistorySize() - 1);
		Report(FString::Printf(TEXT("  %d revisions; oldest %s by %s: %s"), State->GetHistorySize(), *Oldest->GetRevision(), *Oldest->GetUserName(), *Oldest->GetDescription().Left(60)));
		if (Index == 0)
		{
			FString TempFile;
			const bool bGot = Timed(TEXT("  Extract the oldest revision"), [&Oldest, &TempFile]() { return Oldest->Get(TempFile); });
			if (TestTrue(TEXT("extract revision"), bGot))
			{
				TArray<uint8> Head;
				Head.SetNumUninitialized(64);
				TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*TempFile));
				const int64 Size = Reader.IsValid() ? Reader->TotalSize() : 0;
				if (Reader.IsValid() && Size >= 4)
				{
					Reader->Serialize(Head.GetData(), 4);
				}
				// Unreal packages start with the magic number 0x9E2A83C1 (stored little-endian).
				const bool bPackage = Size >= 4 && Head[0] == 0xC1 && Head[1] == 0x83 && Head[2] == 0x2A && Head[3] == 0x9E;
				TestTrue(TEXT("extracted file is a real package, not an LFS pointer"), bPackage);
				Report(FString::Printf(TEXT("  Extracted %lld bytes to %s"), Size, *TempFile));
				Reader.Reset();
				IFileManager::Get().Delete(*TempFile);
			}
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGitUnrealProjectCheckOutRevertTest, "GitUnreal.Project.CheckOutRevert",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGitUnrealProjectCheckOutRevertTest::RunTest(const FString& Parameters)
{
	// Takes one real lock on the server, on the asset named with -GitUnrealTestAsset=<path relative to the
	// project>, and releases it. The file's content must not change. Skipped without the switch.
	FString Asset;
	if (!FParse::Value(FCommandLine::Get(), TEXT("GitUnrealTestAsset="), Asset))
	{
		AddWarning(TEXT("Skipped: pass -GitUnrealTestAsset=<asset path> to lock and release a real asset."));
		return true;
	}
	const FString File = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / Asset);
	if (!TestTrue(FString::Printf(TEXT("%s exists"), *File), IFileManager::Get().FileExists(*File)))
	{
		return false;
	}
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	const FString HashBefore = LexToString(FMD5Hash::HashFile(*File));

	ISourceControlModule& Module = ISourceControlModule::Get();
	const FName Previous = Module.GetProvider().GetName();
	Module.SetProvider("Git-Unreal");
	ISourceControlProvider& Provider = Module.GetProvider();
	Provider.Init();
	auto Report = [this](const FString& Text)
	{
		AddInfo(Text);
		UE_LOG(LogTemp, Display, TEXT("GitUnreal.Project: %s"), *Text);
	};
	auto Describe = [](const FSourceControlStatePtr& State)
	{
		if (!State.IsValid())
		{
			return FString(TEXT("no state"));
		}
		FString Who;
		const bool bOther = State->IsCheckedOutOther(&Who);
		return FString::Printf(TEXT("checked out %d, by other %d%s, modified %d, current %d, can checkout %d, can edit %d, can revert %d"),
			State->IsCheckedOut(), bOther, bOther ? *(TEXT(" (") + Who + TEXT(")")) : TEXT(""), State->IsModified(), State->IsCurrent(),
			State->CanCheckout(), State->CanEdit(), State->CanRevert());
	};
	auto Timed = [&Report](const FString& What, TFunctionRef<ECommandResult::Type()> Work)
	{
		const double Start = FPlatformTime::Seconds();
		const ECommandResult::Type Result = Work();
		Report(FString::Printf(TEXT("%s: %.2f s, %s"), *What, FPlatformTime::Seconds() - Start, Result == ECommandResult::Succeeded ? TEXT("succeeded") : TEXT("FAILED")));
		return Result == ECommandResult::Succeeded;
	};

	bool bLocked = false;
	ON_SCOPE_EXIT
	{
		if (bLocked) // something failed while we held the lock: release it (a soft revert only unlocks)
		{
			const TSharedRef<FRevert> Release = ISourceControlOperation::Create<FRevert>();
			Release->SetSoftRevert(true);
			Provider.Execute(Release, TArray<FString>{ File });
		}
		Module.SetProvider(Previous);
	};

	TestTrue(TEXT("connect"), Provider.Execute(ISourceControlOperation::Create<FConnect>()) == ECommandResult::Succeeded);
	FSourceControlStatePtr State = Provider.GetState(File, EStateCacheUsage::ForceUpdate);
	Report(TEXT("Before: ") + Describe(State));
	if (!TestTrue(TEXT("can be checked out"), State.IsValid() && State->CanCheckout()))
	{
		return false;
	}
	TestTrue(TEXT("read-only before"), PlatformFile.IsReadOnly(*File));

	bLocked = Timed(TEXT("Check out"), [&Provider, &File]() { return Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), TArray<FString>{ File }); });
	TestTrue(TEXT("check out"), bLocked);
	State = Provider.GetState(File, EStateCacheUsage::Use);
	Report(TEXT("After check out: ") + Describe(State));
	TestTrue(TEXT("checked out by us"), State.IsValid() && State->IsCheckedOut() && State->CanEdit());
	TestFalse(TEXT("writable after check out"), PlatformFile.IsReadOnly(*File));

	const bool bReverted = Timed(TEXT("Revert"), [&Provider, &File]() { return Provider.Execute(ISourceControlOperation::Create<FRevert>(), TArray<FString>{ File }); });
	TestTrue(TEXT("revert"), bReverted);
	bLocked = !bReverted;
	{
		const TSharedRef<FUpdateStatus> Update = ISourceControlOperation::Create<FUpdateStatus>();
		Update->SetForceUpdate(true); // re-read the locks from the server
		Provider.Execute(Update, TArray<FString>{ File });
	}
	State = Provider.GetState(File, EStateCacheUsage::Use);
	Report(TEXT("After revert (locks re-read from the server): ") + Describe(State));
	TestTrue(TEXT("released"), State.IsValid() && !State->IsCheckedOut() && !State->IsCheckedOutOther() && State->CanCheckout());
	TestTrue(TEXT("read-only after revert"), PlatformFile.IsReadOnly(*File));
	TestEqual(TEXT("content unchanged"), LexToString(FMD5Hash::HashFile(*File)), HashBefore);
	return true;
}

#endif
