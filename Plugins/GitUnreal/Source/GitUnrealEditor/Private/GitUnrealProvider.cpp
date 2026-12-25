#include "GitUnrealProvider.h"

#include "GitUnrealChangelist.h"
#include "GitUnrealConversions.h"
#include "GitUnrealCredentials.h"
#include "GitUnrealLockClient.h"
#include "GitUnrealLockManager.h"
#include "GitUnrealSettings.h"
#include "GitUnrealState.h"
#include "GitUnrealWorkers.h"
#include "GitUnrealWorkflow.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Dialog/SMessageDialog.h"
#include "Editor.h"
#include "EditorBuildUtils.h"
#include "Engine/Blueprint.h"
#include "Engine/Level.h"
#include "Engine/LevelStreaming.h"
#include "Engine/UserDefinedEnum.h"
#include "Engine/World.h"
#include "ExternalPackageHelper.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/Event.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "LevelInstance/LevelInstanceSubsystem.h"
#include "Logging/MessageLog.h"
#include "Misc/App.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/QueuedThreadPool.h"
#include "PackageTools.h"
#include "ScopedSourceControlProgress.h"
#include "SourceControlHelpers.h"
#include "SourceControlOperations.h"
#include "SourceControlWindows.h"
#include "StructUtils/UserDefinedStruct.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UnrealEdMisc.h"
#include "Widgets/Notifications/SNotificationList.h"
#if SOURCE_CONTROL_WITH_SLATE
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#endif

#define LOCTEXT_NAMESPACE "GitUnreal"

DEFINE_LOG_CATEGORY(LogGitUnrealEditor);

namespace GitUnrealProviderPrivate
{
	/** Shown in the editor's provider list, and saved in each project's settings: changing it disconnects them. */
	const FName ProviderName("Git-Unreal");

	/** Background refresh: the first one, soon after connecting, and the longest wait after failures. */
	constexpr double FirstRefreshSeconds = 10.0;
	constexpr double MaxRefreshSeconds = 60.0 * 60.0;

	template <typename T>
	TSharedRef<IGitUnrealWorker, ESPMode::ThreadSafe> ProviderMakeWorker(FGitUnrealProvider& Provider)
	{
		return MakeShared<T, ESPMode::ThreadSafe>(Provider);
	}
}

FGitUnrealProvider::FGitUnrealProvider()
	: ChangelistState(MakeShared<FGitUnrealChangelistState, ESPMode::ThreadSafe>(MakeShared<FGitUnrealChangelist, ESPMode::ThreadSafe>()))
{
}

FGitUnrealProvider::~FGitUnrealProvider()
{
	Close();
}

const FName& FGitUnrealProvider::GetName() const
{
	return GitUnrealProviderPrivate::ProviderName;
}

FGitUnrealConnectionPtr FGitUnrealProvider::CreateConnection(FString& OutError) const
{
	const FString Folder = RepositoryPathOverride.IsEmpty() ? FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()) : RepositoryPathOverride;

	using namespace GitUnrealUe;
	FGitLocator::AddKnownToolFoldersToPath();
	const std::string GitPath = FGitLocator::FindGit();
	if (GitPath.empty())
	{
		OutError = TEXT("git was not found. Install Git for Windows (or git from your package manager) and restart the editor.");
		return nullptr;
	}

	const FGitUnrealConnectionPtr NewConnection = MakeShared<FGitUnrealConnection, ESPMode::ThreadSafe>();
	std::string Error;
	if (!FGitLocator::CheckVersions(GitPath, NewConnection->GitVersion, NewConnection->LfsVersion, Error))
	{
		OutError = ToUe(Error);
		return nullptr;
	}
	NewConnection->Repository = FGitRepository::Open(GitPath, ToStd(Folder), Error);
	if (!NewConnection->Repository)
	{
		OutError = ToUe(Error);
		return nullptr;
	}
	const std::shared_ptr<FGitRepository> Repository = NewConnection->Repository;

	const std::string RemoteName = Repository->GetUpstreamRemote().empty() ? std::string("origin") : Repository->GetUpstreamRemote();
	const FGitProcessResult Remote = Repository->RunGit({ "remote", "get-url", RemoteName });
	NewConnection->RemoteUrl = Remote.Succeeded() ? ToUe(GitUnreal::RedactUrls(GitUnreal::Trim(Remote.StdOutString()))) : FString();
	const FGitProcessResult User = Repository->RunGit({ "config", "user.name" });
	NewConnection->UserName = User.Succeeded() ? ToUe(GitUnreal::Trim(User.StdOutString())) : FString();

	// Locking needs an LFS endpoint: lfs.url, or one derived from the remote, as git-lfs resolves it. Without
	// one, lockable files are treated as ordinary files (no checkout is offered).
	FGitLfsLockClientSettings LockSettings;
	std::string LockError;
	if (FGitLfsLockClientSettings::FromRepository(*Repository, LockSettings, LockError))
	{
		NewConnection->LfsEndpoint = ToUe(GitUnreal::RedactUrls(LockSettings.EndpointUrl));
		NewConnection->LockClient = std::make_shared<FGitLfsLockClient>(LockSettings, CreateGitCredentialProvider(Repository, LockSettings.Ssh));
		NewConnection->LockManager = std::make_shared<FGitLockManager>(Repository, NewConnection->LockClient);
	}
	else
	{
		UE_LOG(LogGitUnrealEditor, Log, TEXT("No LFS locking for %s%s"), *ToUe(Repository->GetRoot()), LockError.empty() ? TEXT(" (no LFS endpoint)") : *(TEXT(": ") + ToUe(LockError)));
	}

	FGitWorkflowSettings WorkflowSettings;
	WorkflowSettings.BackupRoot = RepositoryPathOverride.IsEmpty()
		? ToStd(FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("GitUnreal") / TEXT("Backup")))
		: GitUnreal::JoinPath(Repository->GetGitDir(), "gitunreal/backup");
	FGitUnrealProvider* MutableThis = const_cast<FGitUnrealProvider*>(this);
	WorkflowSettings.BeforeIncomingUpdate = [MutableThis](const std::vector<std::string>& Incoming, std::vector<std::string>& OutInUse, std::string& OutHookError)
	{
		TArray<FString> InUse;
		FString HookError;
		const bool bOk = MutableThis->BeforeIncomingUpdate(ToUeArray(Incoming), InUse, HookError);
		for (const FString& Path : InUse)
		{
			OutInUse.push_back(ToStd(Path));
		}
		OutHookError = ToStd(HookError);
		return bOk;
	};
	WorkflowSettings.AfterIncomingUpdate = [MutableThis](const std::vector<std::string>& Updated)
	{
		MutableThis->AfterIncomingUpdate(ToUeArray(Updated));
	};
	NewConnection->Workflow = std::make_shared<FGitWorkflow>(Repository, NewConnection->LockManager, WorkflowSettings);
	return NewConnection;
}

void FGitUnrealProvider::Init(bool bForceConnection)
{
	bClosing = false;
	if (!ReadPool)
	{
		ReadPool = FQueuedThreadPool::Allocate();
		ReadPool->Create(1, 256 * 1024, TPri_Normal, TEXT("GitUnrealRead"));
		WritePool = FQueuedThreadPool::Allocate();
		WritePool->Create(1, 256 * 1024, TPri_Normal, TEXT("GitUnrealWrite"));
	}
	BackgroundRefreshBackoff = 0.0;
	LastBackgroundRefresh = 0.0;
	InitTime = FPlatformTime::Seconds();
	if (!Connection.IsValid())
	{
		Connection = CreateConnection(ConnectionError);
		if (Connection.IsValid())
		{
			using namespace GitUnrealUe;
			UE_LOG(LogGitUnrealEditor, Log, TEXT("Git-Unreal: %s (branch '%s', git %s, git-lfs %s, locking %s)"),
				*ToUe(Connection->Repository->GetRoot()), *ToUe(Connection->Repository->GetBranch()), *ToUe(Connection->GitVersion.ToString()),
				*ToUe(Connection->LfsVersion.ToString()), Connection->LockManager ? *Connection->LfsEndpoint : TEXT("off"));
		}
		else
		{
			UE_LOG(LogGitUnrealEditor, Warning, TEXT("Git-Unreal: %s"), *ConnectionError);
		}
	}
}

