
#include "Importers/Types/World/LevelRead.h"

#include "Containers/Export.h"
#include "Containers/ExportContainer.h"
#include "Engine/Compatibility.h"

#if UE4_25_BELOW
#include "AssetRegistryModule.h"
#else
#include "Engine/Compatibility.h" 
#endif
#include "Importers/Constructor/Asset.h"
#include "Importers/Constructor/ImportIssues.h"
#include "Importers/Constructor/Types.h"
#include "Modules/Toolbar/Tools/ImportFromPath.h"
#include "Settings/ReflectionSettings.h"
#include "Settings/SettingsAccess.h"
#include "Utilities/JsonHelpers.h"

#include "Engine/EngineUtilities.h"
#include "Engine/Log.h"
#include "Engine/Package.h"
#include "Utilities/AssetPaths.h"
#include "Importers/Constructor/TypesHelper.h"
#include "Modules/Toolbar/Tools/ImportFromPath.h"
#include "ThumbnailRendering/WorldThumbnailInfo.h"

#include "Editor.h"
#include "Misc/ScopeExit.h"
#include "Engine/Brush.h"
#include "Components/ChildActorComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/ReflectionCaptureComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Level.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/WorldSettings.h"

#if UE5_5_BEYOND

#include "HLOD/HLODSetup.h"
#endif
#include "Engine/LODActor.h"
#include "Engine/HLODProxy.h"

#if !UE4_25_BELOW
#include "HLOD/HLODProxyDesc.h"
#endif
#include "HierarchicalLOD.h"

#include "Importers/Constructor/Importer.h"
#include "Importers/Types/Blueprint/BlueprintImporter.h"
#include "Importers/Types/Blueprint/BlueprintCompile.h"

#include "Engine/LevelScriptActor.h"
#include "Engine/LevelScriptBlueprint.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "UObject/StrongObjectPtr.h"

#include "Importers/Types/World/BuiltDataRead.h"
#include "Importers/Types/World/LevelLightingBuild.h"

static const FName GActorOuter = TEXT("PersistentLevel");

namespace {
	
	FString NamedClass(const FUObjectExport* Export) {
		FString Named = Export->GetString(TEXT("Class"));

		if (Named.Contains(TEXT("'"))) {
			Named.Split(TEXT("'"), nullptr, &Named);
			Named.Split(TEXT("'"), &Named, nullptr);
		}

		return Named;
	}

	bool IsBlueprintMade(const FUObjectExport* Export) {
		return NamedClass(Export).Contains(TEXT("/"));
	}

	FString DecidesClass(const FUObjectExport* Export) {
		if (Export->Has(TEXT("Template"))) {
			const FString Named = Export->GetObject(TEXT("Template")).GetString(TEXT("ObjectName"));

			if (!Named.IsEmpty()) {
				return Named;
			}
		}

		const FString Named = Export->GetString(TEXT("Class"));

		return Named.IsEmpty() ? Export->GetType().ToString() : Named;
	}

	FName NamedExport(const FUObjectJsonValueExport& Reference) {
		FString Named = StripObjectOuter(Reference.GetString(TEXT("ObjectName")));

		int32 Cut = INDEX_NONE;
		for (int32 Index = Named.Len() - 1; Index >= 0 && Cut == INDEX_NONE; Index--) {
			if (Named[Index] == TEXT('.') || Named[Index] == TEXT(':')) Cut = Index;
		}

		if (Cut != INDEX_NONE) Named.RightChopInline(Cut + 1);

		return Named.IsEmpty() ? FName() : FName(*Named);
	}

	FString AssetOfClass(const FUObjectExport* Export) {
		FString Asset = NamedClass(Export);

		Asset.Split(TEXT("."), &Asset, nullptr, ESearchCase::CaseSensitive, ESearchDir::FromEnd);

		return Asset;
	}
}

bool FLevelRead::Handles(const TArray<TSharedPtr<FJsonValue>>& Exports) {
	for (const TSharedPtr<FJsonValue>& Value : Exports) {
		const TSharedPtr<FJsonObject> Export = Value.IsValid() ? Value->AsObject() : nullptr;

		if (!Export.IsValid()) continue;

		{
			FString Type;
			if (Export->TryGetStringField(TEXT("Type"), Type) && Type == TEXT("World")) {
				return true;
			}
		}
	}

	return false;
}

bool FLevelRead::FromCloud(const TArray<TSharedPtr<FJsonValue>>& Exports, const FString& Path, FRLevelReadResult* OutResult) {
	
	if (!ImportTypes::Allowed(TEXT("World"))) {
		FImportIssues::ReportFor(FPaths::GetBaseFilename(Path), Path, TEXT("World"), EImportIssue::Setting,
			TEXT("This type is behind Enable Experiments"),
			TEXT("Reading a level is experimental, and Reflection reads one once Enable Experiments is turned on in its settings."));

		return false;
	}

	FLevelRead Reading;

	const FRLevelReadResult Result = Reading.Read(Exports, Path);

	if (OutResult != nullptr) {
		*OutResult = Result;
	}

	return true;
}

bool FLevelRead::Allows(const FUObjectExport* Export, bool& bOutMayFetch) const {
	const ERLevelActors Wanted = GetSettings()->Level.Actors;

	bOutMayFetch = false;

	switch (Wanted) {
		case ERLevelActors::Everything:
			bOutMayFetch = true;

			return true;

		case ERLevelActors::NoBlueprints:
		case ERLevelActors::StaticMeshesOnly:
			return !IsBlueprintMade(Export);

		case ERLevelActors::HLODsOnly:
			return Export->GetType() == TEXT("LODActor");

		default:
			return false;
	}
}

namespace {
	
	bool Spawnable(const UClass* Class) {
		if (!ClassIsFormed(Class)) return false;

		return !Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated);
	}
}

