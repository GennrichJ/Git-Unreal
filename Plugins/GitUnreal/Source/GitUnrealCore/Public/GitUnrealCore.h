#pragma once

// Unreal-only header of the GitUnrealCore module: its log category and module class. The rest of the core
// is plain C++ (see GitUnrealCommon.h) and also builds without Unreal (CMakeLists.txt at the repository root).

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"

GITUNREALCORE_API DECLARE_LOG_CATEGORY_EXTERN(LogGitUnreal, Log, All);

class FGitUnrealCoreModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
};