void FGitUnrealProvider::Close()
{
	bClosing = true;
	// Wake workers waiting for the game thread, so they can finish.
	{
		FScopeLock Lock(&GameThreadWorkMutex);
		for (FGameThreadWork& Item : GameThreadWork)
		{
			if (Item.Done.IsValid())
			{
				Item.Done->Trigger();
			}
		}
		GameThreadWork.Reset();
	}
	for (FQueuedThreadPool** Pool : { &ReadPool, &WritePool })
	{
		if (*Pool)
		{
			(*Pool)->Destroy(); // abandons queued commands, waits for running ones
			delete *Pool;
			*Pool = nullptr;
		}
	}
	for (FGitUnrealCommand* Command : CommandQueue)
	{
		if (Command->bAutoDelete)
		{
			delete Command;
		}
	}
	CommandQueue.Reset();
	StateCache.Reset();
	ChangelistState->Files.Reset();
	bChangelistOutdated = false;
	bChangelistKnown = false;
	Connection.Reset();
	LastSummary = FGitUnrealSummary();
	PackagesToReload.Reset();
}

FText FGitUnrealProvider::GetLockingText() const
{
	if (!Connection.IsValid() || !Connection->LockManager)
	{
		return LOCTEXT("LockingOff", "off (no LFS endpoint)");
	}
	if (LastSummary.bValid && !LastSummary.bLocksKnown)
	{
		return LOCTEXT("LockingUnknown", "could not read locks from the server (see the output log)");
	}
	return FText::Format(LOCTEXT("LockingOn", "{0} {0}|plural(one=lock,other=locks) held by you"), LastSummary.OurLocks);
}

FText FGitUnrealProvider::GetStatusText() const
{
	if (!Connection.IsValid())
	{
		return FText::FromString(ConnectionError);
	}
	using namespace GitUnrealUe;
	FFormatNamedArguments Args;
	Args.Add(TEXT("Root"), FText::FromString(ToUe(Connection->Repository->GetRoot())));
	Args.Add(TEXT("Branch"), FText::FromString(ToUe(Connection->Repository->GetBranch())));
	Args.Add(TEXT("Remote"), FText::FromString(Connection->RemoteUrl));
	Args.Add(TEXT("User"), FText::FromString(Connection->UserName));
	Args.Add(TEXT("Versions"), FText::FromString(FString::Printf(TEXT("git %s, git-lfs %s"), *ToUe(Connection->GitVersion.ToString()), *ToUe(Connection->LfsVersion.ToString()))));
	Args.Add(TEXT("Locking"), GetLockingText());
	return FText::Format(LOCTEXT("StatusText", "Repository: {Root}\nBranch: {Branch}\nRemote: {Remote}\nUser: {User}\n{Versions}\nLocking: {Locking}"), Args);
}

TMap<ISourceControlProvider::EStatus, FString> FGitUnrealProvider::GetStatus() const
{
	TMap<EStatus, FString> Result;
	Result.Add(EStatus::Enabled, IsEnabled() ? TEXT("Yes") : TEXT("No"));
	Result.Add(EStatus::Connected, IsAvailable() ? TEXT("Yes") : TEXT("No"));
	if (Connection.IsValid())
	{
		Result.Add(EStatus::User, Connection->UserName);
		Result.Add(EStatus::Repository, GitUnrealUe::ToUe(Connection->Repository->GetRoot()));
		Result.Add(EStatus::Remote, Connection->RemoteUrl);
		Result.Add(EStatus::Branch, GitUnrealUe::ToUe(Connection->Repository->GetBranch()));
	}
	return Result;
}

bool FGitUnrealProvider::IsEnabled() const
{
	return Connection.IsValid();
}

bool FGitUnrealProvider::IsAvailable() const
{
	return Connection.IsValid();
}

TOptional<bool> FGitUnrealProvider::IsAtLatestRevision() const
{
	if (!LastSummary.bValid || LastSummary.Behind < 0)
	{
		return TOptional<bool>();
	}
	return LastSummary.Behind == 0;
}

TOptional<int> FGitUnrealProvider::GetNumLocalChanges() const
{
	return LastSummary.bValid ? TOptional<int>(LastSummary.LocalChanges) : TOptional<int>();
}

TSharedRef<FGitUnrealState, ESPMode::ThreadSafe> FGitUnrealProvider::GetStateInternal(const FString& Filename)
{
	if (TSharedRef<FGitUnrealState, ESPMode::ThreadSafe>* State = StateCache.Find(Filename))
	{
		return *State;
	}
	TSharedRef<FGitUnrealState, ESPMode::ThreadSafe> NewState = MakeShared<FGitUnrealState, ESPMode::ThreadSafe>(Filename);
	StateCache.Add(Filename, NewState);
	return NewState;
}

ECommandResult::Type FGitUnrealProvider::GetState(const TArray<FString>& InFiles, TArray<FSourceControlStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage)
{
	if (!IsEnabled())
	{
		return ECommandResult::Failed;
	}
	const TArray<FString> AbsoluteFiles = SourceControlHelpers::AbsoluteFilenames(InFiles);
	if (InStateCacheUsage == EStateCacheUsage::ForceUpdate)
	{
		Execute(ISourceControlOperation::Create<FUpdateStatus>(), AbsoluteFiles);
	}
	for (const FString& File : AbsoluteFiles)
	{
		OutState.Add(GetStateInternal(File));
	}
	return ECommandResult::Succeeded;
}

TArray<FSourceControlStateRef> FGitUnrealProvider::GetCachedStateByPredicate(TFunctionRef<bool(const FSourceControlStateRef&)> Predicate) const
{
	TArray<FSourceControlStateRef> Result;
	for (const TPair<FString, TSharedRef<FGitUnrealState, ESPMode::ThreadSafe>>& Pair : StateCache)
	{
		const FSourceControlStateRef State = Pair.Value;
		if (Predicate(State))
		{
			Result.Add(State);
		}
	}
	return Result;
}

FDelegateHandle FGitUnrealProvider::RegisterSourceControlStateChanged_Handle(const FSourceControlStateChanged::FDelegate& SourceControlStateChanged)
{
	return OnSourceControlStateChanged.Add(SourceControlStateChanged);
}

void FGitUnrealProvider::UnregisterSourceControlStateChanged_Handle(FDelegateHandle Handle)
{
	OnSourceControlStateChanged.Remove(Handle);
}

