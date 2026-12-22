#include "GitUnrealState.h"

#include "GitUnrealRevision.h"
#if SOURCE_CONTROL_WITH_SLATE
#include "RevisionControlStyle/RevisionControlStyle.h"
#include "Textures/SlateIcon.h"
#endif

#define LOCTEXT_NAMESPACE "GitUnreal"

TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> FGitUnrealState::GetHistoryItem(int32 HistoryIndex) const
{
	return Data.History.IsValidIndex(HistoryIndex) ? TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe>(Data.History[HistoryIndex]) : nullptr;
}

TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> FGitUnrealState::FindHistoryRevision(int32 RevisionNumber) const
{
	for (const FGitUnrealRevisionRef& Revision : Data.History)
	{
		if (Revision->RevisionNumber == RevisionNumber)
		{
			return Revision;
		}
	}
	return nullptr;
}

TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> FGitUnrealState::FindHistoryRevision(const FString& InRevision) const
{
	if (InRevision.IsEmpty())
	{
		return nullptr;
	}
	for (const FGitUnrealRevisionRef& Revision : Data.History)
	{
		if (Revision->CommitId.StartsWith(InRevision) || Revision->ShortId == InRevision)
		{
			return Revision;
		}
	}
	return nullptr;
}

TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe> FGitUnrealState::GetCurrentRevision() const
{
	return Data.History.Num() > 0 ? TSharedPtr<ISourceControlRevision, ESPMode::ThreadSafe>(Data.History[0]) : nullptr;
}

bool FGitUnrealState::IsCheckedOut() const
{
	// A lock is a checkout. Files git-lfs doesn't lock count as checked out once they have changes.
	return Data.bLockedByUs || (!Data.bLockable && Data.IsChanged());
}

bool FGitUnrealState::IsCheckedOutOther(FString* Who) const
{
	if (Data.LockOwner.IsEmpty())
	{
		return false;
	}
	if (Who)
	{
		*Who = Data.LockOwner;
	}
	return true;
}

bool FGitUnrealState::CanCheckout() const
{
	return Data.bLockable
		&& Data.IsTracked()
		&& Data.State != EGitUnrealWorkingState::Added
		&& Data.State != EGitUnrealWorkingState::Conflicted
		&& !Data.bLockedByUs
		&& Data.LockOwner.IsEmpty()
		&& !Data.bNotAtHead;
}

bool FGitUnrealState::CanCheckIn() const
{
	if (Data.State == EGitUnrealWorkingState::Conflicted)
	{
		return false;
	}
	if (!Data.IsChanged())
	{
		return Data.bUnpushed; // checking in pushes the earlier local commit
	}
	// Lockable files need our lock, except new ones (nothing to lock yet) and the new half of a rename.
	return !Data.bLockable || Data.bLockedByUs || Data.State == EGitUnrealWorkingState::Added || Data.State == EGitUnrealWorkingState::Renamed;
}

bool FGitUnrealState::CanEdit() const
{
	return Data.bLockedByUs
		|| !Data.bLockable
		|| Data.State == EGitUnrealWorkingState::Added
		|| Data.State == EGitUnrealWorkingState::Untracked
		|| Data.State == EGitUnrealWorkingState::Ignored;
}

bool FGitUnrealState::CanDelete() const
{
	return Data.IsTracked() && Data.LockOwner.IsEmpty() && !Data.bNotAtHead;
}

bool FGitUnrealState::CanRevert() const
{
	return Data.IsChanged() || Data.bLockedByUs;
}

TOptional<FText> FGitUnrealState::GetWarningText() const
{
	if (!Data.LockOwner.IsEmpty())
	{
		return FText::Format(LOCTEXT("LockedByOther", "Checked out (locked) by {0}."), FText::FromString(Data.LockOwner));
	}
	if (Data.bUnpushed && !Data.IsChanged())
	{
		return LOCTEXT("Unpushed", "Committed locally but not on the server yet. Check it in to push it (and release its lock).");
	}
	if (Data.bNotAtHead)
	{
		return LOCTEXT("NotAtHead", "A newer version is on the server. Sync before editing.");
	}
	if (Data.bLockable && Data.State == EGitUnrealWorkingState::Modified && !Data.bLockedByUs)
	{
		return LOCTEXT("ModifiedWithoutLock", "Changed without being checked out. Check it out before checking in.");
	}
	return TOptional<FText>();
}

#if SOURCE_CONTROL_WITH_SLATE
FSlateIcon FGitUnrealState::GetIcon() const
{
	const FName Style = FRevisionControlStyleManager::GetStyleSetName();
	if (Data.State == EGitUnrealWorkingState::Conflicted)
	{
		return FSlateIcon(Style, "RevisionControl.Conflicted");
	}
	if (!Data.LockOwner.IsEmpty())
	{
		return FSlateIcon(Style, "RevisionControl.CheckedOutByOtherUser", NAME_None, "RevisionControl.CheckedOutByOtherUserBadge");
	}
	if (Data.bNotAtHead)
	{
		return FSlateIcon(Style, "RevisionControl.NotAtHeadRevision");
	}
	switch (Data.State)
	{
	case EGitUnrealWorkingState::Added:
		return FSlateIcon(Style, "RevisionControl.OpenForAdd");
	case EGitUnrealWorkingState::Deleted:
		return FSlateIcon(Style, "RevisionControl.MarkedForDelete");
	case EGitUnrealWorkingState::Renamed:
		return FSlateIcon(Style, "RevisionControl.Branched");
	case EGitUnrealWorkingState::Untracked:
		return FSlateIcon(Style, "RevisionControl.NotInDepot");
	default:
		break;
	}
	if (IsCheckedOut())
	{
		return FSlateIcon(Style, "RevisionControl.CheckedOut");
	}
	if (Data.State == EGitUnrealWorkingState::Modified)
	{
		return FSlateIcon(Style, "RevisionControl.ModifiedLocally");
	}
	return FSlateIcon();
}
#endif

FText FGitUnrealState::GetDisplayName() const
{
	if (!Data.LockOwner.IsEmpty())
	{
		return FText::Format(LOCTEXT("CheckedOutOther", "Checked out by {0}"), FText::FromString(Data.LockOwner));
	}
	switch (Data.State)
	{
	case EGitUnrealWorkingState::Added: return LOCTEXT("Added", "Added");
	case EGitUnrealWorkingState::Modified: return Data.bLockedByUs ? LOCTEXT("CheckedOutModified", "Checked out, modified") : LOCTEXT("Modified", "Modified");
	case EGitUnrealWorkingState::Deleted: return LOCTEXT("Deleted", "Deleted");
	case EGitUnrealWorkingState::Renamed: return LOCTEXT("Renamed", "Renamed");
	case EGitUnrealWorkingState::Conflicted: return LOCTEXT("Conflicted", "Conflicted");
	case EGitUnrealWorkingState::Untracked: return LOCTEXT("Untracked", "Not under revision control");
	case EGitUnrealWorkingState::Ignored: return LOCTEXT("Ignored", "Ignored");
	case EGitUnrealWorkingState::Unchanged: return Data.bLockedByUs ? LOCTEXT("CheckedOut", "Checked out") : (Data.bNotAtHead ? LOCTEXT("NotAtHeadName", "Newer version on server") : LOCTEXT("Unchanged", "Unchanged"));
	default: return LOCTEXT("Unknown", "Unknown");
	}
}

FText FGitUnrealState::GetDisplayTooltip() const
{
	const TOptional<FText> Warning = GetWarningText();
	return Warning.IsSet() ? Warning.GetValue() : GetDisplayName();
}

#undef LOCTEXT_NAMESPACE
