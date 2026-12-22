#pragma once

#include "CoreMinimal.h"
#include "ISourceControlChangelist.h"
#include "ISourceControlChangelistState.h"

/**
 * The one changelist: everything that would need a check-in or a revert. git has no changelists; this one
 * exists so the View Changes window has something to list. The provider owns the only instance, and a
 * changelist is known only if it's that instance.
 */
class FGitUnrealChangelist : public ISourceControlChangelist
{
public:
	virtual bool CanDelete() const override { return false; }
	virtual FString GetIdentifier() const override { return TEXT("default"); }
	virtual bool IsDefault() const override { return true; }
};

/**
 * The changelist's contents, filled by the provider on the game thread. The provider keeps one instance for
 * its lifetime: the View Changes window finds its selection again by this object's address.
 */
class FGitUnrealChangelistState : public ISourceControlChangelistState
{
public:
	explicit FGitUnrealChangelistState(const FSourceControlChangelistRef& InChangelist) : Changelist(InChangelist) {}

	FSourceControlChangelistRef Changelist;
	/** Sorted by filename. */
	TArray<FSourceControlStateRef> Files;
	FDateTime TimeStamp = FDateTime(0);

	virtual FName GetIconName() const override { return Files.Num() > 0 ? FName("SourceControl.Changelist") : FName("SourceControl.ShelvedChangelist"); }
	virtual FName GetSmallIconName() const override { return GetIconName(); }
	virtual FText GetDisplayText() const override { return NSLOCTEXT("GitUnreal", "DefaultChangelist", "Default changelist"); }
	virtual FText GetDescriptionText() const override { return FText::GetEmpty(); }
	virtual bool SupportsPersistentDescription() const override { return false; }
	virtual FText GetDisplayTooltip() const override { return NSLOCTEXT("GitUnreal", "DefaultChangelistTooltip", "Every file you have changed, checked out, or committed without pushing."); }
	virtual const FDateTime& GetTimeStamp() const override { return TimeStamp; }
	virtual const TArray<FSourceControlStateRef> GetFilesStates() const override { return Files; }
	virtual int32 GetFilesStatesNum() const override { return Files.Num(); }
	virtual const TArray<FSourceControlStateRef> GetShelvedFilesStates() const override { return {}; }
	virtual int32 GetShelvedFilesStatesNum() const override { return 0; }
	virtual FSourceControlChangelistRef GetChangelist() const override { return Changelist; }
};
