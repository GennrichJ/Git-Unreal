#pragma once

#include "CoreMinimal.h"
#include "GitUnrealCommand.h"
#include "GitUnrealEditorTypes.h"
#include "ISourceControlProvider.h"

class FGitUnrealChangelistState;
class FGitUnrealState;
class FQueuedThreadPool;
class SNotificationItem;
class UPackage;

/**
 * The "Git-Unreal" revision control provider: git for files, Git LFS locks for checkout.
 *
 * Threading: every operation becomes a command on one of two worker threads (status reads on one, everything
 * that writes on the other, each in order). File states are computed on the worker and applied to the
 * cache in Tick on the game thread. The cache is only touched on the game thread.
 */
class FGitUnrealProvider : public ISourceControlProvider
{
public:
	FGitUnrealProvider();
	virtual ~FGitUnrealProvider() override;

	/** For tests: open this folder's repository instead of the project's. Call before Init. */
	void SetRepositoryPathOverride(const FString& InPath) { RepositoryPathOverride = InPath; }

	/**
	 * How often to fetch and re-read locks in the background; 0 turns it off. By default UGitUnrealSettings says,
	 * for the project's repository in an interactive editor, and it's off for tests, commandlets and unattended runs.
	 */
	void SetBackgroundRefreshSeconds(double InSeconds) { BackgroundRefreshSeconds = InSeconds; }
	/** What UGitUnrealSettings says now. */
	static double GetBackgroundRefreshSetting();

	// ISourceControlProvider (the base's convenience overloads stay visible)
	using ISourceControlProvider::Init;
	using ISourceControlProvider::Execute;
	using ISourceControlProvider::GetState;
	virtual void Init(bool bForceConnection = true) override;
	virtual void Close() override;
	virtual const FName& GetName() const override;
	virtual FText GetStatusText() const override;
	virtual TMap<EStatus, FString> GetStatus() const override;
	virtual bool IsEnabled() const override;
	virtual bool IsAvailable() const override;
	virtual bool QueryStateBranchConfig(const FString& ConfigSrc, const FString& ConfigDest) override { return false; }
	virtual void RegisterStateBranches(const TArray<FString>& BranchNames, const FString& ContentRoot) override {}
	virtual int32 GetStateBranchIndex(const FString& BranchName) const override { return INDEX_NONE; }
	virtual bool GetStateBranchAtIndex(int32 BranchIndex, FString& OutBranchName) const override { return false; }
	virtual ECommandResult::Type GetState(const TArray<FString>& InFiles, TArray<FSourceControlStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage) override;
	virtual ECommandResult::Type GetState(const TArray<FSourceControlChangelistRef>& InChangelists, TArray<FSourceControlChangelistStateRef>& OutState, EStateCacheUsage::Type InStateCacheUsage) override;
	virtual TArray<FSourceControlStateRef> GetCachedStateByPredicate(TFunctionRef<bool(const FSourceControlStateRef&)> Predicate) const override;
	virtual FDelegateHandle RegisterSourceControlStateChanged_Handle(const FSourceControlStateChanged::FDelegate& SourceControlStateChanged) override;
	virtual void UnregisterSourceControlStateChanged_Handle(FDelegateHandle Handle) override;
	virtual ECommandResult::Type Execute(const FSourceControlOperationRef& InOperation, FSourceControlChangelistPtr InChangelist, const TArray<FString>& InFiles, EConcurrency::Type InConcurrency = EConcurrency::Synchronous, const FSourceControlOperationComplete& InOperationCompleteDelegate = FSourceControlOperationComplete()) override;
	virtual bool CanExecuteOperation(const FSourceControlOperationRef& InOperation) const override;
	virtual bool CanCancelOperation(const FSourceControlOperationRef& InOperation) const override { return false; }
	virtual void CancelOperation(const FSourceControlOperationRef& InOperation) override {}
	virtual TArray<TSharedRef<class ISourceControlLabel>> GetLabels(const FString& InMatchingSpec) const override { return {}; }
	virtual TArray<FSourceControlChangelistRef> GetChangelists(EStateCacheUsage::Type InStateCacheUsage) override;
	virtual bool UsesLocalReadOnlyState() const override { return true; }
	/** The View Changes window ignores providers that say no. GitUnrealMenus restores what saying yes hides. */
	virtual bool UsesChangelists() const override { return true; }
	virtual bool UsesUncontrolledChangelists() const override { return true; }
	virtual bool UsesCheckout() const override { return true; }
	virtual bool UsesFileRevisions() const override { return false; }
	virtual bool UsesSnapshots() const override { return false; }
	virtual bool AllowsDiffAgainstDepot() const override { return true; }
	virtual TOptional<bool> IsAtLatestRevision() const override;
	virtual TOptional<int> GetNumLocalChanges() const override;
	virtual void Tick() override;
#if SOURCE_CONTROL_WITH_SLATE
	virtual TSharedRef<class SWidget> MakeSettingsWidget() const override;
#endif

