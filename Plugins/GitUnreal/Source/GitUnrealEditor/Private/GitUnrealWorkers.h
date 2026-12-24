#pragma once

#include "CoreMinimal.h"
#include "GitUnrealCommand.h"

#include <string>
#include <vector>

class FGitUnrealProvider;
struct FGitWorkflowResult;

/** Shared parts: the provider to report to, and the file states to apply when done. */
class FGitUnrealWorkerBase : public IGitUnrealWorker
{
public:
	explicit FGitUnrealWorkerBase(FGitUnrealProvider& InProvider) : Provider(InProvider) {}
	virtual bool UpdateStates() const override;

protected:
	/** Re-reads states for the command's files (plus everything changed or locked, and with bIncludeIncoming what is newer on the server). */
	bool RefreshStates(FGitUnrealCommand& Command, bool bHistory = false, bool bForceLockRefresh = false, bool bIncludeIncoming = false);
	/** Copies a workflow result's error, blocking files and notes into the command. */
	static void ReportWorkflowResult(FGitUnrealCommand& Command, const FGitWorkflowResult& Result);
	/**
	 * The command's files as repository-relative paths. Fails, with an error message, if any is outside the
	 * repository: leaving it out could report success for a file nothing was done to.
	 */
	static bool ToRelative(FGitUnrealCommand& Command, std::vector<std::string>& OutRelative);

	FGitUnrealProvider& Provider;
	TArray<FGitUnrealFileData> States;
	FGitUnrealSummary Summary;
};

class FGitUnrealConnectWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "Connect"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
	virtual bool UpdateStates() const override;

private:
	FGitUnrealConnectionPtr NewConnection;
};

class FGitUnrealUpdateStatusWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "UpdateStatus"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
	virtual bool IsReadOnly() const override { return true; }
};

/** The View Changes window's refresh. The provider rebuilds the changelist from the states this reads. */
class FGitUnrealUpdateChangelistsWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "UpdateChangelistsStatus"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
	virtual bool IsReadOnly() const override { return true; }
};

/**
 * Started by the provider, not the editor: fetches and re-reads locks, so files teammates changed or locked
 * show up without anyone asking. Never shows errors or sign-in windows. Runs with the writing operations,
 * because two fetches at once can fail on each other's ref locks.
 */
class FGitUnrealBackgroundRefreshWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "BackgroundRefresh"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
	virtual bool UpdateStates() const override;

private:
	bool bReachedServer = false;
};

class FGitUnrealCheckOutWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "CheckOut"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

class FGitUnrealCheckInWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "CheckIn"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

class FGitUnrealMarkForAddWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "MarkForAdd"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

class FGitUnrealDeleteWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "Delete"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

class FGitUnrealRevertWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "Revert"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

/** Releases the locks on files without changes, and leaves every other file alone. */
class FGitUnrealRevertUnchangedWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "RevertUnchanged"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

class FGitUnrealSyncWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "Sync"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};

/**
 * Asked by the editor's Sync Content before it syncs. It reloads the packages named here itself, right after the sync
 * and even if that was refused. Naming none leaves reloading to FGitUnrealProvider::AfterIncomingUpdate. A provider
 * that doesn't support this operation gets every loaded asset reloaded.
 */
class FGitUnrealSyncPreviewWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "SyncPreview"; }
	virtual bool Execute(FGitUnrealCommand& Command) override { return Command.Connection.IsValid(); }
	virtual bool UpdateStates() const override { return false; }
	virtual bool IsReadOnly() const override { return true; }
};

class FGitUnrealResolveWorker : public FGitUnrealWorkerBase
{
public:
	using FGitUnrealWorkerBase::FGitUnrealWorkerBase;
	virtual FName GetName() const override { return "Resolve"; }
	virtual bool Execute(FGitUnrealCommand& Command) override;
};