TSharedPtr<IGitUnrealWorker, ESPMode::ThreadSafe> FGitUnrealProvider::CreateWorker(const FName& OperationName)
{
	using namespace GitUnrealProviderPrivate;
	static const TMap<FName, TSharedRef<IGitUnrealWorker, ESPMode::ThreadSafe> (*)(FGitUnrealProvider&)> Factories = {
		{ "Connect", &ProviderMakeWorker<FGitUnrealConnectWorker> },
		{ "UpdateStatus", &ProviderMakeWorker<FGitUnrealUpdateStatusWorker> },
		{ "UpdateChangelistsStatus", &ProviderMakeWorker<FGitUnrealUpdateChangelistsWorker> },
		{ "CheckOut", &ProviderMakeWorker<FGitUnrealCheckOutWorker> },
		{ "CheckIn", &ProviderMakeWorker<FGitUnrealCheckInWorker> },
		{ "MarkForAdd", &ProviderMakeWorker<FGitUnrealMarkForAddWorker> },
		{ "Delete", &ProviderMakeWorker<FGitUnrealDeleteWorker> },
		{ "Revert", &ProviderMakeWorker<FGitUnrealRevertWorker> },
		{ "RevertUnchanged", &ProviderMakeWorker<FGitUnrealRevertUnchangedWorker> },
		{ "Sync", &ProviderMakeWorker<FGitUnrealSyncWorker> },
		{ "SyncPreview", &ProviderMakeWorker<FGitUnrealSyncPreviewWorker> },
		{ "Resolve", &ProviderMakeWorker<FGitUnrealResolveWorker> },
	};
	if (const auto* Factory = Factories.Find(OperationName))
	{
		return (*Factory)(*this);
	}
	return nullptr;
}

bool FGitUnrealProvider::CanExecuteOperation(const FSourceControlOperationRef& InOperation) const
{
	static const TSet<FName> Supported = { "Connect", "UpdateStatus", "UpdateChangelistsStatus", "CheckOut", "CheckIn", "MarkForAdd", "Delete", "Revert", "RevertUnchanged", "Sync", "SyncPreview", "Resolve" };
	return Supported.Contains(InOperation->GetName());
}

ECommandResult::Type FGitUnrealProvider::Execute(const FSourceControlOperationRef& InOperation, FSourceControlChangelistPtr InChangelist, const TArray<FString>& InFiles, EConcurrency::Type InConcurrency, const FSourceControlOperationComplete& InOperationCompleteDelegate)
{
	if (!IsEnabled() && InOperation->GetName() != "Connect")
	{
		InOperation->AddErrorMessge(FText::FromString(ConnectionError.IsEmpty() ? FString(TEXT("Git-Unreal is not connected.")) : ConnectionError));
		InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}
	if (!ReadPool)
	{
		Init(false);
	}

	const TSharedPtr<IGitUnrealWorker, ESPMode::ThreadSafe> Worker = CreateWorker(InOperation->GetName());
	if (!Worker.IsValid())
	{
		// The View Changes window offers these whatever CanExecuteOperation says.
		static const TSet<FName> ChangelistOperations = { "NewChangelist", "DeleteChangelist", "EditChangelist", "MoveToChangelist", "Shelve", "Unshelve", "DeleteShelved" };
		const FText Message = FText::Format(ChangelistOperations.Contains(InOperation->GetName())
			? LOCTEXT("UnsupportedChangelist", "Operation '{0}' is not supported by Git-Unreal: there is only the default changelist, without a saved description or shelving.")
			: LOCTEXT("Unsupported", "Operation '{0}' is not supported by Git-Unreal."), FText::FromName(InOperation->GetName()));
		FMessageLog("SourceControl").Error(Message);
		InOperation->AddErrorMessge(Message);
		InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}

	TArray<FString> Files = InFiles;
	FText ChangelistError;
	if (!ResolveChangelist(InOperation, InChangelist, Files, ChangelistError))
	{
		FMessageLog("SourceControl").Error(ChangelistError);
		InOperation->AddErrorMessge(ChangelistError);
		InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}

	FText StaleError;
	if (!CheckNotStale(InOperation, Files, StaleError))
	{
		FMessageLog("SourceControl").Error(StaleError);
		NotifyIfCheckOutFailed(InOperation, { StaleError });
		InOperation->AddErrorMessge(StaleError);
		InOperationCompleteDelegate.ExecuteIfBound(InOperation, ECommandResult::Failed);
		return ECommandResult::Failed;
	}

	FGitUnrealCommand* Command = new FGitUnrealCommand(InOperation, Worker.ToSharedRef());
	Command->Files = SourceControlHelpers::AbsoluteFilenames(Files);
	Command->OperationCompleteDelegate = InOperationCompleteDelegate;
	Command->Connection = Connection;
	Command->PreviouslyInteresting = GetInterestingFiles();

	if (InConcurrency == EConcurrency::Synchronous)
	{
		Command->bAutoDelete = false;
		return ExecuteSynchronousCommand(*Command, InOperation->GetInProgressString());
	}
	Command->bAutoDelete = true;
	return IssueCommand(*Command);
}

void FGitUnrealProvider::NotifyIfCheckOutFailed(const FSourceControlOperationRef& InOperation, const TArray<FText>& Reasons)
{
	if (InOperation->GetName() != "CheckOut" || Reasons.Num() == 0)
	{
		return;
	}
	const FText Message = Reasons.Num() == 1 ? Reasons[0]
		: FText::Format(LOCTEXT("CheckOutFailedMore", "{0}\n({1} more in the message log)"), Reasons[0], FText::AsNumber(Reasons.Num() - 1));
	NotifyLater(Message);
}

bool FGitUnrealProvider::IsEditorBuildRunning() const
{
	if (BuildRunningOverride)
	{
		return BuildRunningOverride();
	}
	return (GEditor && GEditor->IsLightingBuildCurrentlyRunning()) || FEditorBuildUtils::IsBuildCurrentlyRunning();
}

bool FGitUnrealProvider::IsPlaying() const
{
	if (PlayingOverride)
	{
		return PlayingOverride();
	}
	return GEditor && GEditor->IsPlaySessionInProgress();
}

void FGitUnrealProvider::NotifyLater(const FText& Message)
{
	RunOnGameThreadLater([this, Message]()
	{
		if (NotifyOverride)
		{
			NotifyOverride(Message);
		}
		else if (FSlateApplication::IsInitialized() && !FApp::IsUnattended() && !IsRunningCommandlet())
		{
			FMessageLog("SourceControl").Notify(Message, EMessageSeverity::Error, /*bForce*/ true);
		}
	});
}

void FGitUnrealProvider::OfferSyncLater()
{
	RunOnGameThreadLater([this]()
	{
		const FText Message = LOCTEXT("MergedOnServer", "The server had newer commits, so your check-in was merged with them there. Every check-in adds another merge commit until you sync.");
		if (NotifyOverride)
		{
			NotifyOverride(Message);
			return;
		}
		if (!FSlateApplication::IsInitialized() || FApp::IsUnattended() || IsRunningCommandlet())
		{
			return;
		}
		auto Close = [](const TWeakPtr<SNotificationItem>& Weak)
		{
			if (const TSharedPtr<SNotificationItem> Item = Weak.Pin())
			{
				Item->SetExpireDuration(0.0f);
				Item->ExpireAndFadeout();
			}
		};
		Close(SyncOffer);
		const TSharedRef<TWeakPtr<SNotificationItem>> Shown = MakeShared<TWeakPtr<SNotificationItem>>();
		FNotificationInfo Info(Message);
		Info.ExpireDuration = 15.0f;
		Info.ButtonDetails.Add(FNotificationButtonInfo(
			LOCTEXT("MergedSync", "Sync Content"),
			LOCTEXT("MergedSyncTooltip", "Offers to save, then downloads the latest version of the whole branch."),
			FSimpleDelegate::CreateLambda([this, Close, Shown]()
			{
				// As for the menu entry: a sync can end in restarting the editor, never during a play session.
				if (IsPlaying())
				{
					NotifyLater(LOCTEXT("MergedSyncPlaying", "Stop the play session before syncing: it can end in restarting the editor."));
					if (const TSharedPtr<SNotificationItem> Item = Shown->Pin())
					{
						Item->SetExpireDuration(TNumericLimits<float>::Max()); // the offer stays, for afterwards
					}
					return;
				}
				Close(*Shown);
				if (FSourceControlWindows::CanSyncLatest())
				{
					FSourceControlWindows::SyncLatest();
				}
			}),
			SNotificationItem::CS_None));
		Info.ButtonDetails.Add(FNotificationButtonInfo(LOCTEXT("MergedLater", "Later"), FText::GetEmpty(),
			FSimpleDelegate::CreateLambda([Close, Shown]() { Close(*Shown); }), SNotificationItem::CS_None));
		SyncOffer = FSlateNotificationManager::Get().AddNotification(Info);
		*Shown = SyncOffer;
	});
}

