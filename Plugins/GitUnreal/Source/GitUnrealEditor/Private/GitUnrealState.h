#pragma once

#include "CoreMinimal.h"
#include "GitUnrealEditorTypes.h"
#include "ISourceControlState.h"

/**
 * The editor's view of one file.
 *
 * Checkout means "LFS lock". Lockable files (the `lockable` attribute, typically .uasset and .umap) must be
 * checked out before editing and are checked in by us only while we hold the lock. Other files are always
 * editable, like plain git.
 */
class FGitUnrealState : public ISourceControlState
{
public:
	explicit FGitUnrealState(const FString& InFilename)
	{
		Data.Filename = InFilename;
	}

	FGitUnrealFileData Data;
	FDateTime TimeStamp = FDateTime(0);

	virtual int32 GetHistorySize() const override { return Data.History.Num(); }
	virtual TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> GetHistoryItem(int32 HistoryIndex) const override;
	virtual TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> FindHistoryRevision(int32 RevisionNumber) const override;
	virtual TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> FindHistoryRevision(const FString& InRevision) const override;
	virtual TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> GetCurrentRevision() const override;
#if SOURCE_CONTROL_WITH_SLATE
	virtual FSlateIcon GetIcon() const override;
#endif
	virtual FText GetDisplayName() const override;
	virtual FText GetDisplayTooltip() const override;
	virtual const FString& GetFilename() const override { return Data.Filename; }
	virtual const FDateTime& GetTimeStamp() const override { return TimeStamp; }
	virtual bool CanCheckIn() const override;
	virtual bool CanCheckout() const override;
	virtual bool IsCheckedOut() const override;
	virtual bool IsCheckedOutOther(FString* Who = nullptr) const override;
	virtual bool IsCheckedOutInOtherBranch(const FString& CurrentBranch = FString()) const override { return false; }
	virtual bool IsModifiedInOtherBranch(const FString& CurrentBranch = FString()) const override { return false; }
	virtual bool IsCheckedOutOrModifiedInOtherBranch(const FString& CurrentBranch = FString()) const override { return false; }
	virtual TArray<FString> GetCheckedOutBranches() const override { return TArray<FString>(); }
	virtual FString GetOtherUserBranchCheckedOuts() const override { return FString(); }
	virtual bool GetOtherBranchHeadModification(FString& HeadBranchOut, FString& ActionOut, int32& HeadChangeListOut) const override { return false; }
	virtual bool IsCurrent() const override { return !Data.bNotAtHead; }
	virtual bool IsSourceControlled() const override { return Data.IsTracked(); }
	virtual bool IsAdded() const override { return Data.State == EGitUnrealWorkingState::Added; }
	virtual bool IsDeleted() const override { return Data.State == EGitUnrealWorkingState::Deleted; }
	virtual bool IsIgnored() const override { return Data.State == EGitUnrealWorkingState::Ignored; }
	virtual bool CanEdit() const override;
	virtual bool CanDelete() const override;
	virtual bool IsUnknown() const override { return Data.State == EGitUnrealWorkingState::Unknown; }
	virtual bool IsModified() const override { return Data.IsChanged(); }
	virtual bool CanAdd() const override { return Data.State == EGitUnrealWorkingState::Untracked; }
	virtual bool IsConflicted() const override { return Data.State == EGitUnrealWorkingState::Conflicted; }
	virtual bool CanRevert() const override;
	virtual TOptional<FText> GetWarningText() const override;
};
