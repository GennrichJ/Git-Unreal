#include "GitUnrealCommand.h"

FGitUnrealCommand::FGitUnrealCommand(const FSourceControlOperationRef& InOperation, const FGitUnrealWorkerRef& InWorker)
	: Operation(InOperation)
	, Worker(InWorker)
{
}

void FGitUnrealCommand::DoThreadedWork()
{
	bCommandSuccessful = Worker->Execute(*this);
	bExecuteProcessed = true;
}

void FGitUnrealCommand::Abandon()
{
	ErrorMessages.Add(TEXT("The operation was cancelled because revision control is shutting down."));
	bCommandSuccessful = false;
	bExecuteProcessed = true;
}

ECommandResult::Type FGitUnrealCommand::ReturnResults()
{
	for (const FString& Message : InfoMessages)
	{
		Operation->AddInfoMessge(FText::FromString(Message));
	}
	for (const FString& Message : ErrorMessages)
	{
		Operation->AddErrorMessge(FText::FromString(Message));
	}
	const ECommandResult::Type Result = bCommandSuccessful ? ECommandResult::Succeeded : ECommandResult::Failed;
	OperationCompleteDelegate.ExecuteIfBound(Operation, Result);
	return Result;
}
