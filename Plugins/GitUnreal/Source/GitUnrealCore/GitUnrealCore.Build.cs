using UnrealBuildTool;

// Core of GitUnreal: running git, parsing status, LFS locks, credentials and the multi-step workflows.
// Plain C++ (std types, no Unreal APIs) except GitUnrealCoreModule.cpp, so the same files also build with
// CMake for the tests, the gitunreal tool and CI (see CMakeLists.txt at the repository root).
public class GitUnrealCore : ModuleRules
{
	public GitUnrealCore(ReadOnlyTargetRules Target) : base(Target)
	{
		// Plain C++ files include what they use; no Unreal PCH, and no unity blobs, so each file compiles the
		// way it does in the CMake build.
		PCHUsage = PCHUsageMode.NoPCHs;
		bUseUnity = false;
		CppStandard = CppStandardVersion.Cpp20;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
		});

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			// WinHTTP for the LFS locking API (see GitUnrealHttp.h).
			PublicSystemLibraries.Add("winhttp.lib");
		}
	}
}
