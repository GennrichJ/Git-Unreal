using UnrealBuildTool;

public class GitUnrealDevTarget : TargetRules
{
	public GitUnrealDevTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.V6;
		IncludeOrderVersion = EngineIncludeOrderVersion.Unreal5_7;
		ExtraModuleNames.Add("GitUnrealDev");
	}
}
