using UnrealBuildTool;

// Empty game module: it only exists so the host project is a C++ project and builds the plugin.
public class GitUnrealDev : ModuleRules
{
	public GitUnrealDev(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine" });
	}
}