UClass* FLevelRead::ClassOf(FUObjectExport* Export, const bool bMayFetch, TMap<FString, UClass*>& Known, FRLevelReadResult& Result) const {
	const FString Named = DecidesClass(Export);

	if (UClass** Cached = Known.Find(Named)) {
		return *Cached;
	}

	if (UClass* Standing = Export->GetClass()) {
		Known.Add(Named, Standing);

		return Standing;
	}

	if (!bMayFetch || !IsBlueprintMade(Export)) {
		Known.Add(Named, nullptr);

		return nullptr;
	}

	const FString Asset = AssetOfClass(Export);

	if (Asset.IsEmpty()) {
		Known.Add(Named, nullptr);

		return nullptr;
	}

	if (!TToolImportFromPath::Import(Asset)) {
		FImportIssues::Report(EImportIssue::MissingAsset, TEXT("Couldn't reflect ") + Asset, TEXT("Named as the class of an actor in this level"));
	}

	UClass* Fetched = Export->GetClass();

	Known.Add(Named, Fetched);

	return Fetched;
}

UWorld* FLevelRead::LevelFor(UPackage* Package) const {
	
	if (UWorld* Standing = UWorld::FindWorldInPackage(Package)) {
		int32 Removed = 0;

		TArray<AActor*> Held;

		if (ULevel* Level = Standing->PersistentLevel) {
			Held = Level->Actors;

			TArray<UObject*> Inside;
			GetObjectsWithOuter(Level, Inside, false);

			for (UObject* Object : Inside) {
				AWorldSettings* Extra = Cast<AWorldSettings>(Object);


				if (Extra != nullptr && Extra != Standing->GetWorldSettings()) {
					Held.AddUnique(Extra);

					if (Extra->IsPendingKill()) continue;

					Level->Actors.Remove(Extra);
					Extra->MarkPendingKill();
				}
			}
		}

		/* A sky light or reflection capture waits in the engine's capture queue until it is collected, and
		 * the editor's tick asks its actor for its level while it waits. Moved out of the level, that
		 * actor has none, so these are renamed where they stand rather than into the transient package. */
		TSet<AActor*> Queued;

		for (AActor* Actor : Held) {
			if (Actor == nullptr) continue;

			if (Actor->FindComponentByClass<USkyLightComponent>() != nullptr || Actor->FindComponentByClass<UReflectionCaptureComponent>() != nullptr) {
				Queued.Add(Actor);
			}
		}

		for (AActor* Actor : Held) {

			if (Actor == nullptr || Actor->IsPendingKill() || Actor == Standing->GetWorldSettings() || Actor == Standing->GetDefaultBrush()) continue;

			if (Standing->EditorDestroyActor(Actor, true)) Removed++;
		}

		for (AActor* Actor : Held) {
			if (Actor == nullptr || !Actor->IsPendingKill()) continue;

			UObject* Into = Queued.Contains(Actor) ? Actor->GetOuter() : GetTransientPackage();

			Actor->Rename(*MakeUniqueObjectName(Into, Actor->GetClass()).ToString(), Queued.Contains(Actor) ? nullptr : Into,
				REN_DontCreateRedirectors | REN_NonTransactional | REN_ForceNoResetLoaders | REN_DoNotDirty);
		}

		UE_LOG(LogReflection, Display, TEXT("reading over the level already at \"%s\", %d actor(s) cleared"), *Package->GetName(), Removed);

		return Standing;
	}

	const UWorld::InitializationValues Values = UWorld::InitializationValues()
		.ShouldSimulatePhysics(false)
		.EnableTraceCollision(true)
		.CreateNavigation(false)
		.CreateAISystem(false);

	#if ENGINE_UE5
	
	UWorld* Made = UWorld::CreateWorld(EWorldType::Inactive, false, FName(*FPackageName::GetShortName(Package)),
		Package,  false, ERHIFeatureLevel::Num, &Values);
	#else
	UWorld* Made = UWorld::CreateWorld(EWorldType::Inactive, false, FName(*FPackageName::GetShortName(Package)),
		Package,  false, ERHIFeatureLevel::Num);
	#endif
	
	if (Made != nullptr) {
		
		Made->SetFlags(RF_Public | RF_Standalone);

		if (GEditor != nullptr) GEditor->InitBuilderBrush(Made);

		Made->ThumbnailInfo = NewObject<UWorldThumbnailInfo>(Made, NAME_None, RF_Transactional);
	}

	return Made;
}