TArray<FString> FGitUnrealProvider::GetInterestingFiles() const
{
	TArray<FString> Files;
	for (const TPair<FString, TSharedRef<FGitUnrealState, ESPMode::ThreadSafe>>& Pair : StateCache)
	{
		const FGitUnrealFileData& Data = Pair.Value->Data;
		if (Data.IsChanged() || Data.bLockedByUs || Data.bUnpushed || !Data.LockOwner.IsEmpty() || Data.bNotAtHead || Data.State == EGitUnrealWorkingState::Untracked)
		{
			Files.Add(Pair.Key);
		}
	}
	return Files;
}

double FGitUnrealProvider::GetBackgroundRefreshSetting()
{
	return 60.0 * FMath::Max(0, GetDefault<UGitUnrealSettings>()->BackgroundFetchMinutes);
}

double FGitUnrealProvider::GetBackgroundRefreshSeconds() const
{
	if (BackgroundRefreshSeconds.IsSet())
	{
		return BackgroundRefreshSeconds.GetValue();
	}
	return IsRunningCommandlet() || FApp::IsUnattended() || !RepositoryPathOverride.IsEmpty() ? 0.0 : GetBackgroundRefreshSetting();
}

void FGitUnrealProvider::StartBackgroundRefreshIfDue()
{
	// Only when nothing else is queued or running: the editor's own operations go first.
	const double Interval = GetBackgroundRefreshSeconds();
	if (Interval <= 0.0 || !Connection.IsValid() || !WritePool || bClosing || SynchronousDepth > 0 || CommandQueue.Num() > 0)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	const double Delay = FMath::Max(Interval, BackgroundRefreshBackoff);
	const double Due = LastBackgroundRefresh > 0.0 ? LastBackgroundRefresh + Delay : InitTime + FMath::Min(Interval, GitUnrealProviderPrivate::FirstRefreshSeconds);
	const double LastFetch = Connection->LastFetch.load();
	if (Now < Due || (LastFetch > 0.0 && Now < LastFetch + Delay))
	{
		return;
	}
	const TSharedRef<IGitUnrealWorker, ESPMode::ThreadSafe> Worker = MakeShared<FGitUnrealBackgroundRefreshWorker, ESPMode::ThreadSafe>(*this);
	FGitUnrealCommand* Command = new FGitUnrealCommand(ISourceControlOperation::Create<FUpdateStatus>(), Worker);
	Command->Connection = Connection;
	Command->PreviouslyInteresting = GetInterestingFiles();
	IssueCommand(*Command);
}

void FGitUnrealProvider::OnBackgroundRefreshDone(bool bReachedServer)
{
	// Offline, or a sign-in is needed: try less and less often.
	BackgroundRefreshBackoff = bReachedServer ? 0.0 : FMath::Min(2.0 * FMath::Max(GetBackgroundRefreshSeconds(), BackgroundRefreshBackoff), GitUnrealProviderPrivate::MaxRefreshSeconds);
	LastBackgroundRefresh = FPlatformTime::Seconds();
}

ECommandResult::Type FGitUnrealProvider::IssueCommand(FGitUnrealCommand& Command)
{
	FQueuedThreadPool* Pool = Command.Worker->IsReadOnly() ? ReadPool : WritePool;
	CommandQueue.Add(&Command);
	Pool->AddQueuedWork(&Command);
	return ECommandResult::Succeeded;
}

ECommandResult::Type FGitUnrealProvider::ExecuteSynchronousCommand(FGitUnrealCommand& Command, const FText& Task)
{
	ECommandResult::Type Result = ECommandResult::Failed;
	{
		FScopedSourceControlProgress Progress(Task);
		++SynchronousDepth;
		IssueCommand(Command);
		while (!Command.bExecuteProcessed)
		{
			Tick();
			Progress.Tick();
			FPlatformProcess::Sleep(0.01f);
		}
		Tick(); // applies this command's results
		--SynchronousDepth;
		Result = Command.bCommandSuccessful ? ECommandResult::Succeeded : ECommandResult::Failed;
	}
	CommandQueue.Remove(&Command);
	delete &Command;
	return Result;
}

void FGitUnrealProvider::Tick()
{
	ProcessGameThreadWork(SynchronousDepth == 0);

	bool bStatesChanged = false;
	for (int32 Index = 0; Index < CommandQueue.Num(); ++Index)
	{
		FGitUnrealCommand& Command = *CommandQueue[Index];
		if (!Command.bExecuteProcessed)
		{
			continue;
		}
		CommandQueue.RemoveAt(Index);
		--Index;

		bStatesChanged |= Command.Worker->UpdateStates();
		bStatesChanged |= UpdateChangelistContents(); // before the completion delegate, which may look at it

		FMessageLog Log("SourceControl");
		for (const FString& Message : Command.ErrorMessages)
		{
			Log.Error(FText::FromString(Message));
		}
		for (const FString& Message : Command.InfoMessages)
		{
			Log.Info(FText::FromString(Message));
		}
		if (!Command.bCommandSuccessful)
		{
			TArray<FText> Reasons;
			for (const FString& Message : Command.ErrorMessages)
			{
				Reasons.Add(FText::FromString(Message));
			}
			NotifyIfCheckOutFailed(Command.Operation, Reasons);
		}
		if (Command.bMergedOnServer)
		{
			OfferSyncLater();
		}
		Command.ReturnResults();
		if (Command.bAutoDelete)
		{
			delete &Command;
		}
	}
	bStatesChanged |= UpdateChangelistContents(); // what had to wait for a dialog or synchronous operation
	if (bStatesChanged)
	{
		OnSourceControlStateChanged.Broadcast();
	}
	StartBackgroundRefreshIfDue();
}

bool FGitUnrealProvider::ApplyStates(const TArray<FGitUnrealFileData>& States, const FGitUnrealSummary& Summary)
{
	if (Summary.bValid)
	{
		LastSummary = Summary;
	}
	const FDateTime Now = FDateTime::Now();
	for (const FGitUnrealFileData& Data : States)
	{
		const TSharedRef<FGitUnrealState, ESPMode::ThreadSafe> State = GetStateInternal(Data.Filename);
		TArray<FGitUnrealRevisionRef> KeptHistory;
		if (!Data.bHasHistory && State->Data.bHasHistory)
		{
			KeptHistory = State->Data.History; // a status update without history keeps what an earlier one fetched
		}
		State->Data = Data;
		if (KeptHistory.Num() > 0)
		{
			State->Data.History = MoveTemp(KeptHistory);
			State->Data.bHasHistory = true;
		}
		State->TimeStamp = Now;
	}
	const bool bChanged = States.Num() > 0 || Summary.bValid;
	bChangelistOutdated |= bChanged;
	return bChanged;
}

// ---------------------------------------------------------------------------------------------------------
// The default changelist

bool FGitUnrealProvider::IsKnownChangelist(const FSourceControlChangelistPtr& InChangelist) const
{
	return InChangelist == ChangelistState->Changelist;
}

