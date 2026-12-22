#pragma once

#include "CoreMinimal.h"

class ISourceControlProvider;

/**
 * Menu entries for what the editor drops when a provider uses changelists: "Submit Content" in the Tools and
 * status bar menus, and a way to submit only some files (from the View Changes window). They only show while
 * Git-Unreal is the active provider.
 */
namespace GitUnrealMenus
{
	void Register();
	void Unregister();

	/**
	 * Which of the selected files a submit would commit or push, by their cached states. Files that are
	 * checked out but unchanged are left out. Fails if a changed file can't be checked in (the submit dialog
	 * would silently leave it out), or if there is nothing to submit.
	 */
	bool GetFilesToSubmit(ISourceControlProvider& Provider, const TArray<FString>& Selected, TArray<FString>& OutFiles, FText& OutError);
}