void FLevelRead::ReadChildActors(FUObjectExportContainer& Container, const TArray<FUObjectExport*>& Children, FRLevelReadResult& Result) {
	TArray<FUObjectExport*> Waiting = Children;

	const auto HolderOf = [&Container](FUObjectExport* Child) -> UChildActorComponent* {
		const TSharedPtr<FJsonObject> Says = Child->GetProperties();
		const TSharedPtr<FJsonObject>* Within = nullptr;

		if (!Says.IsValid() || !Says->TryGetObjectField(TEXT("ParentComponent"), Within)) return nullptr;

		FUObjectExport* Holding = Container.GetExportByObjectPath(*Within);

		if (Holding == nullptr || !Holding->IsJsonValid()) return nullptr;

		if (UChildActorComponent* Known = Cast<UChildActorComponent>(Holding->Object)) return Known;

		FUObjectExport* Owning = Container.Find(Holding->GetOuter());
		AActor* Owner = Owning != nullptr ? Cast<AActor>(Owning->Object) : nullptr;

		if (Owner == nullptr) return nullptr;

		TInlineComponentArray<UChildActorComponent*> Held;
		Owner->GetComponents(Held);

		for (UChildActorComponent* One : Held) {
			if (One->GetFName() == Holding->GetName()) {
				Holding->Object = One;

				return One;
			}
		}

		return nullptr;
	};

	bool bProgress = true;

	while (Waiting.Num() > 0 && bProgress) {
		bProgress = false;

		for (int32 At = 0; At < Waiting.Num(); At++) {
			FUObjectExport* Child = Waiting[At];
			UChildActorComponent* Holder = HolderOf(Child);

			if (Holder == nullptr) continue;

			Waiting.RemoveAt(At--);
			bProgress = true;

			if (Holder->GetChildActor() == nullptr) Holder->CreateChildActor();

			AActor* Spawned = Holder->GetChildActor();

			if (Spawned == nullptr) {
				Result.Failed++;

				FImportIssues::Report(EImportIssue::Failed, TEXT("A child actor component made nothing"), Child->GetName().ToString());

				continue;
			}

			Child->Object = Spawned;

			GetObjectSerializer()->Parent = Spawned;

			GetObjectSerializer()->DeserializeObjectProperties(RemovePropertiesShared(Child->GetProperties(), {
				"MinDrawDistance",
				"Layers",
				"ResourceType",
				"ParentComponent",
				"RootComponent",
				"BlueprintCreatedComponents"
			}), Spawned);

			if (Spawned->IsPendingKill()) continue;

			Spawned->Modify();
			Spawned->PostEditChange();

			Result.Placed++;
		}
	}

	for (FUObjectExport* Left : Waiting) {
		Result.Failed++;

		FImportIssues::Report(EImportIssue::Failed, TEXT("A child actor's component wasn't found"), Left->GetName().ToString());
	}
}

int32 FLevelRead::RemoveOrphanedChildren(UWorld* World, const TSet<FName>& Listed) const {
	if (World == nullptr || World->PersistentLevel == nullptr) return 0;

	TSet<AActor*> Owned;

	for (AActor* Actor : World->PersistentLevel->Actors) {
		if (Actor == nullptr || Actor->IsPendingKill()) continue;

		TInlineComponentArray<UChildActorComponent*> Holding;
		Actor->GetComponents(Holding);

		for (const UChildActorComponent* One : Holding) {
			if (One->GetChildActor() != nullptr) Owned.Add(One->GetChildActor());
		}
	}

	TArray<AActor*> Strays;

	for (AActor* Actor : World->PersistentLevel->Actors) {
		if (Actor == nullptr || Actor->IsPendingKill() || Owned.Contains(Actor)) continue;

		if (Actor->GetParentComponent() != nullptr) continue;

		if (Actor->GetName().Contains(TEXT("_GEN_VARIABLE_"))) {
			Strays.Add(Actor);

			continue;
		}

		if (Listed.Num() > 0 && !Listed.Contains(Actor->GetFName()) && Actor->GetClass()->ClassGeneratedBy != nullptr) Strays.Add(Actor);
	}

	int32 Removed = 0;

	for (AActor* Stray : Strays) {
		if (!Stray->IsPendingKill() && World->EditorDestroyActor(Stray, true)) Removed++;
	}

	return Removed;
}

int32 FLevelRead::GiveLightingIds(UWorld* World) const {
	if (World == nullptr || World->PersistentLevel == nullptr) return 0;

	TSet<FGuid> Taken;
	int32 Given = 0;

	const auto Give = [&Taken, &Given](FGuid& Id) {
		if (Id.IsValid() && !Taken.Contains(Id)) {
			Taken.Add(Id);

			return false;
		}

		Id = FGuid::NewGuid();
		Taken.Add(Id);
		Given++;

		return true;
	};

	for (AActor* Actor : World->PersistentLevel->Actors) {
		if (Actor == nullptr || Actor->IsPendingKill()) continue;

		TInlineComponentArray<UActorComponent*> Components;
		Actor->GetComponents(Components);

		for (UActorComponent* Component : Components) {
			bool bChanged = false;

			if (UStaticMeshComponent* Mesh = Cast<UStaticMeshComponent>(Component)) {
				for (FStaticMeshComponentLODInfo& Info : Mesh->LODData) {
					bChanged |= Give(Info.MapBuildDataId);
				}
			} else if (UReflectionCaptureComponent* Capture = Cast<UReflectionCaptureComponent>(Component)) {
				bChanged |= Give(Capture->MapBuildDataId);
			}

			if (bChanged) Component->MarkRenderStateDirty();
		}
	}

	return Given;
}

void FLevelRead::ReadWorldSettings(UWorld* World, FUObjectExport* Export) const {
	AWorldSettings* Settings = World != nullptr ? World->GetWorldSettings() : nullptr;

	if (Settings == nullptr) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("The level has no world settings to write onto"));

		return;
	}

	GetObjectSerializer()->Parent = Settings;
	GetObjectSerializer()->DeserializeObjectProperties(Export->GetProperties(), Settings);

	Settings->Modify();
	Settings->PostEditChange();

	UE_LOG(LogReflection, Display, TEXT("world settings read onto \"%s\""), *Settings->GetName());
}