bool FGitUnrealProvider::UpdateChangelistContents()
{
	if (!bChangelistOutdated || SynchronousDepth > 0
		|| (FSlateApplication::IsInitialized() && FSlateApplication::Get().GetActiveModalWindow().IsValid()))
	{
		return false;
	}
	TArray<FSourceControlStateRef> Files;
	for (const TPair<FString, TSharedRef<FGitUnrealState, ESPMode::ThreadSafe>>& Pair : StateCache)
	{
		if (Pair.Value->Data.BelongsInChangelist())
		{
			Files.Add(Pair.Value);
		}
	}
	Files.Sort([](const FSourceControlStateRef& A, const FSourceControlStateRef& B) { return A->GetFilename() < B->GetFilename(); });
	const bool bChanged = Files != ChangelistState->Files;
	ChangelistState->Files = MoveTemp(Files);
	ChangelistState->TimeStamp = FDateTime::Now();
	bChangelistOutdated = false;
	bChangelistKnown = LastSummary.bValid;
	return bChanged;
}

bool FGitUnrealProvider::ForceUpdateChangelist()
{
	const TSharedRef<FUpdatePendingChangelistsStatus, ESPMode::ThreadSafe> Update = ISourceControlOperation::Create<FUpdatePendingChangelistsStatus>();
	Update->SetUpdateAllChangelists(true);
	const bool bOk = Execute(Update, nullptr, TArray<FString>(), EConcurrency::Synchronous) == ECommandResult::Succeeded;
	if (UpdateChangelistContents())
	{
		OnSourceControlStateChanged.Broadcast();
	}
	return bOk;
}

TArray<FSourceControlChangelistRef> FGitUnrealProvider::GetChangelists(EStateCacheUsage::Type InStateCacheUsage)
{
	if (!IsEnabled())
	{
		return {};
	}
	if (InStateCacheUsage == EStateCacheUsage::ForceUpdate)
	{
		ForceUpdateChangelist(); // a failure is in the message log
	}
	return { ChangelistState->Changelist };
}

ECommandResult::Type FGitUnrealProvider::GetState(const TArray<FSourceControlChangelistRef>& InChangelists, TArray<FSourceControlChangelistStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage)
{
	if (!IsEnabled())
	{
		return ECommandResult::Failed;
	}
	for (const FSourceControlChangelistRef& Changelist : InChangelists)
	{
		if (!IsKnownChangelist(Changelist))
		{
			return ECommandResult::Failed;
		}
	}
	if (InStateCacheUsage == EStateCacheUsage::ForceUpdate && InChangelists.Num() > 0 && !ForceUpdateChangelist())
	{
		return ECommandResult::Failed;
	}
	for (int32 Index = 0; Index < InChangelists.Num(); ++Index)
	{
		OutState.Add(ChangelistState);
	}
	return ECommandResult::Succeeded;
}

bool FGitUnrealProvider::ResolveChangelist(const FSourceControlOperationRef& InOperation, const FSourceControlChangelistPtr& InChangelist, TArray<FString>& InOutFiles, FText& OutError) const
{
	const FName Name = InOperation->GetName();
	const FText UnknownChangelist = FText::Format(LOCTEXT("UnknownChangelist", "'{0}' was refused: Git-Unreal doesn't know the changelist it was given. Nothing was done."), FText::FromName(Name));
	if (Name == "UpdateChangelistsStatus")
	{
		const TSharedRef<FUpdatePendingChangelistsStatus> Update = StaticCastSharedRef<FUpdatePendingChangelistsStatus>(InOperation);
		bool bKnown = Update->ShouldUpdateAllChangelists() || Update->GetChangelistsToUpdate().Num() > 0;
		for (const FSourceControlChangelistRef& Changelist : Update->GetChangelistsToUpdate())
		{
			bKnown &= IsKnownChangelist(Changelist);
		}
		if (!bKnown)
		{
			OutError = UnknownChangelist;
			return false;
		}
	}
	if (!InChangelist.IsValid())
	{
		return true;
	}
	if (!IsKnownChangelist(InChangelist))
	{
		OutError = UnknownChangelist;
		return false;
	}
	if (InOutFiles.Num() > 0 || Name == "Connect" || Name == "UpdateStatus" || Name == "UpdateChangelistsStatus")
	{
		return true; // the files say what to do; the changelist is where they are anyway
	}
	if (Name != "CheckIn" && Name != "Revert" && Name != "RevertUnchanged")
	{
		OutError = FText::Format(LOCTEXT("ChangelistNeedsFiles", "'{0}' was refused: it needs a list of files, not only a changelist. Nothing was done."), FText::FromName(Name));
		return false;
	}
	if (!bChangelistKnown)
	{
		OutError = FText::Format(LOCTEXT("ChangelistNotRead", "'{0}' was refused: the changelist's files haven't been read yet. Refresh and try again."), FText::FromName(Name));
		return false;
	}
	if (ChangelistState->Files.Num() == 0)
	{
		OutError = FText::Format(LOCTEXT("ChangelistEmpty", "'{0}' was refused: the changelist is empty."), FText::FromName(Name));
		return false;
	}
	for (const FSourceControlStateRef& State : ChangelistState->Files)
	{
		InOutFiles.Add(State->GetFilename());
	}
	return true;
}

void FGitUnrealProvider::SetConnection(const FGitUnrealConnectionPtr& InConnection)
{
	if (InConnection.IsValid())
	{
		Connection = InConnection;
		ConnectionError.Reset();
	}
}

// ---------------------------------------------------------------------------------------------------------
// Game-thread work requested by workers

bool FGitUnrealProvider::RunOnGameThreadAndWait(TFunction<void()> Work, double TimeoutSeconds)
{
	if (IsInGameThread())
	{
		Work();
		return true;
	}
	const TSharedPtr<FEvent, ESPMode::ThreadSafe> Done = MakeShareable(FPlatformProcess::GetSynchEventFromPool(true), [](FEvent* Event) { FPlatformProcess::ReturnSynchEventToPool(Event); });
	TSharedRef<std::atomic<bool>, ESPMode::ThreadSafe> bRan = MakeShared<std::atomic<bool>, ESPMode::ThreadSafe>(false);
	{
		FScopeLock Lock(&GameThreadWorkMutex);
		if (bClosing)
		{
			return false;
		}
		FGameThreadWork Item;
		Item.Work = [Work = MoveTemp(Work), bRan]() { Work(); *bRan = true; };
		Item.Done = Done;
		GameThreadWork.Add(MoveTemp(Item));
	}
	const double Start = FPlatformTime::Seconds();
	while (!Done->Wait(FTimespan::FromMilliseconds(100)))
	{
		if (bClosing || FPlatformTime::Seconds() - Start > TimeoutSeconds)
		{
			// Take the work back before giving up: it may refer to the caller's locals. If it's no longer queued,
			// the game thread is running it, so wait for it to finish.
			FScopeLock Lock(&GameThreadWorkMutex);
			if (GameThreadWork.RemoveAll([&Done](const FGameThreadWork& Item) { return Item.Done == Done; }) > 0)
			{
				return false;
			}
		}
	}
	return *bRan;
}

void FGitUnrealProvider::RunOnGameThreadLater(TFunction<void()> Work)
{
	FScopeLock Lock(&GameThreadWorkMutex);
	if (!bClosing)
	{
		FGameThreadWork Item;
		Item.Work = MoveTemp(Work);
		Item.bLater = true;
		GameThreadWork.Add(MoveTemp(Item));
	}
}

void FGitUnrealProvider::ProcessGameThreadWork(bool bIncludeLater)
{
	int32 MaxItems = 0; // work queued while this runs waits for the next call
	{
		FScopeLock Lock(&GameThreadWorkMutex);
		MaxItems = GameThreadWork.Num();
	}
	for (int32 Count = 0; Count < MaxItems; ++Count)
	{
		// One at a time: an item leaves the queue only when it's about to run (see RunOnGameThreadAndWait).
		FGameThreadWork Item;
		{
			FScopeLock Lock(&GameThreadWorkMutex);
			const int32 Index = GameThreadWork.IndexOfByPredicate([bIncludeLater](const FGameThreadWork& Queued) { return !Queued.bLater || bIncludeLater; });
			if (Index == INDEX_NONE)
			{
				return;
			}
			Item = MoveTemp(GameThreadWork[Index]);
			GameThreadWork.RemoveAt(Index);
		}
		Item.Work();
		if (Item.Done.IsValid())
		{
			Item.Done->Trigger();
		}
	}
}

