#include "Features/IModularFeatures.h"
#include "GitUnrealMenus.h"
#include "GitUnrealProvider.h"
#include "Modules/ModuleManager.h"
#include "ToolMenus.h"

/** Registers the GitUnreal provider with the editor's revision control system. */
class FGitUnrealEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		IModularFeatures::Get().RegisterModularFeature("SourceControl", &Provider);
		MenusHandle = UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateStatic(&GitUnrealMenus::Register));
	}

	virtual void ShutdownModule() override
	{
		UToolMenus::UnRegisterStartupCallback(MenusHandle);
		GitUnrealMenus::Unregister();
		Provider.Close();
		IModularFeatures::Get().UnregisterModularFeature("SourceControl", &Provider);
	}

private:
	FGitUnrealProvider Provider;
	FDelegateHandle MenusHandle;
};

IMPLEMENT_MODULE(FGitUnrealEditorModule, GitUnrealEditor);