void FLevelRead::SubLevelsNamed(const TArray<TSharedPtr<FJsonValue>>& Exports, FUObjectExport* World, TArray<FString>& OutNamed) {
	
	const auto Named = [&OutNamed](FString Path) {
		if (Path.IsEmpty()) return;

		FString Package;
		Path = Path.Split(TEXT("."), &Package, nullptr, ESearchCase::CaseSensitive, ESearchDir::FromEnd) ? Package : Path;

		if (!Path.IsEmpty()) OutNamed.AddUnique(Path);
	};

	for (const TSharedPtr<FJsonValue>& Value : Exports) {
		const TSharedPtr<FJsonObject> Export = Value.IsValid() ? Value->AsObject() : nullptr;

		if (!Export.IsValid()) continue;

		const TSharedPtr<FJsonObject>* Properties;

		if (!Export->TryGetObjectField(TEXT("Properties"), Properties) || !Properties->IsValid()) continue;

		/* A streaming level says which level it streams, and that is the sub level. The world only
		 * holds references to these, and those are paths into the world's own package. */
		{
			FString Type;

			if (Export->TryGetStringField(TEXT("Type"), Type) && Type.Contains(TEXT("LevelStreaming"))) {
				const TSharedPtr<FJsonObject>* Streams = nullptr;
				FString Asset;

				if ((*Properties)->TryGetObjectField(TEXT("WorldAsset"), Streams) && Streams->IsValid() && (*Streams)->TryGetStringField(TEXT("AssetPathName"), Asset)) {
					Named(Asset);
				} else if ((*Properties)->TryGetStringField(TEXT("PackageNameToLoad"), Asset)) {
					Named(Asset);
				}
			}
		}

		const TArray<TSharedPtr<FJsonValue>>* Worlds;

		if (!(*Properties)->TryGetArrayField(TEXT("AdditionalWorlds"), Worlds)) continue;

		for (const TSharedPtr<FJsonValue>& Each : *Worlds) {
			const TSharedPtr<FJsonObject> Entry = Each.IsValid() ? Each->AsObject() : nullptr;

			if (!Entry.IsValid()) continue;

			FString Asset;

			if (Entry->TryGetStringField(TEXT("AssetPathName"), Asset)) Named(Asset);
		}
	}

	if (World == nullptr || !World->Has(TEXT("StreamingLevels"))) {
		return;
	}

	for (const FUObjectJsonValueExport& Each : World->GetArray(TEXT("StreamingLevels"))) {
		Named(Each.GetString(TEXT("PackageName")));
	}
}

void FLevelRead::ReadHLODSetup(UWorld* World, const TArray<ALODActor*>& Actors) const {
	AWorldSettings* Settings = World != nullptr ? World->GetWorldSettings() : nullptr;

	if (Settings == nullptr || Actors.Num() == 0) return;

	int32 Levels = 0;

	for (const ALODActor* Actor : Actors) {
		if (Actor != nullptr) Levels = FMath::Max(Levels, Actor->LODLevel);
	}

	if (Levels <= 0) return;

	TArray<FHierarchicalSimplification>& Setup = Settings->GetHierarchicalLODSetup();

	if (Setup.Num() >= Levels) return;

	Setup.SetNum(Levels);

	for (const ALODActor* Actor : Actors) {
		if (Actor == nullptr || !Setup.IsValidIndex(Actor->LODLevel - 1)) continue;

		FHierarchicalSimplification& Level = Setup[Actor->LODLevel - 1];

		Level.bUseOverrideDrawDistance = true;
		Level.OverrideDrawDistance = Actor->GetLODDrawDistance();
	}

	Settings->MarkPackageDirty();

	UE_LOG(LogReflection, Display, TEXT("%d HLOD level(s) said on the world settings"), Levels);
}

void FLevelRead::ReadHLODs(UWorld* World, const TArray<ALODActor*>& Actors, FRLevelReadResult& Result) const {

	if (World == nullptr || Actors.Num() == 0) return;

	TSet<UHLODProxy*> Proxies;

	for (const ALODActor* Actor : Actors) {
		if (Actor != nullptr && Actor->GetProxy() != nullptr) Proxies.Add(Actor->GetProxy());
	}

	for (UHLODProxy* Proxy : Proxies) {
		Proxy->SetMap(World);
		Proxy->MarkPackageDirty();
	}

#if !UE4_25_BELOW
	if (!GetDefault<UHierarchicalLODSettings>()->bSaveLODActorsToHLODPackages) {
		return;
	}
#endif

	const FObjectProperty* Held = FindFProperty<FObjectProperty>(ALODActor::StaticClass(), TEXT("ProxyDesc"));
	const FMapProperty* Described = FindFProperty<FMapProperty>(UHLODProxy::StaticClass(), TEXT("HLODActors"));

	if (Held == nullptr || Described == nullptr) return;

	const FObjectProperty* Describes = CastField<FObjectProperty>(Described->KeyProp);
	const FStructProperty* Beside = CastField<FStructProperty>(Described->ValueProp);

	if (Describes == nullptr || Beside == nullptr || Beside->Struct == nullptr) return;

	const FNameProperty* Built = FindFProperty<FNameProperty>(Beside->Struct, TEXT("Key"));

	if (Built == nullptr) return;

	TMap<FName, UObject*> ByKey;

	for (UHLODProxy* Proxy : Proxies) {
		FScriptMapHelper Walk(Described, Described->ContainerPtrToValuePtr<void>(Proxy));

		for (int32 At = 0; At < Walk.GetMaxIndex(); ++At) {
			if (!Walk.IsValidIndex(At)) continue;

			UObject* Desc = Describes->GetObjectPropertyValue(Walk.GetKeyPtr(At));

			if (Desc == nullptr) continue;

			const FName Key = Built->GetPropertyValue_InContainer(Walk.GetValuePtr(At));

			if (!Key.IsNone()) ByKey.Add(Key, Desc);
		}
	}

	TMap<ALODActor*, UObject*> Tie;

	for (ALODActor* Actor : Actors) {
		if (Actor == nullptr || Actor->GetProxy() == nullptr) continue;

		{
			UObject** Standing = ByKey.Find(Actor->GetKey());
			if (Standing != nullptr && *Standing != nullptr) {
				Tie.Add(Actor, *Standing);
			}
		}
	}

	for (bool bSettled = false; !bSettled; ) {
		bSettled = true;

		for (const TPair<ALODActor*, UObject*>& Pair : Tie) {
			bool bStands = true;

			for (AActor* Under : Pair.Key->SubActors) {
				{
					const ALODActor* Below = Cast<ALODActor>(Under);
					if (Below != nullptr && !Tie.Contains(Below)) {
						bStands = false;

						break;
					}
				}
			}

			if (!bStands) {
				Tie.Remove(Pair.Key);

				bSettled = false;

				break;
			}
		}
	}

	for (ALODActor* Actor : Actors) {
		if (Actor == nullptr || Actor->GetProxy() == nullptr) continue;

		UObject** Standing = Tie.Find(Actor);

		if (Standing == nullptr) {
			Result.HLODsUntied++;

			continue;
		}

		Held->SetObjectPropertyValue_InContainer(Actor, *Standing);

		Result.HLODsTied++;
	}

	TSet<UObject*> Claimed;

	for (const TPair<ALODActor*, UObject*>& Pair : Tie) {
		Claimed.Add(Pair.Value);
	}

	for (UHLODProxy* Proxy : Proxies) {
		bool bWhole = true;

		FScriptMapHelper Walk(Described, Described->ContainerPtrToValuePtr<void>(Proxy));

		for (int32 At = 0; At < Walk.GetMaxIndex() && bWhole; ++At) {
			if (!Walk.IsValidIndex(At)) continue;

			UObject* Desc = Describes->GetObjectPropertyValue(Walk.GetKeyPtr(At));

			bWhole = Desc != nullptr && Claimed.Contains(Desc);
		}

		if (!bWhole) {
			FImportIssues::Report(EImportIssue::Data,
				TEXT("The HLOD proxy was left as it came"),
				FString::Printf(TEXT("\"%s\" describes HLOD actors this level could not account for, and writing it back would take their geometry with it."),
					*Proxy->GetName()));

			continue;
		}

#if !UE4_25_BELOW
		Proxy->UpdateHLODDescs(World->PersistentLevel);
#endif

		{
			UPackage* Written = Proxy->GetOutermost();
			if (Written != nullptr && GetSettings()->AssetSettings.SaveAssets) {
				SavePackage(Written);
			}
		}
	}

	UE_LOG(LogReflection, Display, TEXT("%d HLOD actor(s) tied to a description, %d with none, across %d proxy(s)"),
		Result.HLODsTied, Result.HLODsUntied, Proxies.Num());
}