// ---------------------------------------------------------------------------------------------------------
// Sync hooks: loaded assets about to be overwritten

namespace GitUnrealProviderPrivate
{
	bool ProviderIsExternalPackage(const FString& PackageName)
	{
		return PackageName.Contains(FPackagePath::GetExternalActorsFolderName()) || PackageName.Contains(FPackagePath::GetExternalObjectsFolderName());
	}

	/**
	 * Blueprints and user-defined structs and enums. Reloading one replaces a type that other loaded assets are
	 * built on, and recompiles them; the engine can crash doing that. Level Blueprints don't count: a map is
	 * reloaded by closing and opening it.
	 */
	bool ProviderDefinesTypes(UPackage* Package)
	{
		if (UWorld::FindWorldInPackage(Package))
		{
			return false;
		}
		bool bFound = false;
		ForEachObjectWithPackage(Package, [&bFound](UObject* Object)
		{
			bFound = Object->IsA<UBlueprint>() || Object->IsA<UUserDefinedStruct>() || Object->IsA<UUserDefinedEnum>();
			return !bFound;
		});
		return bFound;
	}

	/**
	 * The levels of the open map: its own, sublevels and level instances. Their files are only reloaded together,
	 * by closing and opening the map. A level instance is loaded under a generated name (/Temp/..., and its
	 * actors too), so levels are known by the file they were loaded from.
	 */
	struct FProviderOpenLevels
	{
		explicit FProviderOpenLevels(const UWorld* World)
		{
			TSet<const ULevel*> Levels;
			if (World)
			{
				Levels.Append(World->GetLevels());
				for (const ULevelStreaming* Streaming : World->GetStreamingLevels())
				{
					Levels.Add(Streaming ? Streaming->GetLoadedLevel() : nullptr);
				}
			}
			for (const ULevel* Level : Levels)
			{
				if (!Level)
				{
					continue;
				}
				const UPackage* Package = Level->GetPackage();
				const FString LoadedFrom = Package->GetLoadedPath().GetPackageName();
				const FString Name = LoadedFrom.IsEmpty() ? Package->GetName() : LoadedFrom;
				Maps.Add({ Name, ULevel::GetExternalActorsPath(Name) + TEXT("/"), FExternalPackageHelper::GetExternalObjectsPath(Name) + TEXT("/") });
				bUnsaved |= Package->IsDirty();
				for (const UPackage* External : Level->GetLoadedExternalObjectPackages())
				{
					bUnsaved |= External && External->IsDirty();
				}
			}
		}

		/** The map file of the level this package is, or belongs to as a separately saved actor or object. Null if none. */
		const FString* Find(const FString& PackageName) const
		{
			const FMap* Map = Maps.FindByPredicate([&PackageName](const FMap& Item)
			{
				return PackageName == Item.Name || PackageName.StartsWith(Item.Actors) || PackageName.StartsWith(Item.Objects);
			});
			return Map ? &Map->Name : nullptr;
		}

		/** Any of the levels, or of their separately saved actors, has unsaved changes. */
		bool bUnsaved = false;

	private:
		struct FMap
		{
			FString Name, Actors, Objects;
		};
		TArray<FMap> Maps;
	};
}

bool FGitUnrealProvider::BeforeIncomingUpdate(const TArray<FString>& IncomingRelative, TArray<FString>& OutInUse, FString& OutError)
{
	// Whatever is still here belongs to a sync that failed after this step: nothing was replaced, so nothing to reload.
	bRestartAfterSync = false;
	PackagesToReload.Reset();
	const FGitUnrealConnectionPtr Current = Connection;
	if (!Current.IsValid() || IncomingRelative.Num() == 0)
	{
		return true;
	}
	TArray<FString> Absolute;
	for (const FString& Relative : IncomingRelative)
	{
		Absolute.Add(GitUnrealUe::ToUe(Current->Repository->ToAbsolutePath(GitUnrealUe::ToStd(Relative))));
	}
	TArray<FString> InUseAbsolute;
	bool bConfirmed = true;
	const bool bRan = RunOnGameThreadAndWait([this, &Absolute, &InUseAbsolute, &bConfirmed, &OutError]()
	{
		using namespace GitUnrealProviderPrivate;

		// Actors saved as separate files can't be reloaded on their own: the open map is reloaded instead.
		UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
		const FProviderOpenLevels OpenLevels(World);
		bool bReloadWorld = false;
		bool bMapUnsaved = false;
		TSet<FString> UpdatedMaps;

		// Loaded packages keep their file open for lazy loading, and Windows won't let git replace an open
		// file. Unsaved ones must not be overwritten at all. Clean ones are fully loaded, released, and
		// reloaded after the sync.
		TArray<UObject*> ToReset;
		TArray<FString> TypePackages;
		for (const FString& File : Absolute)
		{
			FString PackageName;
			if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
			{
				continue;
			}
			UPackage* Package = FindPackage(nullptr, *PackageName);
			if (Package && Package->IsDirty())
			{
				InUseAbsolute.Add(File); // before the map's own check, so that the file in conflict is named
				continue;
			}
			if (const FString* Map = OpenLevels.Find(PackageName))
			{
				bReloadWorld = true;
				UpdatedMaps.Add(*Map);
				if (OpenLevels.bUnsaved)
				{
					bMapUnsaved = true; // reloading the map would lose its unsaved changes
					continue;
				}
			}
			if (!Package)
			{
				continue;
			}
			if (!Package->IsFullyLoaded())
			{
				Package->FullyLoad();
			}
			ToReset.Add(Package);
			if (ProviderDefinesTypes(Package))
			{
				TypePackages.Add(PackageName);
			}
		}
		if (InUseAbsolute.Num() > 0)
		{
			return; // the sync will be refused; leave everything loaded as it is
		}
		if (bMapUnsaved)
		{
			// The unsaved changes are elsewhere in the map, not in the incoming files. Naming those wouldn't say what to save, so say it.
			const FText Reason = LOCTEXT("SyncMapUnsaved", "The open map has unsaved changes, and this sync needs to reload it. Save or discard them, then sync again. Nothing was changed.");
			OutError = Reason.ToString();
			NotifyLater(Reason); // the editor only says that the sync failed
			bConfirmed = false;
			return;
		}
		if ((TypePackages.Num() > 0 || bReloadWorld) && IsPlaying())
		{
			// The menu entry is disabled then, but the Content Browser's Sync isn't.
			const FText Reason = TypePackages.Num() > 0
				? LOCTEXT("SyncDuringPlayRestart", "A play session is in progress, and this sync needs an editor restart. Stop playing, then sync again. Nothing was changed.")
				: LOCTEXT("SyncDuringPlayReload", "A play session is in progress, and this sync needs to reload the open map. Stop playing, then sync again. Nothing was changed.");
			OutError = Reason.ToString();
			NotifyLater(Reason); // the editor only says that the sync failed
			bConfirmed = false;
			return;
		}
		if ((TypePackages.Num() > 0 || bReloadWorld) && IsEditorBuildRunning())
		{
			const FText Reason = TypePackages.Num() > 0
				? LOCTEXT("SyncDuringBuildRestart", "A lighting or other build is running, and this sync needs an editor restart. Wait for the build or cancel it, then sync again. Nothing was changed.")
				: LOCTEXT("SyncDuringBuildReload", "A lighting or other build is running, and this sync needs to reload the open map. Wait for the build or cancel it, then sync again. Nothing was changed.");
			OutError = Reason.ToString();
			NotifyLater(Reason); // the editor only says that the sync failed
			bConfirmed = false;
			return;
		}
		if (TypePackages.Num() > 0)
		{
			bConfirmed = ConfirmRestart(TypePackages, OutError);
			if (!bConfirmed)
			{
				return;
			}
			bRestartAfterSync = true;
		}
		if (bReloadWorld)
		{
			ToReset.AddUnique(World->GetPackage());
		}
		// While anything is loading, ResetLoaders first loads the package's file again. For a level instance that
		// makes a second copy, under the file's own name, which would keep the file open.
		FlushAsyncLoading();
		for (UObject* Package : ToReset)
		{
			ResetLoaders(Package);
			PackagesToReload.Emplace(CastChecked<UPackage>(Package), Package->GetFName());
		}

		// Level instances hold their files open under other names. They come back with the map.
		for (const FString& Map : UpdatedMaps)
		{
			ULevelInstanceSubsystem::ResetLoadersForWorldAsset(Map);
		}
	});
	if (!bRan)
	{
		OutError = TEXT("the editor did not respond while preparing the sync; nothing was changed");
		return false;
	}
	for (const FString& File : InUseAbsolute)
	{
		OutInUse.Add(GitUnrealUe::ToUe(Current->Repository->ToRelativePath(GitUnrealUe::ToStd(File))));
	}
	return bConfirmed;
}