	// For workers (game thread unless noted)

	/** Applies computed states to the cache. Returns true if anything changed. */
	bool ApplyStates(const TArray<FGitUnrealFileData>& States, const FGitUnrealSummary& Summary);
	void SetConnection(const FGitUnrealConnectionPtr& InConnection);
	void OnBackgroundRefreshDone(bool bReachedServer);

	/**
	 * Opens the repository at the project folder (or the override) and wires up locks and the workflow.
	 * Local only: no network. Any thread.
	 */
	FGitUnrealConnectionPtr CreateConnection(FString& OutError) const;

	/** Worker thread: runs Work on the game thread (inside Tick) and waits. False on timeout or shutdown; Work then never runs. */
	bool RunOnGameThreadAndWait(TFunction<void()> Work, double TimeoutSeconds = 300.0);

	/** Worker thread: runs Work on the game thread at the next Tick outside a synchronous operation. */
	void RunOnGameThreadLater(TFunction<void()> Work);

	/**
	 * Sync hooks (worker thread, or the game thread in tests). Loaded assets among the incoming files are released
	 * before the sync and reloaded after it. Reloading a Blueprint can crash the editor, so when one is among them
	 * the user is asked first, and the editor restarts after the sync instead of reloading anything.
	 */
	bool BeforeIncomingUpdate(const TArray<FString>& IncomingRelative, TArray<FString>& OutInUse, FString& OutError);
	void AfterIncomingUpdate(const TArray<FString>& UpdatedRelative);

	/** For tests: replaces the question (true = sync and restart) and the restart. */
	void SetRestartOverrides(TFunction<bool(const TArray<FString>&)> InConfirm, TFunction<void()> InRestart)
	{
		ConfirmRestartOverride = MoveTemp(InConfirm);
		RestartOverride = MoveTemp(InRestart);
	}

	/** For tests: receives what would be shown as a notification. */
	void SetNotifyOverride(TFunction<void(const FText&)> InNotify) { NotifyOverride = MoveTemp(InNotify); }

	/** For tests: whether a lighting or other editor build is running. */
	void SetBuildRunningOverride(TFunction<bool()> InIsRunning) { BuildRunningOverride = MoveTemp(InIsRunning); }

	/** For tests: whether a play session is in progress. */
	void SetPlayingOverride(TFunction<bool()> InIsPlaying) { PlayingOverride = MoveTemp(InIsPlaying); }

private:
	TSharedRef<FGitUnrealState, ESPMode::ThreadSafe> GetStateInternal(const FString& Filename);
	TSharedPtr<IGitUnrealWorker, ESPMode::ThreadSafe> CreateWorker(const FName& OperationName);
	ECommandResult::Type ExecuteSynchronousCommand(FGitUnrealCommand& Command, const FText& Task);
	ECommandResult::Type IssueCommand(FGitUnrealCommand& Command);
	void ProcessGameThreadWork(bool bIncludeLater);
	/** Whether locking works, and how many locks we hold. */
	FText GetLockingText() const;
	/** Files the cache last saw as changed, locked or out of date, so an update can take them back to clean. */
	TArray<FString> GetInterestingFiles() const;
	/** See SetBackgroundRefreshSeconds. Read each time, so a changed setting applies at once. */
	double GetBackgroundRefreshSeconds() const;
	void StartBackgroundRefreshIfDue();

	bool IsKnownChangelist(const FSourceControlChangelistPtr& InChangelist) const;
	/**
	 * Rebuilds the changelist's contents from the cache, if states changed. Returns true if files entered or
	 * left it. Does nothing while a dialog is open or a synchronous operation runs: the submit dialog lists
	 * the contents, but Execute only gets the changelist afterwards, and must submit what was listed.
	 */
	bool UpdateChangelistContents();
	/** Reads states and rebuilds the changelist (EStateCacheUsage::ForceUpdate). */
	bool ForceUpdateChangelist();
	/**
	 * Checks the changelist an operation came with and, if it came without files, fills in the changelist's.
	 * False, with the reason, if the operation must be refused.
	 */
	bool ResolveChangelist(const FSourceControlOperationRef& InOperation, const FSourceControlChangelistPtr& InChangelist, TArray<FString>& InOutFiles, FText& OutError) const;