namespace {

	/* Empties a level blueprint read before, so reading the level again lays its script out once */
	void ClearLevelScript(ULevelScriptBlueprint* Blueprint) {
		TArray<UEdGraph*> Graphs;

		Graphs.Append(Blueprint->FunctionGraphs);
		Graphs.Append(Blueprint->MacroGraphs);
		Graphs.Append(Blueprint->DelegateSignatureGraphs);

		Graphs.Remove(nullptr);

		if (Graphs.Num() > 0) {
			FBlueprintEditorUtils::RemoveGraphs(Blueprint, Graphs);
		}

		for (UEdGraph* Page : Blueprint->UbergraphPages) {
			if (Page == nullptr) continue;

			const TArray<UEdGraphNode*> Nodes = Page->Nodes;

			for (UEdGraphNode* Node : Nodes) {
				if (Node != nullptr) FBlueprintEditorUtils::RemoveNode(Blueprint, Node, true);
			}
		}

		Blueprint->NewVariables.Empty();
		Blueprint->Timelines.Empty();
	}
}

bool FLevelRead::ReadLevelBlueprint(UWorld* World, FUObjectExportContainer& Container, FUObjectExport* ScriptActor, const FString& Name) {
	ULevel* Level = World != nullptr ? World->PersistentLevel : nullptr;

	if (Level == nullptr) return false;

	TArray<FString> Wanted = { Name + TEXT("_C") };

	if (ScriptActor != nullptr && ScriptActor->IsJsonValid()) {
		FString Said = NamedClass(ScriptActor);
		FString Leaf;

		if (Said.Split(TEXT("."), nullptr, &Leaf, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) Said = Leaf;

		if (!Said.IsEmpty()) Wanted.AddUnique(Said);
	}

	FUObjectExport* Script = nullptr;

	for (FUObjectExport* Export : Container.Exports) {
		if (!Export->IsJsonValid() || !Export->GetType().ToString().Contains(TEXT("BlueprintGeneratedClass"))) continue;

		if (Wanted.Contains(Export->GetName().ToString())) {
			Script = Export;

			break;
		}
	}

	if (Script == nullptr) {
		UE_LOG(LogReflection, Display, TEXT("\"%s\" was cooked with no level script, so its level blueprint is left as it is"), *Name);

		return false;
	}

	const UClass* Parent = Script->GetClass();

	if (Parent == nullptr || !Parent->IsChildOf(ALevelScriptActor::StaticClass())) {
		FImportIssues::Report(EImportIssue::MissingClass,
			TEXT("The level blueprint was left empty"),
			FString::Printf(TEXT("\"%s\" is the level's script, and the class it is built on (%s) isn't a level script actor this project has."),
				*Script->GetName().ToString(), Parent != nullptr ? *Parent->GetName() : TEXT("nothing")));

		return false;
	}

	ULevelScriptBlueprint* Blueprint = Level->GetLevelScriptBlueprint(false);

	if (Blueprint == nullptr) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("The level wouldn't make a level blueprint"));

		return false;
	}

	ClearLevelScript(Blueprint);

	const TUniquePtr<IBlueprintImporter> Importer = MakeUnique<IBlueprintImporter>();
	const TStrongObjectPtr<UObjectSerializer> KeepSerializer(Importer->GetObjectSerializer());

	Script->Package = World->GetOutermost();

	Importer->LevelScript = Blueprint;
	Importer->Initialize(Script, &Container);

	bool bRead = false;

	try {
		bRead = Importer->Import();
	} catch (const char* Exception) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("Reading the level blueprint threw partway through"), FString(Exception));
	}

	if (!bRead) {
		FImportIssues::Report(EImportIssue::Failed,
			TEXT("The level blueprint couldn't be read"),
			TEXT("Its script was found, and laying it back out stopped before the blueprint compiled. The level's actors were placed all the same."));

		return false;
	}

	Level->OnLevelScriptBlueprintChanged(Blueprint);

	ALevelScriptActor* Actor = World->GetLevelScriptActor(Level);

	if (Actor != nullptr && ScriptActor != nullptr && ScriptActor->IsJsonValid()) {
		ScriptActor->Object = Actor;

		GetObjectSerializer()->Parent = Actor;

		GetObjectSerializer()->DeserializeObjectProperties(RemovePropertiesShared(ScriptActor->GetProperties(), {
			"MinDrawDistance",
			"Layers",
			"ResourceType",
			"RootComponent",
			"InputComponent"
		}), Actor);

		Actor->Modify();
		Actor->PostEditChange();
	}

	Blueprint->MarkPackageDirty();

	UE_LOG(LogReflection, Display, TEXT("\"%s\": level blueprint read from \"%s\", %d function graph(s), %d event graph(s), %d variable(s)"),
		*Name, *Script->GetName().ToString(), Blueprint->FunctionGraphs.Num(), Blueprint->UbergraphPages.Num(), Blueprint->NewVariables.Num());

	return true;
}

