// Unreal module glue for GitUnrealCore. Not part of the CMake build.

#include "GitUnrealCore.h"

#include "GitUnrealCommon.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogGitUnreal);

void FGitUnrealCoreModule::StartupModule()
{
	// git must never wait for a terminal prompt: the editor has no terminal, so a prompt would hang the
	// command forever. The core also sets this on every git it starts; setting it process-wide covers
	// anything else the editor starts. Credential helpers (Git Credential Manager) still show their own UI.
	FPlatformMisc::SetEnvironmentVar(TEXT("GIT_TERMINAL_PROMPT"), TEXT("0"));

	// Core log lines go to LogGitUnreal.
	GitUnreal::SetLogSink([](GitUnreal::ELogLevel Level, const std::string& Message)
	{
		const FString Text = UTF8_TO_TCHAR(Message.c_str());
		switch (Level)
		{
		case GitUnreal::ELogLevel::Verbose: UE_LOG(LogGitUnreal, Verbose, TEXT("%s"), *Text); break;
		case GitUnreal::ELogLevel::Info: UE_LOG(LogGitUnreal, Log, TEXT("%s"), *Text); break;
		case GitUnreal::ELogLevel::Warning: UE_LOG(LogGitUnreal, Warning, TEXT("%s"), *Text); break;
		case GitUnreal::ELogLevel::Error: UE_LOG(LogGitUnreal, Error, TEXT("%s"), *Text); break;
		}
	});
}

void FGitUnrealCoreModule::ShutdownModule()
{
	GitUnreal::SetLogSink(nullptr);
}

IMPLEMENT_MODULE(FGitUnrealCoreModule, GitUnrealCore);
