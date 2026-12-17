#include "Importers/Types/World/LevelLightingBuild.h"

#include "Settings/ReflectionSettings.h"
#include "Settings/SettingsAccess.h"

#include "Engine/Log.h"

#include "Editor.h"
#include "EditorBuildUtils.h"
#include "Engine/World.h"
#include "Misc/App.h"
#include "ShaderCompiler.h"
#include "UObject/MetaData.h"
#include "UObject/Package.h"

const TCHAR* FLevelLightingBuild::Mark = TEXT("ReflectionBuildsLighting");

TWeakObjectPtr<UWorld> FLevelLightingBuild::Waiting;
TWeakObjectPtr<UWorld> FLevelLightingBuild::Building;
float FLevelLightingBuild::Waited = 0.0f;
FDelegateHandle FLevelLightingBuild::Opened;
FDelegateHandle FLevelLightingBuild::Built;

#if ENGINE_UE5
FTSTicker::FDelegateHandle FLevelLightingBuild::Ticking;
#else
FDelegateHandle FLevelLightingBuild::Ticking;
#endif

void FLevelLightingBuild::MarkForBuild(UWorld* World) {
	if (World == nullptr) return;

	UPackage* Package = World->GetOutermost();

	if (Package == nullptr) return;

	if (UMetaData* Data = Package->GetMetaData()) {
		Data->SetValue(World, Mark, TEXT("1"));
	}
}

void FLevelLightingBuild::Register() {
	if (IsRunningCommandlet() || Opened.IsValid()) return;

	Opened = FEditorDelegates::OnMapOpened.AddStatic(&FLevelLightingBuild::OnMapOpened);
	Built = FEditorDelegates::OnLightingBuildSucceeded.AddStatic(&FLevelLightingBuild::OnLightingBuilt);
}

void FLevelLightingBuild::Unregister() {
	FEditorDelegates::OnMapOpened.Remove(Opened);
	FEditorDelegates::OnLightingBuildSucceeded.Remove(Built);

	Opened.Reset();
	Built.Reset();

	if (Ticking.IsValid()) {
#if ENGINE_UE5
		FTSTicker::GetCoreTicker().RemoveTicker(Ticking);
#else
		FTicker::GetCoreTicker().RemoveTicker(Ticking);
#endif

		Ticking.Reset();
	}
}

void FLevelLightingBuild::OnMapOpened(const FString& Filename, bool bAsTemplate) {
	if (bAsTemplate || FApp::IsUnattended() || GEditor == nullptr) return;

	if (!GetSettings()->Level.BuildLighting) return;

	UWorld* World = GEditor->GetEditorWorldContext().World();

	if (World == nullptr) return;

	UPackage* Package = World->GetOutermost();
	UMetaData* Data = Package != nullptr ? Package->GetMetaData() : nullptr;

	if (Data == nullptr || !Data->HasValue(World, Mark)) return;

	Waiting = World;
	Waited = 0.0f;

	if (!Ticking.IsValid()) {
		const FTickerDelegate Delegate = FTickerDelegate::CreateStatic(&FLevelLightingBuild::Wait);

#if ENGINE_UE5
		Ticking = FTSTicker::GetCoreTicker().AddTicker(Delegate, 1.0f);
#else
		Ticking = FTicker::GetCoreTicker().AddTicker(Delegate, 1.0f);
#endif
	}
}

bool FLevelLightingBuild::Wait(float DeltaTime) {
	UWorld* World = Waiting.Get();

	if (World == nullptr || GEditor == nullptr || World != GEditor->GetEditorWorldContext().World()) {
		Waiting.Reset();
		Ticking.Reset();

		return false;
	}

	Waited += DeltaTime;

	const bool bCompiling = GShaderCompilingManager != nullptr && GShaderCompilingManager->GetNumRemainingJobs() > 0;

	if (bCompiling || Waited < 3.0f || GEditor->PlayWorld != nullptr || GEditor->IsLightingBuildCurrentlyRunning()) {
		return true;
	}

	Waiting.Reset();
	Ticking.Reset();

	UE_LOG(LogReflection, Display, TEXT("\"%s\" was read by Reflection and has its lighting built once: %d object(s) and %d reflection capture(s) unbuilt"),
		*World->GetName(), World->NumLightingUnbuiltObjects, World->NumUnbuiltReflectionCaptures);

	Building = World;

	FEditorBuildUtils::EditorBuild(World, FBuildOptions::BuildLighting);

	return false;
}

void FLevelLightingBuild::OnLightingBuilt() {
	UWorld* World = Building.Get();

	Building.Reset();

	if (World == nullptr || GEditor == nullptr || World != GEditor->GetEditorWorldContext().World()) return;

	GEditor->BuildReflectionCaptures(World);

	UPackage* Package = World->GetOutermost();

	if (UMetaData* Data = Package != nullptr ? Package->GetMetaData() : nullptr) {
		Data->RemoveValue(World, Mark);

		Package->MarkPackageDirty();
	}

	UE_LOG(LogReflection, Display, TEXT("\"%s\" lighting and reflection captures built; save the level to keep them"), *World->GetName());
}
