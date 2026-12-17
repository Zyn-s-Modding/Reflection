#include "Importers/Types/World/BuiltDataRead.h"

#include "Containers/Export.h"
#include "Containers/ExportContainer.h"
#include "Importers/Constructor/ImportIssues.h"
#include "Modules/Cloud/Cloud.h"
#include "Settings/ReflectionSettings.h"
#include "Settings/SettingsAccess.h"

#include "Engine/Log.h"
#include "Engine/Package.h"

#include "Components/ReflectionCaptureComponent.h"
#include "Engine/Level.h"
#include "Engine/MapBuildDataRegistry.h"
#include "Engine/World.h"
#include "Misc/Base64.h"

bool FBuiltDataRead::ParseGuid(FString Text, FGuid& OutGuid) {
	Text.ReplaceInline(TEXT("-"), TEXT(""));
	Text.ReplaceInline(TEXT("{"), TEXT(""));
	Text.ReplaceInline(TEXT("}"), TEXT(""));

	if (Text.Len() != 32) return false;

	return FGuid::ParseExact(Text, EGuidFormats::Digits, OutGuid);
}

FRBuiltDataReadResult FBuiltDataRead::Read(UWorld* World, const FString& LevelPath, FUObjectExportContainer& Container) {
	FRBuiltDataReadResult Result;

	if (World == nullptr || World->PersistentLevel == nullptr) return Result;

	const FString Source = LevelPath + TEXT("_BuiltData");

	const TSharedPtr<FJsonObject> Response = Cloud::Export::GetRawBlocking(Source);

	const TArray<TSharedPtr<FJsonValue>>* Exports = nullptr;

	if (!Response.IsValid() || !Response->TryGetArrayField(TEXT("exports"), Exports) || Exports == nullptr) {
		UE_LOG(LogReflection, Display, TEXT("\"%s\" has no built data in the game"), *FPaths::GetBaseFilename(LevelPath));

		return Result;
	}

	TSharedPtr<FJsonObject> Registry;

	for (const TSharedPtr<FJsonValue>& Value : *Exports) {
		const TSharedPtr<FJsonObject> Export = Value.IsValid() ? Value->AsObject() : nullptr;

		FString Type;
		if (Export.IsValid() && Export->TryGetStringField(TEXT("Type"), Type) && Type == TEXT("MapBuildDataRegistry")) {
			Registry = Export;

			break;
		}
	}

	if (!Registry.IsValid()) return Result;

	Result.bFound = true;

	static const TCHAR* Unread[] = {
		TEXT("MeshBuildData"),
		TEXT("LevelPrecomputedLightVolumeBuildData"),
		TEXT("LevelPrecomputedVolumetricLightmapBuildData"),
		TEXT("LightBuildData"),
		TEXT("SkyAtmosphereBuildData")
	};

	for (const TCHAR* Field : Unread) {
		const TSharedPtr<FJsonObject>* Entries = nullptr;

		if (Registry->TryGetObjectField(Field, Entries) && Entries != nullptr && (*Entries)->Values.Num() > 0) {
			Result.LeftOut += (*Entries)->Values.Num();

			FImportIssues::Report(EImportIssue::Data,
				FString::Printf(TEXT("%d %s entry(s) were not read"), (*Entries)->Values.Num(), Field),
				TEXT("Only reflection captures are read back into the level's built data."));
		}
	}

	ULevel* Level = World->PersistentLevel;

	UMapBuildDataRegistry* Built = Level->GetOrCreateMapBuildData();

	if (Built == nullptr) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("Couldn't make the level's built data"));

		return Result;
	}

	Built->InvalidateStaticLighting(World, false);
	Built->InvalidateReflectionCaptures();

	TSet<FGuid> Held;

	const TSharedPtr<FJsonObject>* Captures = nullptr;

	if (Registry->TryGetObjectField(TEXT("ReflectionCaptureBuildData"), Captures) && Captures != nullptr) {
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Entry : (*Captures)->Values) {
			const TSharedPtr<FJsonObject> Capture = Entry.Value.IsValid() ? Entry.Value->AsObject() : nullptr;

			FGuid Id;

			if (!Capture.IsValid() || !ParseGuid(Entry.Key, Id)) continue;

			FReflectionCaptureMapBuildData& Data = Built->AllocateReflectionCaptureBuildData(Id, true);

			Data.CubemapSize = static_cast<int32>(Capture->GetNumberField(TEXT("CubemapSize")));
			Data.AverageBrightness = static_cast<float>(Capture->GetNumberField(TEXT("AverageBrightness")));
			Data.Brightness = Capture->HasField(TEXT("Brightness")) ? static_cast<float>(Capture->GetNumberField(TEXT("Brightness"))) : 1.0f;

			FString Encoded;

			if (Capture->TryGetStringField(TEXT("FullHDRCapturedData"), Encoded) && !Encoded.IsEmpty()) {
				FBase64::Decode(Encoded, Data.FullHDRCapturedData);
			} else {
				Result.CapturesWithoutData++;
			}

			Held.Add(Id);

			Result.Captures++;
		}
	}

	for (FUObjectExport* Export : Container.Exports) {
		if (Export == nullptr || !Export->IsJsonValid()) continue;

		UReflectionCaptureComponent* Component = Cast<UReflectionCaptureComponent>(Export->Object);

		if (Component == nullptr) continue;

		FString Spelled;

		FGuid Id;

		const TSharedPtr<FJsonObject>* Properties = nullptr;

		if (!Export->JsonObject->TryGetObjectField(TEXT("Properties"), Properties) || Properties == nullptr
			|| !(*Properties)->TryGetStringField(TEXT("MapBuildDataId"), Spelled)
			|| !ParseGuid(Spelled, Id)
			|| !Held.Contains(Id)) {
			continue;
		}

		Component->MapBuildDataId = Id;
		Component->MarkDirtyForRecaptureOrUpload();
		Component->MarkPackageDirty();

		Result.CapturesLinked++;
	}

	if (Result.CapturesLinked < Result.Captures) {
		FImportIssues::Report(EImportIssue::Data,
			FString::Printf(TEXT("%d of %d reflection capture(s) have no capture in the level to belong to"), Result.Captures - Result.CapturesLinked, Result.Captures),
			TEXT("Their data was kept in the built data, but nothing in the level reads it."));
	}

	if (Result.CapturesWithoutData > 0) {
		FImportIssues::Report(EImportIssue::Data,
			FString::Printf(TEXT("%d reflection capture(s) came without their cubemap"), Result.CapturesWithoutData),
			TEXT("Build Reflection Captures fills them in."));
	}

	Built->MarkPackageDirty();

	if (GetSettings()->AssetSettings.SaveAssets) {
		SavePackage(Built->GetOutermost());
	}

	UE_LOG(LogReflection, Display, TEXT("\"%s\" built data: %d reflection capture(s) read, %d linked to the level, %d without a cubemap, %d other entry(s) left out"),
		*FPaths::GetBaseFilename(LevelPath), Result.Captures, Result.CapturesLinked, Result.CapturesWithoutData, Result.LeftOut);

	return Result;
}