bool FGitUnrealProvider::ConfirmRestart(const TArray<FString>& TypePackages, FString& OutError) const
{
	constexpr int32 MaxNames = 10;
	TArray<FString> Shown = TypePackages;
	Shown.SetNum(FMath::Min(Shown.Num(), MaxNames));
	const FString More = TypePackages.Num() > MaxNames ? FString::Printf(TEXT(" and %d more"), TypePackages.Num() - MaxNames) : FString();
	if (ConfirmRestartOverride)
	{
		OutError = TEXT("cancelled; nothing was changed");
		return ConfirmRestartOverride(TypePackages);
	}
	if (FApp::IsUnattended() || IsRunningCommandlet() || !FSlateApplication::IsInitialized())
	{
		OutError = FString::Printf(TEXT("these Blueprints are loaded and have newer versions, which needs an editor restart; nothing was changed: %s%s"), *FString::Join(Shown, TEXT(", ")), *More);
		return false;
	}
	const TSharedRef<SMessageDialog> Dialog = SNew(SMessageDialog)
		.Title(LOCTEXT("SyncRestartTitle", "Sync and Restart Editor"))
		.Message(FText::Format(LOCTEXT("SyncRestartMessage", "The server has newer versions of Blueprints that are loaded:\n\n{0}{1}\n\nReplacing loaded Blueprints can crash the editor, so it has to restart after this sync. You will be asked to save any unsaved changes first."),
			FText::FromString(FString::Join(Shown, TEXT("\n"))), FText::FromString(More)))
		.Buttons({
			SMessageDialog::FButton(LOCTEXT("SyncRestartConfirm", "Sync and Restart Editor")).SetPrimary(true),
			SMessageDialog::FButton(LOCTEXT("SyncRestartCancel", "Cancel")) });
	OutError = TEXT("cancelled; nothing was changed");
	return Dialog->ShowModal() == 0; // closing the window counts as Cancel
}

void FGitUnrealProvider::RestartAfterSync(const FReleasedPackages& Released)
{
	bool bMissingContent = false;
	for (const TPair<TWeakObjectPtr<UPackage>, FName>& Entry : Released)
	{
		UPackage* Package = Entry.Key.Get();
		FString Filename;
		if (!Package || !FPackageName::TryConvertLongPackageNameToFilename(Entry.Value.ToString(), Filename, UWorld::FindWorldInPackage(Package) ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension()))
		{
			continue;
		}
		Filename = FPaths::ConvertRelativePathToFull(Filename);
		StaleFiles.Add(Filename);
		const std::string Relative = Connection.IsValid() ? Connection->Repository->ToRelativePath(GitUnrealUe::ToStd(Filename)) : std::string();
		bMissingContent |= !Relative.empty() && Connection->Workflow->IsLfsPointerFile(Relative);
	}
	if (bMissingContent)
	{
		FMessageLog("SourceControl").Warning(LOCTEXT("NotRestarted", "The editor wasn't restarted, because the content of some synced assets hasn't been downloaded. Run git lfs pull, then restart the editor. Until then it shows the old versions."));
		return;
	}
	const bool bPlaying = IsPlaying();
	if (bPlaying || IsEditorBuildRunning())
	{
		// Started since the sync began. A restart would end the play session. During a build the editor would refuse
		// to restart, without mentioning the sync.
		const FText Message = bPlaying
			? LOCTEXT("NotRestartedPlaying", "The sync is done, but the editor couldn't restart because a play session is in progress. Restart it when you're done playing. Until then it shows the old versions of the synced Blueprints, and they can't be checked out.")
			: LOCTEXT("NotRestartedBuild", "The sync is done, but the editor couldn't restart because a lighting or other build is running. Restart it when the build is finished. Until then it shows the old versions of the synced Blueprints, and they can't be checked out.");
		FMessageLog("SourceControl").Warning(Message); // the notification fades
		NotifyLater(Message);
		return;
	}
	if (RestartOverride)
	{
		RestartOverride();
		return;
	}
	FMessageLog("SourceControl").Info(LOCTEXT("Restarting", "Restarting the editor to load the synced Blueprints."));
	FUnrealEdMisc::Get().RestartEditor(/*bWarn*/ false); // offers to save first; cancelling that keeps the editor open
}

bool FGitUnrealProvider::CheckNotStale(const FSourceControlOperationRef& InOperation, const TArray<FString>& InFiles, FText& OutError) const
{
	const FName Name = InOperation->GetName();
	if (StaleFiles.Num() == 0 || (Name != "CheckOut" && Name != "CheckIn" && Name != "MarkForAdd"))
	{
		return true;
	}
	for (const FString& File : InFiles)
	{
		if (StaleFiles.Contains(FPaths::ConvertRelativePathToFull(File)))
		{
			OutError = FText::Format(LOCTEXT("StaleFile", "Restart the editor first: a sync brought a newer version of {0}, but the editor still has the old one loaded. Saving it would undo the newer version. Nothing was done."), FText::FromString(File));
			return false;
		}
	}
	return true;
}

