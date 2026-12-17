/* Copyright Reflection Contributors 2024-2026 */

#include "Reflection.h"

/* ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
#if ENGINE_UE4
#if !UE4_23_BELOW
#include "ToolMenus.h"
#endif
#include "LevelEditor.h"
#endif

#include "Http.h"
#include "Modules/Versioning.h"
#include "Modules/Support.h"
#include "Modules/Cloud/MirrorBridge.h"
#include "Importers/Types/World/LevelLightingBuild.h"

#include "Modules/UI/StyleModule.h"
#include "Modules/UI/SupportedAssets/SupportedAssetsTab.h"
#include "Modules/UI/Validation/ValidationTab.h"
#include "Modules/Toolbar/Toolbar.h"
#include "Modules/UI/Settings/BlacklistCustomization.h"
#include "Engine/EngineUtilities.h"

#include "Logging/LogVerbosity.h"
#include "JsonGlobals.h"
#include "Settings/Runtime.h"

#if UE5_1_BEYOND
#include "Editor.h"
#include "Importers/Types/Niagara/NiagaraEmitterImporter.h"
#include "Misc/CoreDelegates.h"
#include "Subsystems/AssetEditorSubsystem.h"
#endif
/* ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */

#ifdef _MSC_VER
#undef GetObject
#endif

void FReflectionModule::StartupModule() {
	LogHttp.SetVerbosity(ELogVerbosity::Error);

	/* Exports are read by asking for fields that may not be there, which is how the reader tells
	 * an absent one from an empty one. Json warns on every miss, so one import can bury the log
	 * in complaints about something working as intended. */
	LogJson.SetVerbosity(ELogVerbosity::NoLogging);

	FRMetadata::Initialize();
	
    /* Initialize plugin style, reload textures */
    FReflectionStyle::Initialize();
    FReflectionStyle::ReloadTextures();

	/* Register tabs, the style has to exist first for their icons */
	FSupportedAssetsTab::Register();

	/* How the blacklist's types and folders are drawn on the settings page */
	FRBlacklistCustomization::Register();

#if ENGINE_UE5
	FValidationTab::Register();
#endif

    /* Register Toolbar */
	Toolbar = NewObject<UReflectionToolbar>();
	Toolbar->AddToRoot();
	
	/* UE4 needs this too, its Register is what puts Reflect in the Content Browser's right click menu */
#if !UE4_23_BELOW
	UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateUObject(Toolbar, &UReflectionToolbar::Register));
#endif

#if ENGINE_UE4
	{
    	const TSharedPtr<FUICommandList> PluginCommands = MakeShareable(new FUICommandList);

    	FLevelEditorModule& LevelEditorModule = FModuleManager::LoadModuleChecked<FLevelEditorModule>("LevelEditor");
    	const TSharedPtr<FExtender> ToolbarExtender = MakeShareable(new FExtender);
    	ToolbarExtender->AddToolBarExtension(
			"Settings",
			EExtensionHook::After,
			PluginCommands,
			FToolBarExtensionDelegate::CreateUObject(Toolbar, &UReflectionToolbar::UE4Register)
		);

    	LevelEditorModule.GetToolBarExtensibilityManager()->AddExtender(ToolbarExtender);
	}
#endif

	/* The Content Browser's right click menu, which isn't a tool menu yet before 4.26 */
#if UE4_25_BELOW
	UReflectionToolbar::RegisterUE4ContextMenus();
#endif
	
	GReflectionVersioning.Update();
	GReflectionRuntime.Update();

	FReflectionSupport::Register();

	/* Mirror's asset browser sends assets here, which the editor has to ask it for */
	FMirrorBridge::Register();

	FLevelLightingBuild::Register();

#if UE5_1_BEYOND
	if (!IsRunningCommandlet()) {
		RegisterNiagaraRepair();
		if (!NiagaraEditorOpen.IsValid()) {
			NiagaraEditorInit = FCoreDelegates::OnPostEngineInit.AddRaw(this, &FReflectionModule::RegisterNiagaraRepair);
		}
	}
#endif
}

#if UE5_1_BEYOND
void FReflectionModule::RegisterNiagaraRepair() {
	if (GEditor == nullptr || NiagaraEditorOpen.IsValid()) return;
	if (UAssetEditorSubsystem* AssetEditor = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()) {
		NiagaraEditorOpen = AssetEditor->OnAssetEditorRequestedOpen().AddStatic(&INiagaraEmitterImporter::RepairSavedScripts);
	}
}
#endif

void FReflectionModule::ShutdownModule() {
	FLevelLightingBuild::Unregister();

#if UE5_1_BEYOND
	FCoreDelegates::OnPostEngineInit.Remove(NiagaraEditorInit);
	if (GEditor != nullptr && NiagaraEditorOpen.IsValid()) {
		if (UAssetEditorSubsystem* AssetEditor = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()) {
			AssetEditor->OnAssetEditorRequestedOpen().Remove(NiagaraEditorOpen);
		}
	}
#endif
	/* Unregister startup callback and tool menus */
#if !UE4_23_BELOW
	UToolMenus::UnRegisterStartupCallback(this);
	UToolMenus::UnregisterOwner(this);
#endif

#if UE4_25_BELOW
	UReflectionToolbar::UnregisterUE4ContextMenus();
#endif

	FSupportedAssetsTab::Unregister();
	FRBlacklistCustomization::Unregister();

#if ENGINE_UE5
	/* The main menu bar entry is owned by the toolbar, not the module */
	if (Toolbar) {
		UToolMenus::UnregisterOwner(Toolbar);
	}

	FValidationTab::Unregister();
#endif

	FReflectionSupport::Unregister();
	FMirrorBridge::Unregister();

	/* Shutdown the plugin style */
	FReflectionStyle::Shutdown();

	if (Toolbar) {
#if UE4_23_BELOW
		if (!GIsRequestingExit) {
#else
		if (!IsEngineExitRequested()) {
#endif
			Toolbar->RemoveFromRoot();
		}
		Toolbar = nullptr;
	}
}

IMPLEMENT_MODULE(FReflectionModule, Reflection)