/* The levels being read right now, so a level that names one of them as a sub level does not read it again */
static TSet<FString> GLevelsReading;

void FLevelRead::ReadSubLevels(const TArray<FString>& Named, FRLevelReadResult& Result) const {
	for (const FString& Said : Named) {
		const FString Package = ToEditorPackagePath(Said);

		if (Package == Result.Level || GLevelsReading.Contains(Package)) {
			UE_LOG(LogReflection, Display, TEXT("\"%s\" names \"%s\" as a sub level, which is already being read"), *Result.Level, *Package);

			continue;
		}

		if (PackageHoldsAsset(Package)) continue;

		if (TToolImportFromPath::Import(ToCloudPackagePath(Package))) {
			Result.SubLevels++;

			continue;
		}

		Result.MissingSubLevels++;

		FImportIssues::Report(EImportIssue::MissingAsset,
			TEXT("Couldn't read the level ") + FPackageName::GetShortName(Package),
			TEXT("Named at ") + Package);
	}
}

FRLevelReadResult FLevelRead::Read(const TArray<TSharedPtr<FJsonValue>>& Exports, const FString& Path) {
	FRLevelReadResult Result;

	const FRLevelSettings& Options = GetSettings()->Level;

	const FString Name = FPaths::GetBaseFilename(Path);

	FImportIssues::Push(Name, Path, TEXT("World"));

	if (Options.Actors == ERLevelActors::HLODsOnly && !Options.LODActors) {
		FImportIssues::Report(EImportIssue::Setting,
			TEXT("Nothing will be placed"),
			TEXT("The actors setting asks for HLOD actors only and the LOD Actors switch leaves them out, so the two together allow nothing."));
	}

	FString FailureReason;

	UPackage* Package = FAssetUtilities::CreateAssetPackage(Name, Path, FailureReason);

	if (Package == nullptr) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("Couldn't make a package for the level"), FailureReason);
		FImportIssues::Pop();

		return Result;
	}

	UWorld* World = LevelFor(Package);

	if (World == nullptr) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("Couldn't make a level in that package"));
		FImportIssues::Pop();

		return Result;
	}

	if (GEditor != nullptr && World == GEditor->GetEditorWorldContext().World()) {
		FImportIssues::Report(EImportIssue::Failed,
			TEXT("This level is the one open in the editor"),
			TEXT("Open another level first, and read this one again."));

		FImportIssues::Pop();

		return Result;
	}

	SetPackage(Package);

	Result.Level = Package->GetName();

	GLevelsReading.Add(Result.Level);
	ON_SCOPE_EXIT { GLevelsReading.Remove(Result.Level); };

	CreateSerializer();

	FUObjectExportContainer Container(Exports);

	GetObjectSerializer()->Exports = Exports;
	GetObjectSerializer()->GetPropertySerializer()->ExportsContainer = &Container;

	static const TSet<FName> Unreconstructable = { TEXT("Landscape"), TEXT("LandscapeStreamingProxy") };

	TMap<FString, UClass*> Known;

	TArray<TPair<FUObjectExport*, AActor*>> Placed;
	TArray<FUObjectExport*> Children;

	TArray<ALODActor*> HLODs;

	FUObjectExport* WorldExport = nullptr;
	FUObjectExport* LevelExport = nullptr;
	FUObjectExport* WorldSettingsExport = nullptr;
	FUObjectExport* LevelScriptExport = nullptr;

	for (FUObjectExport* Export : Container.Exports) {
		if (!Export->IsJsonValid()) continue;

		if (Export->GetType() == TEXT("World")) WorldExport = Export;
		else if (Export->GetType() == TEXT("Level")) LevelExport = Export;
	}

	FName WorldSettingsNamed;
	FName LevelScriptNamed;

	if (LevelExport != nullptr) {
		const FUObjectJsonValueExport Says = LevelExport->GetPropertiesAsValue();

		WorldSettingsNamed = NamedExport(Says.GetObject(TEXT("WorldSettings")));
		LevelScriptNamed = NamedExport(Says.GetObject(TEXT("LevelScriptActor")));
	}

	for (FUObjectExport* Export : Container.Exports) {
		if (!Export->IsJsonValid()) continue;

		if (Export->GetOuter() != GActorOuter) continue;

		if (Unreconstructable.Contains(Export->GetType())) continue;

		if (Export->GetName().ToString().StartsWith(TEXT("Default__"))) continue;

		if (!LevelScriptNamed.IsNone() && Export->GetName() == LevelScriptNamed) {
			LevelScriptExport = Export;

			continue;
		}

		if (!WorldSettingsNamed.IsNone() && Export->GetName() == WorldSettingsNamed) {
			WorldSettingsExport = Export;

			if (World->GetWorldSettings() != nullptr) Export->Object = World->GetWorldSettings();

			continue;
		}

		{
			const TSharedPtr<FJsonObject> Says = Export->GetProperties();
			const TSharedPtr<FJsonObject>* Within = nullptr;

			if (Says.IsValid() && Says->TryGetObjectField(TEXT("ParentComponent"), Within)) {
				Children.Add(Export);

				continue;
			}
		}

		bool bMayFetch = false;

		if (!Allows(Export, bMayFetch)) {
			Result.LeftOut++;

			continue;
		}

		UClass* ActorClass = ClassOf(Export, bMayFetch, Known, Result);

		if (ActorClass == nullptr) {
			if (IsBlueprintMade(Export)) {
				Result.MissingBlueprints++;

				FImportIssues::Report(EImportIssue::MissingClass, TEXT("No class for ") + NamedClass(Export), TEXT("Actors of it were left out of the level"));
			} else {
				Result.UnusableClasses++;

				FImportIssues::Report(EImportIssue::MissingClass, TEXT("This engine has no ") + NamedClass(Export), TEXT("Actors of it were left out of the level"));
			}

			continue;
		}

		if (!ActorClass->IsChildOf(AActor::StaticClass())) continue;

		if (ActorClass->IsChildOf(AWorldSettings::StaticClass())) {
			if (WorldSettingsExport == nullptr) WorldSettingsExport = Export;

			if (World->GetWorldSettings() != nullptr) Export->Object = World->GetWorldSettings();

			continue;
		}

		if (!Spawnable(ActorClass)) {
			Result.MissingBlueprints++;

			FImportIssues::Report(EImportIssue::MissingClass,
				TEXT("Nothing was made of ") + NamedClass(Export),
				TEXT("Its class is in memory but was never finished, so actors of it were left out rather than spawned."));

			continue;
		}

		if (!Options.LODActors && ActorClass->GetName() == TEXT("LODActor")) {
			Result.LeftOut++;

			continue;
		}

		if (Options.Actors == ERLevelActors::StaticMeshesOnly && !ActorClass->IsChildOf(AStaticMeshActor::StaticClass())) {
			Result.LeftOut++;

			continue;
		}

		FActorSpawnParameters Named;

		Named.Name = Export->GetName();
		
#if !UE4_24_BELOW
		Named.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Requested;
#endif

		AActor* Actor = World->SpawnActor<AActor>(ActorClass, Named);

		if (Actor == nullptr) {
			Result.Failed++;

			FImportIssues::Report(EImportIssue::Failed, TEXT("The level wouldn't take an actor of ") + ActorClass->GetName());

			continue;
		}

		Actor->SetActorLabel(Export->GetName().ToString());

		Export->Object = Actor;

		Placed.Add(TPair<FUObjectExport*, AActor*>(Export, Actor));
	}

	for (const TPair<FUObjectExport*, AActor*>& Pair : Placed) {
		GetObjectSerializer()->Parent = Pair.Value;

		GetObjectSerializer()->DeserializeObjectProperties(RemovePropertiesShared(Pair.Key->GetProperties(), {
			"MinDrawDistance",
			"Layers",
			"ResourceType"
		}), Pair.Value);

		Pair.Value->Modify();
		Pair.Value->PostEditChange();

		if (Pair.Value->GetRootComponent() != nullptr) {
			Pair.Value->GetRootComponent()->ConditionalUpdateComponentToWorld();
		}

		Pair.Value->PostLoad();

		Result.Placed++;

		if (ALODActor* Stand = Cast<ALODActor>(Pair.Value)) {
			HLODs.Add(Stand);
		}
	}

	int32 Owned = 0;

	for (const TPair<FUObjectExport*, AActor*>& Pair : Placed) {
		const FUObjectJsonValueExport Says = Pair.Key->GetPropertiesAsValue();

		if (!Says.Has(TEXT("InstanceComponents"))) continue;

		AActor* Actor = Pair.Value;

		TArray<TPair<UActorComponent*, FUObjectExport*>> Held;

		for (const FUObjectJsonValueExport& Named : Says.GetArray(TEXT("InstanceComponents"))) {
			if (!Named.JsonObject.IsValid() || !Named.Has(TEXT("ObjectName"))) continue;

			FUObjectExport* Export = Container.GetExportByObjectPath(Named);

			if (Export == nullptr || !Export->IsJsonValid()) continue;

			if (Export->Object == nullptr) GetObjectSerializer()->SpawnExport(Export);

			UActorComponent* Component = Cast<UActorComponent>(Export->Object);

			if (Component == nullptr || Component->GetOuter() != Actor) continue;

			Held.Add(TPair<UActorComponent*, FUObjectExport*>(Component, Export));
		}

		Actor->ClearInstanceComponents(false);

		for (const TPair<UActorComponent*, FUObjectExport*>& One : Held) {
			UActorComponent* Component = One.Key;

			GetObjectSerializer()->Parent = Actor;
			GetObjectSerializer()->DeserializeObjectProperties(One.Value->GetProperties(), Component);

			Component->CreationMethod = EComponentCreationMethod::Instance;

			Actor->AddInstanceComponent(Component);

			if (USceneComponent* Scene = Cast<USceneComponent>(Component)) {
				const FUObjectJsonValueExport Its = One.Value->GetPropertiesAsValue();

				USceneComponent* Above = nullptr;

				if (Its.Has(TEXT("AttachParent"))) {
					if (FUObjectExport* Parent = Container.GetExportByObjectPath(Its.GetObject(TEXT("AttachParent")))) {
						if (Parent->Object == nullptr && Parent->IsJsonValid()) GetObjectSerializer()->SpawnExport(Parent);

						Above = Cast<USceneComponent>(Parent->Object);
					}
				}

				if (Above == nullptr && Scene != Actor->GetRootComponent()) Above = Actor->GetRootComponent();

				const FName Socket = Its.Has(TEXT("AttachSocketName")) ? FName(*Its.GetString(TEXT("AttachSocketName"))) : NAME_None;

				if (Above != nullptr && Above != Scene) {
					if (Scene->IsRegistered()) {
						Scene->AttachToComponent(Above, FAttachmentTransformRules::KeepRelativeTransform, Socket);
					} else {
						Scene->SetupAttachment(Above, Socket);
					}
				}
			}

			if (!Component->IsRegistered()) Component->RegisterComponent();

			Owned++;
		}
	}

	if (Owned > 0) {
		UE_LOG(LogReflection, Display, TEXT("\"%s\": %d component(s) added to actors in the level were kept on them"), *Name, Owned);
	}

	for (const TPair<FUObjectExport*, AActor*>& Pair : Placed) {
		TInlineComponentArray<USceneComponent*> Components;
		Pair.Value->GetComponents(Components);

		for (USceneComponent* Component : Components) {
			USceneComponent* Above = Component->GetAttachParent();

			if (Above == nullptr || Above == Component || Above->GetAttachChildren().Contains(Component)) continue;

			Component->AttachToComponent(Above, FAttachmentTransformRules::KeepRelativeTransform, Component->GetAttachSocketName());
		}
	}

	ReadChildActors(Container, Children, Result);

	if (const int32 Given = GiveLightingIds(World)) {
		UE_LOG(LogReflection, Display, TEXT("\"%s\": %d mesh LOD(s) and reflection capture(s) given an id of their own to build lighting into"), *Name, Given);
	}

	TSet<FName> InLevel;

	for (FUObjectExport* Export : Container.Exports) {
		if (Export != nullptr && Export->IsJsonValid() && Export->GetOuter() == GActorOuter) InLevel.Add(Export->GetName());
	}

	if (const int32 Orphans = RemoveOrphanedChildren(World, InLevel)) {
		UE_LOG(LogReflection, Display, TEXT("\"%s\": %d child actor(s) no component held any more were removed"), *Name, Orphans);
	}

	if (Options.WorldSettings && WorldSettingsExport != nullptr) {
		ReadWorldSettings(World, WorldSettingsExport);
	}

	if (Options.LevelBlueprint) {
		Result.bLevelBlueprint = ReadLevelBlueprint(World, Container, LevelScriptExport, Name);
	}

	if (Options.LODActors) {
		ReadHLODSetup(World, HLODs);

		ReadHLODs(World, HLODs, Result);
	}

	TArray<FString> SubLevels;

	if (Options.SubLevels) {
		SubLevelsNamed(Exports, WorldExport, SubLevels);
	}

	if (Result.Missing() > 0 || Result.LeftOut > 0) {
		const int32 Listed = Result.Placed + Result.Missing() + Result.LeftOut;

		FImportIssues::Report(
			Result.Missing() > 0 ? EImportIssue::MissingAsset : EImportIssue::Setting,
			FString::Printf(TEXT("%d of %d actor(s) are not in the level"), Result.Missing() + Result.LeftOut, Listed),
			FString::Printf(TEXT("%d missing a blueprint, %d missing a class, %d the level refused, %d left out by the level settings"),
				Result.MissingBlueprints, Result.UnusableClasses, Result.Failed, Result.LeftOut)
		);
	}

	UE_LOG(LogReflection, Display, TEXT("\"%s\": %d actor(s) placed, %d missing, %d left out, level blueprint %s (actors=%s, sub levels=%s, world settings=%s, lod actors=%s, level blueprint=%s)"),
		*Name, Result.Placed, Result.Missing(), Result.LeftOut,
		Result.bLevelBlueprint ? TEXT("read") : TEXT("not read"),
		*StaticEnum<ERLevelActors>()->GetNameStringByValue(static_cast<int64>(Options.Actors)),
		Options.SubLevels ? TEXT("on") : TEXT("off"),
		Options.WorldSettings ? TEXT("on") : TEXT("off"),
		Options.LODActors ? TEXT("on") : TEXT("off"),
		Options.LevelBlueprint ? TEXT("on") : TEXT("off"));

	for (AActor* Seen : World->PersistentLevel->Actors) {
	}

	FBuiltDataRead::Read(World, Path, Container);

	FLevelLightingBuild::MarkForBuild(World);

	FAssetRegistryModule::AssetCreated(World);

	World->MarkPackageDirty();
	Package->SetDirtyFlag(true);

	BrowseToAsset(World);

	if (GetSettings()->AssetSettings.SaveAssets) {
		SavePackage(Package);
	} else {
		FImportIssues::Report(EImportIssue::Setting,
			TEXT("The level was read but not saved"),
			TEXT("Save Assets is off, and a level has to be on disk before it can be opened."));
	}

	FImportIssues::Pop();

	#if !UE4_26
	if (SubLevels.Num() > 0) {
	#else
	if (SubLevels.Max() != 0) {
	#endif
		ReadSubLevels(SubLevels, Result);

		UE_LOG(LogReflection, Display, TEXT("\"%s\" brings in %d level(s): %d read, %d already here, %d could not be"),
			*Name, SubLevels.Num(), Result.SubLevels, SubLevels.Num() - Result.SubLevels - Result.MissingSubLevels,
			Result.MissingSubLevels);
	}

	return Result;
}