void FGitUnrealProvider::AfterIncomingUpdate(const TArray<FString>& UpdatedRelative)
{
	// Reload on a later frame, outside the editor's own sync flow, which is still running. The next sync may start
	// before that, so this one takes its list along.
	RunOnGameThreadLater([this, UpdatedRelative, Released = MoveTemp(PackagesToReload), bRestart = bRestartAfterSync]()
	{
		using namespace GitUnrealProviderPrivate;
		if (bRestart)
		{
			RestartAfterSync(Released);
			return;
		}
		UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
		UPackage* WorldPackage = World ? World->GetPackage() : nullptr;
		const bool bReloadWorld = WorldPackage && Released.ContainsByPredicate([WorldPackage](const TPair<TWeakObjectPtr<UPackage>, FName>& Entry) { return Entry.Key.Get() == WorldPackage; });

		// The map finds its actors through the asset registry, which hasn't noticed files the sync added or deleted.
		const FProviderOpenLevels OpenLevels(bReloadWorld ? World : nullptr);
		TArray<FString> ExternalFiles;
		TArray<FString> LevelFiles; // of the open map's levels, their actors included
		bool bMissingMapContent = false;
		bool bKeepMap = false;
		if (bReloadWorld && Connection.IsValid())
		{
			for (const FString& Relative : UpdatedRelative)
			{
				const FString File = GitUnrealUe::ToUe(Connection->Repository->ToAbsolutePath(GitUnrealUe::ToStd(Relative)));
				FString PackageName;
				if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
				{
					continue;
				}
				const FString FullPath = FPaths::ConvertRelativePathToFull(File);
				const bool bMissing = Connection->Workflow->IsLfsPointerFile(GitUnrealUe::ToStd(Relative));
				if (OpenLevels.Find(PackageName))
				{
					LevelFiles.Add(FullPath);
					bMissingMapContent |= bMissing;
				}
				if (ProviderIsExternalPackage(PackageName) && !bMissing)
				{
					ExternalFiles.Add(FullPath);
				}
			}
			const bool bPlaying = IsPlaying();
			if (!bMissingMapContent && (bPlaying || IsEditorBuildRunning()))
			{
				// Started since the sync began. The editor can't close the map during a build, and closing it would end a play session.
				bKeepMap = true;
				StaleFiles.Append(LevelFiles);
				const FText Message = bPlaying
					? LOCTEXT("MapNotReloadedPlaying", "The sync is done, but the open map couldn't be reloaded because a play session is in progress. Restart the editor when you're done playing. Until then the map shows the old version, and the synced files can't be checked out.")
					: LOCTEXT("MapNotReloadedBuild", "The sync is done, but the open map couldn't be reloaded because a lighting or other build is running. Restart the editor when the build is finished. Until then the map shows the old version, and the synced files can't be checked out.");
				FMessageLog("SourceControl").Warning(Message); // the notification fades
				NotifyLater(Message);
			}
			else if (bMissingMapContent)
			{
				bKeepMap = true;
				// Reloading now would drop those actors from the map, or fail to load the map at all.
				StaleFiles.Append(LevelFiles);
				FMessageLog("SourceControl").Warning(LOCTEXT("MapNotReloaded", "The open map still shows the version from before the sync, because the content of the map or some of its actors hasn't been downloaded. Run git lfs pull, then restart the editor."));
			}
			else if (ExternalFiles.Num() > 0)
			{
				IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
				AssetRegistry.ScanModifiedAssetFiles(ExternalFiles);
				for (const FString& File : ExternalFiles)
				{
					// The scan keeps deleted actors that are still loaded, and the engine crashes loading a map
					// with an actor that is listed but has no file.
					FString PackageName;
					UPackage* Package = !FPaths::FileExists(File) && FPackageName::TryConvertFilenameToLongPackageName(File, PackageName) ? FindPackage(nullptr, *PackageName) : nullptr;
					if (Package)
					{
						AssetRegistry.PackageDeleted(Package);
					}
				}
			}
		}

		TArray<UPackage*> ToReload;
		TArray<TWeakObjectPtr<UPackage>> ToUnload; // weak: reloading collects garbage
		for (const TPair<TWeakObjectPtr<UPackage>, FName>& Entry : Released)
		{
			UPackage* Package = Entry.Key.Get();
			if (!Package || Package->GetFName() != Entry.Value)
			{
				continue; // gone, or already reloaded by the editor (old packages are renamed when replaced)
			}
			if (bReloadWorld && (Package == WorldPackage ? bKeepMap : ProviderIsExternalPackage(Package->GetName()) || OpenLevels.Find(Package->GetName())))
			{
				continue; // comes and goes with the map
			}
			FString Filename;
			if (FPackageName::DoesPackageExist(Package->GetName(), &Filename))
			{
				// Without its LFS content the file is a small text file, which must not be loaded as an asset.
				Filename = FPaths::ConvertRelativePathToFull(Filename);
				const std::string Relative = Connection.IsValid() ? Connection->Repository->ToRelativePath(GitUnrealUe::ToStd(Filename)) : std::string();
				if (!Relative.empty() && Connection->Workflow->IsLfsPointerFile(Relative))
				{
					StaleFiles.Add(Filename);
					FMessageLog("SourceControl").Warning(FText::Format(LOCTEXT("NotReloaded", "{0} still shows the version from before the sync, because the new one hasn't been downloaded. Run git lfs pull, then restart the editor before changing this asset."), FText::FromName(Entry.Value)));
					continue;
				}
				ToReload.Add(Package);
			}
			else
			{
				ToUnload.Add(Package);
			}
		}
		if (ToReload.Num() > 0)
		{
			UPackageTools::ReloadPackages(ToReload);
		}
		TArray<UPackage*> StillLoaded;
		for (const TWeakObjectPtr<UPackage>& Package : ToUnload)
		{
			if (Package.IsValid())
			{
				StillLoaded.Add(Package.Get());
			}
		}
		if (StillLoaded.Num() > 0)
		{
			UPackageTools::UnloadPackages(StillLoaded);
		}
	});
}

#if SOURCE_CONTROL_WITH_SLATE
TSharedRef<SWidget> FGitUnrealProvider::MakeSettingsWidget() const
{
	// Rows laid out like the login window's own Provider row: right-aligned label, then the value.
	const TSharedRef<SVerticalBox> Rows = SNew(SVerticalBox);
	auto AddRow = [this, &Rows](const FText& Label, TFunction<FText()> GetValue)
	{
		auto GetText = [this, GetValue]() { return Connection.IsValid() ? GetValue() : FText::GetEmpty(); };
		Rows->AddSlot()
		.AutoHeight()
		.Padding(FMargin(0.0f, 4.0f))
		[
			SNew(SHorizontalBox)
			.Visibility_Lambda([this]() { return Connection.IsValid() ? EVisibility::Visible : EVisibility::Collapsed; })
			+ SHorizontalBox::Slot()
			.FillWidth(1.0f)
			.HAlign(HAlign_Right)
			.VAlign(VAlign_Center)
			.Padding(FMargin(0.0f, 0.0f, 16.0f, 0.0f))
			[
				SNew(STextBlock).Text(Label)
			]
			+ SHorizontalBox::Slot()
			.FillWidth(2.0f)
			.VAlign(VAlign_Center)
			[
				SNew(STextBlock)
				.Text_Lambda(GetText)
				.ToolTipText_Lambda(GetText) // a long URL may be cut off
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
			]
		];
	};
	AddRow(LOCTEXT("RepositoryLabel", "Repository"), [this]() { return FText::FromString(GitUnrealUe::ToUe(Connection->Repository->GetRoot())); });
	AddRow(LOCTEXT("BranchLabel", "Branch"), [this]() { return FText::FromString(GitUnrealUe::ToUe(Connection->Repository->GetBranch())); });
	AddRow(LOCTEXT("RemoteLabel", "Remote"), [this]() { return FText::FromString(Connection->RemoteUrl); });
	AddRow(LOCTEXT("UserLabel", "User Name"), [this]() { return FText::FromString(Connection->UserName); });
	AddRow(LOCTEXT("GitLabel", "Git"), [this]() { return FText::FromString(GitUnrealUe::ToUe(Connection->GitVersion.ToString())); });
	AddRow(LOCTEXT("GitLfsLabel", "Git LFS"), [this]() { return FText::FromString(GitUnrealUe::ToUe(Connection->LfsVersion.ToString())); });
	AddRow(LOCTEXT("LockingLabel", "Locking"), [this]() { return GetLockingText(); });

	// Not connected: only the reason.
	Rows->AddSlot()
	.AutoHeight()
	[
		SNew(STextBlock)
		.AutoWrapText(true)
		.Text_Lambda([this]() { return FText::FromString(ConnectionError); })
		.Visibility_Lambda([this]() { return Connection.IsValid() ? EVisibility::Collapsed : EVisibility::Visible; })
	];
	return Rows;
}
#endif

#undef LOCTEXT_NAMESPACE
