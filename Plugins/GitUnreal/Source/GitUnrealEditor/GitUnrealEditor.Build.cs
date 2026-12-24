using System;
using UnrealBuildTool;

public class GitUnrealEditor : ModuleRules
{
	public GitUnrealEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		// MSVC 14.52 converts the provider to its empty base class IModularFeature at the wrong offset, so a plugin
		// built with it crashes the editor at startup. Better no build than that one.
		if (Target.Platform == UnrealTargetPlatform.Win64
			&& Version.TryParse(Target.WindowsPlatform.ToolChainVersion, out Version ToolChain)
			&& ToolChain.Major == 14 && ToolChain.Minor == 52)
		{
			throw new BuildException("Git-Unreal can't be built with MSVC " + ToolChain + ": the editor would crash at startup. "
				+ "In the Visual Studio Installer, under Individual components, add the MSVC v143 14.44 C++ x64/x86 build tools "
				+ "(Microsoft.VisualStudio.Component.VC.14.44.17.14.x86.x64), then build again.");
		}

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"AssetRegistry",
			"Core",
			"CoreUObject",
			"DeveloperSettings",
			"Engine",
			"GitUnrealCore",
			"Slate",
			"SlateCore",
			"SourceControl",
			"SourceControlWindows",
			"ToolMenus",
			"ToolWidgets",
			"UnrealEd",
		});

		// The core is plain C++ with std types; GitUnrealConversions.h converts at the boundary.
		CppStandard = CppStandardVersion.Cpp20;
	}
}
