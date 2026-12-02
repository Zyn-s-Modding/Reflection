/* Copyright Reflection Contributors 2024-2026 */

#include "Settings/Runtime.h"

#include "Misc/FileHelper.h"
#include "Engine/EngineUtilities.h"
#include "Utilities/JsonHelpers.h"

/* Define Global Struct */
FRRuntime GReflectionRuntime;

bool FRRuntime::IsOlderUE4Target() const {
	return MajorVersion == 4 && MinorVersion != -1 && MinorVersion < 14;
}

bool FRRuntime::IsUE5() const {
	return MajorVersion == 5;
}

bool FRRuntime::IsUE4() const {
	return MajorVersion == 4;
}

bool FRRuntime::IsUE5OrNewer() const {
	return MajorVersion >= 5;
}

void FRRuntime::Update() {
#if UE4_21_BELOW
	/* Read into a buffer before 4.21 */
	TCHAR AppData[1024] = {0};
	FPlatformMisc::GetEnvironmentVariable(TEXT("APPDATA"), AppData, ARRAY_COUNT(AppData));
	FString AppDataPath = AppData;
#else
	FString AppDataPath = FPlatformMisc::GetEnvironmentVariable(TEXT("APPDATA"));
#endif
	AppDataPath = FPaths::Combine(AppDataPath, TEXT("FModel/AppSettings.json"));

	{
		FString FileContent;
		if (FFileHelper::LoadFileToString(FileContent, *AppDataPath)) {
			{
				TSharedPtr<FJsonObject> JsonObject;
				if (DeserializeJSONObject(FileContent, JsonObject)) {
					ExportDirectory.Path = JsonObject->GetStringField(TEXT("PropertiesDirectory")).Replace(TEXT("\\"), TEXT("/"));
				}
			}
		}
	}

	GReflectionRuntime.bEnableToolbarToggling = GetPlugin(GReflectionInternalName.ToString()) != nullptr;
}
