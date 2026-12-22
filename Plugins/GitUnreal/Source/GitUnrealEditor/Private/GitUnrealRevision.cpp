#include "GitUnrealRevision.h"

#include "GitUnrealConversions.h"
#include "GitUnrealEditorTypes.h"
#include "GitUnrealRepository.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"

bool FGitUnrealRevision::Get(FString& InOutFilename, EConcurrency::Type InConcurrency) const
{
	if (!Repository || CommitId.IsEmpty() || Action == TEXT("delete"))
	{
		return false;
	}
	if (InOutFilename.IsEmpty())
	{
		// Same folder the editor uses for its own diff copies; the name keeps the extension so the right tool opens it.
		const FString TempFolder = FPaths::ConvertRelativePathToFull(FPaths::DiffDir());
		IFileManager::Get().MakeDirectory(*TempFolder, true);
		// The path hash keeps two same-named files from different folders apart.
		InOutFilename = TempFolder / FString::Printf(TEXT("%s-%s-%08x.%s"), *FPaths::GetBaseFilename(Filename), *ShortId, GetTypeHash(PathInCommit), *FPaths::GetExtension(Filename));
	}

	// --filters applies the file's filters, so an LFS file comes out as its content, not its pointer.
	// Streamed to a temporary name first: a half-written file must never look like a finished one.
	const FString Partial = InOutFilename + TEXT(".partial");
	using namespace GitUnrealUe;
	const FGitProcessResult Result = Repository->RunGitToFile({ "cat-file", "--filters", ToStd(CommitId + TEXT(":") + PathInCommit) }, ToStd(Partial));
	if (!Result.Succeeded())
	{
		UE_LOG(LogGitUnrealEditor, Warning, TEXT("Could not get %s at %s: %s"), *PathInCommit, *ShortId, *ToUe(Result.Describe()));
		IFileManager::Get().Delete(*Partial, false, true, true);
		return false;
	}
	return IFileManager::Get().Move(*InOutFilename, *Partial, true, true);
}
