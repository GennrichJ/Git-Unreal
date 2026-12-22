#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"

#include "GitUnrealSettings.generated.h"

/** Editor Preferences > Plugins > Git-Unreal. Saved per user and project. */
UCLASS(config = EditorPerProjectUserSettings, meta = (DisplayName = "Git-Unreal"))
class UGitUnrealSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	virtual FName GetCategoryName() const override { return "Plugins"; }

	/**
	 * How often to fetch from the server and re-read file locks in the background, so that teammates' changes and
	 * locks show up on their own. 0 turns it off. Your files are never changed. Takes effect at once.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Background", meta = (DisplayName = "Background Fetch Interval (Minutes)", ClampMin = "0", ClampMax = "1440", UIMin = "0", UIMax = "60"))
	int32 BackgroundFetchMinutes = 5;
};
