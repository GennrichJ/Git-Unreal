#include "GitUnrealMenus.h"

#include "Editor.h"
#include "FileHelpers.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "RevisionControlStyle/RevisionControlStyle.h"
#include "SourceControlMenuContext.h"
#include "SourceControlOperations.h"
#include "SourceControlWindows.h"
#include "ToolMenus.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "GitUnreal"

namespace GitUnrealMenusPrivate
{
	const FName MenuOwner("GitUnrealMenus");

	bool MenusIsActiveProvider()
	{
		const ISourceControlModule& Module = ISourceControlModule::Get();
		return Module.IsEnabled() && Module.GetProvider().GetName() == FName("Git-Unreal");
	}

	void MenusAddContentEntries(FToolMenuSection& Section)
	{
		if (!MenusIsActiveProvider())
		{
			return;
		}
		Section.AddMenuEntry("GitUnrealSubmitContent",
			LOCTEXT("SubmitContent", "Submit Content"),
			LOCTEXT("SubmitContentTooltip", "Opens a dialog with check in options for content and levels."),
			FSlateIcon(FRevisionControlStyleManager::GetStyleSetName(), "RevisionControl.Actions.Submit"),
			FUIAction(
				FExecuteAction::CreateLambda([]() { FSourceControlWindows::ChoosePackagesToCheckIn(); }),
				FCanExecuteAction::CreateLambda([]() { return FSourceControlWindows::CanChoosePackagesToCheckIn(); })));
		// The editor has this command but no menu lists it (5.7). Enabled even when we seem up to date: that may be old news.
		Section.AddMenuEntry("GitUnrealSyncContent",
			LOCTEXT("SyncContent", "Sync Content"),
			LOCTEXT("SyncContentTooltip", "Offers to save, then downloads the latest version of the whole branch."),
			FSlateIcon(FRevisionControlStyleManager::GetStyleSetName(), "RevisionControl.Actions.Sync"),
			FUIAction(
				FExecuteAction::CreateLambda([]() { FSourceControlWindows::SyncLatest(); }),
				FCanExecuteAction::CreateLambda([]() { return ISourceControlModule::Get().GetProvider().IsAvailable() && !GEditor->IsPlaySessionInProgress(); })));
	}

	void MenusSubmitFiles(const TArray<FString>& Selected)
	{
		// Offer to save first, as Submit Content does.
		TArray<UPackage*> Packages;
		for (const FString& File : Selected)
		{
			FString PackageName;
			if (FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
			{
				if (UPackage* Package = FindPackage(nullptr, *PackageName))
				{
					Packages.Add(Package);
				}
			}
		}
		if (Packages.Num() > 0)
		{
			const FEditorFileUtils::EPromptReturnCode Saved = FEditorFileUtils::PromptForCheckoutAndSave(Packages, /*bCheckDirty*/ true, /*bPromptToSave*/ true);
			if (Saved != FEditorFileUtils::PR_Success && Saved != FEditorFileUtils::PR_Declined)
			{
				return;
			}
		}

		ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
		if (Provider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), Selected) != ECommandResult::Succeeded)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("SubmitNoStatus", "The state of the selected files could not be read, so nothing was submitted. See the message log."));
			return;
		}
		TArray<FString> Files;
		FText Error;
		if (!GitUnrealMenus::GetFilesToSubmit(Provider, Selected, Files, Error))
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
			return;
		}
		// Passed as "config files", which are used as they are: package names lose the extension of deleted maps.
		FSourceControlWindows::PromptForCheckin(/*bUseSourceControlStateCache*/ true, TArray<FString>(), TArray<FString>(), Files);
	}

	void MenusAddSubmitSelected(FToolMenuSection& Section)
	{
		const USourceControlMenuContext* Context = Section.FindContext<USourceControlMenuContext>();
		// Without a changelist the selection is uncontrolled or unsaved files.
		if (!Context || !Context->SelectedChangelist.IsValid() || Context->SelectedFiles.Num() == 0 || !MenusIsActiveProvider())
		{
			return;
		}
		Section.AddMenuEntry("GitUnrealSubmitSelected",
			LOCTEXT("SubmitSelected", "Submit Selected Files..."),
			LOCTEXT("SubmitSelectedTooltip", "Submits only the selected files, not the whole changelist."),
			FSlateIcon(FRevisionControlStyleManager::GetStyleSetName(), "RevisionControl.Actions.Submit"),
			FUIAction(FExecuteAction::CreateLambda([Files = Context->SelectedFiles]() { MenusSubmitFiles(Files); })));
	}
}

bool GitUnrealMenus::GetFilesToSubmit(ISourceControlProvider& Provider, const TArray<FString>& Selected, TArray<FString>& OutFiles, FText& OutError)
{
	OutFiles.Reset();
	TArray<FSourceControlStateRef> States;
	if (Provider.GetState(Selected, States, EStateCacheUsage::Use) != ECommandResult::Succeeded)
	{
		OutError = LOCTEXT("SubmitUnknownStates", "The state of the selected files isn't known, so nothing was submitted.");
		return false;
	}
	TArray<FString> Blocked;
	for (const FSourceControlStateRef& State : States)
	{
		if (State->CanCheckIn())
		{
			OutFiles.Add(State->GetFilename());
		}
		else if (State->IsModified())
		{
			Blocked.Add(FString::Printf(TEXT("%s: %s"), *State->GetFilename(), *State->GetDisplayTooltip().ToString()));
		}
	}
	if (Blocked.Num() > 0)
	{
		OutFiles.Reset();
		OutError = FText::Format(LOCTEXT("SubmitBlocked", "These files can't be checked in, so nothing was submitted:\n\n{0}"), FText::FromString(FString::Join(Blocked, TEXT("\n"))));
		return false;
	}
	if (OutFiles.Num() == 0)
	{
		OutError = LOCTEXT("SubmitNothing", "The selected files have no changes to submit.");
		return false;
	}
	return true;
}

void GitUnrealMenus::Register()
{
	using namespace GitUnrealMenusPrivate;
	const FToolMenuOwnerScoped Owner(MenuOwner);
	UToolMenus* Menus = UToolMenus::Get();

	// Next to View Changes, where the editor's own Submit Content entry would be.
	Menus->ExtendMenu("MainFrame.MainMenu.Tools")->FindOrAddSection("Source Control")
		.AddDynamicEntry("GitUnrealContentEntries", FNewToolMenuSectionDelegate::CreateStatic(&MenusAddContentEntries))
		.InsertPosition = FToolMenuInsert("ChangelistsTab", EToolMenuInsertType::After);
	Menus->ExtendMenu("StatusBar.ToolBar.SourceControl")->FindOrAddSection("SourceControlActions")
		.AddDynamicEntry("GitUnrealContentEntries", FNewToolMenuSectionDelegate::CreateStatic(&MenusAddContentEntries))
		.InsertPosition = FToolMenuInsert("ViewChangelists", EToolMenuInsertType::After);
	Menus->ExtendMenu("SourceControl.ChangelistContextMenu")->FindOrAddSection("Source Control")
		.AddDynamicEntry("GitUnrealSubmitSelectedEntry", FNewToolMenuSectionDelegate::CreateStatic(&MenusAddSubmitSelected));
}

void GitUnrealMenus::Unregister()
{
	if (UToolMenus* Menus = UToolMenus::TryGet())
	{
		Menus->UnregisterOwnerByName(GitUnrealMenusPrivate::MenuOwner);
	}
}

#undef LOCTEXT_NAMESPACE