	/**
	 * Shows why a checkout failed. The editor's own message only names the assets, and it's modal, so this waits
	 * for the next frame after it. Does nothing for other operations.
	 */
	void NotifyIfCheckOutFailed(const FSourceControlOperationRef& InOperation, const TArray<FText>& Reasons);

	/** Shows an error notification on the next frame. */
	void NotifyLater(const FText& Message);

	/** After a check-in that was merged on the server: says so on the next frame, and offers to sync. */
	void OfferSyncLater();

	/** A lighting or other editor build is running. The editor refuses to restart or change maps during one. */
	bool IsEditorBuildRunning() const;

	/** Playing or simulating in the editor, or about to. A restart or a map change would end the session. */
	bool IsPlaying() const;
	/** Packages a sync released, with the names they had then. */
	using FReleasedPackages = TArray<TPair<TWeakObjectPtr<UPackage>, FName>>;

	/** Asks whether to sync and restart the editor. False, with the reason, if not. Game thread. */
	bool ConfirmRestart(const TArray<FString>& TypePackages, FString& OutError) const;
	/** After a sync that needs a restart: remembers the old versions still loaded, and restarts. Game thread. */
	void RestartAfterSync(const FReleasedPackages& Released);
	/** False, with the reason, if the operation would put an old version, still loaded since a sync, over the new one. */
	bool CheckNotStale(const FSourceControlOperationRef& InOperation, const TArray<FString>& InFiles, FText& OutError) const;

	FString RepositoryPathOverride;
	FGitUnrealConnectionPtr Connection;
	FString ConnectionError;
	FGitUnrealSummary LastSummary;

	TMap<FString, TSharedRef<FGitUnrealState, ESPMode::ThreadSafe>> StateCache;
	FSourceControlStateChanged OnSourceControlStateChanged;

	/** The only changelist. Game thread, like the cache it's built from. */
	TSharedRef<FGitUnrealChangelistState, ESPMode::ThreadSafe> ChangelistState;
	/** States changed since the contents were built. */
	bool bChangelistOutdated = false;
	/** The contents come from a successful status read. */
	bool bChangelistKnown = false;

	TArray<FGitUnrealCommand*> CommandQueue;
	FQueuedThreadPool* ReadPool = nullptr;
	FQueuedThreadPool* WritePool = nullptr;
	int32 SynchronousDepth = 0;

	/** See SetBackgroundRefreshSeconds. Unset: the default. */
	TOptional<double> BackgroundRefreshSeconds;
	/** After failures, the least time between refreshes; 0 after a success. */
	double BackgroundRefreshBackoff = 0.0;
	/** FPlatformTime::Seconds() of Init and of the end of the last refresh (0 = none yet). */
	double InitTime = 0.0;
	double LastBackgroundRefresh = 0.0;

	struct FGameThreadWork
	{
		TFunction<void()> Work;
		TSharedPtr<FEvent, ESPMode::ThreadSafe> Done;
		bool bLater = false;
	};
	FCriticalSection GameThreadWorkMutex;
	TArray<FGameThreadWork> GameThreadWork;
	std::atomic<bool> bClosing { false };

	/** What the running sync released. Filled by BeforeIncomingUpdate; AfterIncomingUpdate takes it, to reload it later. */
	FReleasedPackages PackagesToReload;
	/** The user agreed to a restart after the running sync. Set by BeforeIncomingUpdate, read by AfterIncomingUpdate. */
	bool bRestartAfterSync = false;
	/** Files a sync replaced while the editor kept the old version loaded, until the editor restarts. Game thread. */
	TSet<FString> StaleFiles;
	TFunction<bool(const TArray<FString>&)> ConfirmRestartOverride;
	TFunction<void()> RestartOverride;
	TFunction<void(const FText&)> NotifyOverride;
	TFunction<bool()> BuildRunningOverride;
	TFunction<bool()> PlayingOverride;
	/** The last offer to sync, so that a new one replaces it. */
	TWeakPtr<SNotificationItem> SyncOffer;
};
