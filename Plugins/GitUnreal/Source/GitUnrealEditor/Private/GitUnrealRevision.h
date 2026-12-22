#pragma once

#include "CoreMinimal.h"
#include "ISourceControlRevision.h"

#include <memory>

class FGitRepository;

/** One commit in a file's history. */
class FGitUnrealRevision : public ISourceControlRevision
{
public:
	std::shared_ptr<FGitRepository> Repository;

	/** The file's current absolute path. */
	FString Filename;
	/** The file's repository-relative path in this commit (differs after renames). */
	FString PathInCommit;

	FString CommitId;
	FString ShortId;
	/** Oldest commit = 1, counting up. */
	int32 RevisionNumber = 0;
	FString Description;
	FString UserName;
	FString Action;
	FDateTime Date;
	int32 FileSize = 0;

	virtual bool Get(FString& InOutFilename, EConcurrency::Type InConcurrency = EConcurrency::Synchronous) const override;
	virtual bool GetAnnotated(TArray<FAnnotationLine>& OutLines) const override { return false; }
	virtual bool GetAnnotated(FString& InOutFilename) const override { return false; }
	virtual const FString& GetFilename() const override { return Filename; }
	virtual int32 GetRevisionNumber() const override { return RevisionNumber; }
	virtual const FString& GetRevision() const override { return ShortId; }
	virtual const FString& GetDescription() const override { return Description; }
	virtual const FString& GetUserName() const override { return UserName; }
	virtual const FString& GetClientSpec() const override { static const FString Empty; return Empty; }
	virtual const FString& GetAction() const override { return Action; }
	virtual TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> GetBranchSource() const override { return nullptr; }
	virtual const FDateTime& GetDate() const override { return Date; }
	virtual int32 GetCheckInIdentifier() const override { return RevisionNumber; }
	virtual int32 GetFileSize() const override { return FileSize; }
};
