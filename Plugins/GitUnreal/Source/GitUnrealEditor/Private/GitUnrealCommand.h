#pragma once

#include "CoreMinimal.h"
#include "GitUnrealEditorTypes.h"
#include "ISourceControlOperation.h"
#include "ISourceControlProvider.h"
#include "Misc/IQueuedWork.h"

class FGitUnrealCommand;

/**
 * One operation (Connect, UpdateStatus, CheckOut, ...). Execute runs on a worker thread and only touches the
 * command and its own members. UpdateStates runs on the game thread afterwards and applies the results.
 */
class IGitUnrealWorker
{
public:
	virtual ~IGitUnrealWorker() = default;
	virtual FName GetName() const = 0;
	virtual bool Execute(FGitUnrealCommand& Command) = 0;
	/** Game thread. Returns true if any state changed (the provider then notifies the editor). */
	virtual bool UpdateStates() const = 0;
	/** Operations that only read run on their own thread, so a long push never holds up status updates. */
	virtual bool IsReadOnly() const { return false; }
};

using FGitUnrealWorkerRef = TSharedRef<IGitUnrealWorker, ESPMode::ThreadSafe>;

class FGitUnrealCommand : public IQueuedWork
{
public:
	FGitUnrealCommand(const FSourceControlOperationRef& InOperation, const FGitUnrealWorkerRef& InWorker);

	/** IQueuedWork */
	virtual void DoThreadedWork() override;
	virtual void Abandon() override;

	/** Game thread: copies messages into the operation and runs the completion delegate. */
	ECommandResult::Type ReturnResults();

	FSourceControlOperationRef Operation;
	FGitUnrealWorkerRef Worker;
	FSourceControlOperationComplete OperationCompleteDelegate;

	/** Absolute file paths the operation applies to. */
	TArray<FString> Files;
	/** Files the cache last saw as changed or locked (for UpdateStatus). Filled on the game thread. */
	TArray<FString> PreviouslyInteresting;

	/** The connection as of issuing (null for Connect). */
	FGitUnrealConnectionPtr Connection;

	TArray<FString> InfoMessages;
	TArray<FString> ErrorMessages;

	std::atomic<bool> bExecuteProcessed { false };
	bool bCommandSuccessful = false;
	/** A check-in that succeeded, but was merged on the server because newer commits were there. */
	bool bMergedOnServer = false;
	bool bAutoDelete = true;
};
