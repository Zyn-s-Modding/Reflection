/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Constructor/ImportReader.h"
#include "Engine/Compatibility.h" /* LeftInline and friends */

#include "Misc/ScopeExit.h"
#include "UObject/MetaData.h"
#include "UObject/StrongObjectPtr.h"

#include "Importers/Constructor/ImportIssues.h"
#include "Importers/Constructor/Importer.h"
#include "Importers/Constructor/TemplatedImporter.h"
#include "Importers/Constructor/Types.h"
#include "Importers/Types/DataAssetImporter.h"
#include "Importers/Types/Niagara/NiagaraWeightedIntArray.h"
#include "Importers/Types/Texture/TextureImporter.h"
#include "Settings/Runtime.h"
#include "Styling/SlateIconFinder.h"
#include "Importers/Constructor/Asset.h"
#include "Engine/EngineUtilities.h"
#include "Utilities/JsonHelpers.h"
#include "Modules/Cloud/Remote.h"
#include "UObject/UObjectHash.h"
#include "Settings/SettingsAccess.h"
#include "Settings/Blacklist.h"
#include "Settings/Redirector.h"
#include "Importers/Constructor/TypesHelper.h"
#include "Importers/Types/Texture/TextureTypes.h"
#include "Modules/Cloud/Cloud.h"
#include "Modules/Cloud/Prefetch.h"
#include "Utilities/AssetPaths.h"

#if REFLECTION_RIGVM
#include "Engine/ControlRigCompatibility.h"
#endif

namespace {
	/* Every export of this package that one export points at.
	 *
	 * A reference inside a package is written as the package's own path with the index of what it
	 * names on the end, so the index is read straight off it. Anything naming a different package is
	 * somebody else's asset and is fetched rather than ordered around. */
	void ReadSiblings(const TSharedPtr<FJsonValue>& Value, const FString& Package, const int32 Count, TSet<int32>& Out) {
		if (!Value.IsValid()) return;

		if (Value->Type == EJson::Object) {
			const TSharedPtr<FJsonObject> Object = Value->AsObject();

			FString Path;

			if (Object->TryGetStringField(TEXT("ObjectPath"), Path)) {
				FString Named, Index;

				if (Path.Split(TEXT("."), &Named, &Index, ESearchCase::CaseSensitive, ESearchDir::FromEnd)
					&& Named == Package && Index.IsNumeric()) {
					const int32 At = FCString::Atoi(*Index);

					if (At >= 0 && At < Count) Out.Add(At);
				}
			}

			for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Object->Values) {
				ReadSiblings(Pair.Value, Package, Count, Out);
			}

			return;
		}

		if (Value->Type == EJson::Array) {
			for (const TSharedPtr<FJsonValue>& One : Value->AsArray()) {
				ReadSiblings(One, Package, Count, Out);
			}
		}
	}

	/* The order the exports of one package have to be built in.
	 *
	 * A package holding one asset needs none of this. One holding several an HLOD proxy keeps its
	 * mesh, the material that draws it and the texture that material samples, all in the one file
	 * has them pointing at each other, and each becomes an asset of its own here. Built in the order
	 * they happen to be written, a material reaches for a texture that has not been made yet and
	 * comes out without it.
	 *
	 * So whatever an export points at is built before it. Depth first, and a cycle is left in the
	 * order it arrived: two things naming each other cannot both go first, and the pass that fills
	 * references in is not this one. */
	TArray<FUObjectExport*> InDependencyOrder(FUObjectExportContainer* Container) {
		const int32 Count = Container->Exports.Num();

		TArray<FUObjectExport*> Ordered;
		Ordered.Reserve(Count);

		if (Count < 2) {
			Ordered = Container->Exports;

			return Ordered;
		}

		/* The path they are all written under, which is what a reference between them looks like */
		FString Package;

		for (const FUObjectExport* Export : Container->Exports) {
			if (Export->IsJsonValid() && Export->JsonObject->TryGetStringField(TEXT("Package"), Package)) break;
		}

		if (Package.IsEmpty()) {
			Ordered = Container->Exports;

			return Ordered;
		}

		TArray<TSet<int32>> Wants;
		Wants.SetNum(Count);

		for (int32 Index = 0; Index < Count; ++Index) {
			const FUObjectExport* Export = Container->Exports[Index];

			if (!Export->IsJsonValid()) continue;

			ReadSiblings(MakeShared<FJsonValueObject>(Export->JsonObject), Package, Count, Wants[Index]);

			/* Nothing is its own dependency, however it names itself */
			Wants[Index].Remove(Index);
		}

		TArray<uint8> Done;
		Done.SetNumZeroed(Count);

		TArray<int32> Open;

		TFunction<void(int32)> Walk = [&](const int32 Index) {
			/* Already placed, or being placed further up this same walk, which is the cycle */
			if (Done[Index] != 0 || Open.Contains(Index)) return;

			Open.Push(Index);

			for (const int32 Wanted : Wants[Index]) {
				Walk(Wanted);
			}

			Open.Pop();

			Done[Index] = 1;

			Ordered.Add(Container->Exports[Index]);
		};

		for (int32 Index = 0; Index < Count; ++Index) {
			Walk(Index);
		}

		return Ordered;
	}

	/* Every reference in a tree, as the ObjectName and ObjectPath it is written with */
	void CollectReferences(const TSharedPtr<FJsonValue>& Value, TSet<FString>& Seen, TArray<TPair<FString, FString>>& Out) {
		if (!Value.IsValid()) return;

		if (Value->Type == EJson::Object) {
			const TSharedPtr<FJsonObject> Object = Value->AsObject();

			FString Named, Path;

			if (Object->TryGetStringField(TEXT("ObjectName"), Named) && Object->TryGetStringField(TEXT("ObjectPath"), Path)) {
				if (!Seen.Contains(Path + Named)) {
					Seen.Add(Path + Named);
					Out.Emplace(MoveTemp(Named), MoveTemp(Path));
				}

				return;
			}

			for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Object->Values) {
				CollectReferences(Pair.Value, Seen, Out);
			}

			return;
		}

		if (Value->Type == EJson::Array) {
			for (const TSharedPtr<FJsonValue>& One : Value->AsArray()) {
				CollectReferences(One, Seen, Out);
			}
		}
	}

	/* How many of one package's references are worth fetching ahead. A data table can name
	 * thousands, and past a point the import is better off asking as it goes. */
	constexpr int32 MaxPrefetchedReferences = 256;

	/* Has Cloud fetch what this package is going to reach for, while it is being built.
	 *
	 * The same references the import would fetch through ConstructAsset, filtered the way that and
	 * DownloadWrapper filter them: another package's asset, of a type Cloud imports, not blacklisted,
	 * and not one the project already holds. Anything let through that turns out not to be wanted
	 * is only a request wasted, since the answer is simply never taken. */
	TArray<FString> PrefetchReferences(FUObjectExportContainer* Container) {
		const UReflectionSettings* Settings = GetSettings();

		if (!FAssetUtilities::bImportReferences || !Settings->AssetSettings.ImportReferences) return {};

		/* Without it a Cloud path cannot be turned into the editor one it lands at */
		if (GReflectionRuntime.Profile.ProjectName.IsEmpty()) return {};

		/* Asked the way ConstructAsset asks before fetching anything */
		if (!IsRunningCommandlet() && !Cloud::Status::IsOpened()) return {};

		FString Package;

		for (const FUObjectExport* Export : Container->Exports) {
			if (Export->IsJsonValid() && Export->JsonObject->TryGetStringField(TEXT("Package"), Package)) break;
		}

		TSet<FString> Seen;
		TArray<TPair<FString, FString>> References;

		for (const FUObjectExport* Export : Container->Exports) {
			if (Export->IsJsonValid()) {
				CollectReferences(MakeShared<FJsonValueObject>(Export->JsonObject), Seen, References);
			}
		}

		TSet<FString> Queued;
		TArray<FString> Paths;

		for (const TPair<FString, FString>& Reference : References) {
			if (Paths.Num() >= MaxPrefetchedReferences) break;

			FString Type, Name;

			if (!Reference.Key.Split(TEXT("'"), &Type, &Name)) continue;

			Name.ReplaceInline(TEXT("'"), TEXT(""));

			/* Something inside a package rather than the asset it holds, which is reached through
			 * the asset if at all */
			if (Type.IsEmpty() || Name.IsEmpty() || Name.Contains(TEXT(":"))) continue;
			if (Type == TEXT("WidgetBlueprintGeneratedClass")) continue;

			FString Within = Reference.Value;
			Reference.Value.Split(TEXT("."), &Within, nullptr);

			/* This package's own, compiled into the build, or the engine's */
			if (Within.IsEmpty() || Within == Package) continue;
			if (Within.StartsWith(TEXT("/Script/")) || Within.StartsWith(TEXT("Engine/")) || Within.StartsWith(TEXT("/Engine/"))) continue;

			if (!CanImport(Type, true) && !FTextureTypes::IsSupported(Type)) continue;

			const FString Direct = ToEditorPackagePathDirect(Within);

			if (Direct.StartsWith(TEXT("/Engine/")) || Direct.StartsWith(TEXT("/Script/"))) continue;

			/* Where it lands, asked without recording a redirect for a path nothing has fetched */
			const FRRedirectPreview Landing = FRRedirects::Preview(Direct);
			const FString Lands = Landing.Moved() ? Landing.Path : Direct;

			const bool bReflectAnyway = Settings->AssetSettings.Texture.ReflectExistingTextures && Type == TEXT("Texture2D");

			if (!bReflectAnyway && PackageHoldsAsset(Lands)) continue;

			/* Spelled the way DownloadWrapper asks for it */
			const FString Asked = Direct + TEXT(".") + Name;

			if (FRBlacklist::IsBlacklisted(Type, Asked) || FRBlacklist::IsPathBlacklisted(Lands)) continue;
			if (Queued.Contains(Direct)) continue;

			Queued.Add(Direct);
			Paths.Add(Asked);
		}

		return FCloudPrefetch::QueueReferences(Paths);
	}

	/* Lets go of whatever this import queued and never reached, once it is done */
	struct FReferencePrefetch {
		TArray<FString> Keys;

		~FReferencePrefetch() {
			if (Keys.Num() > 0) FCloudPrefetch::Forget(Keys);
		}
	};
}

TArray<FString> IImportReader::PrefetchReferencesOf(FUObjectExportContainer* Container) {
	return Container != nullptr ? PrefetchReferences(Container) : TArray<FString>();
}

bool IImportReader::ReadExportsAndImport(const TArray<TSharedPtr<FJsonValue>>& Exports, const FString& File, IImporter*& OutImporter, const bool HideNotifications, bool bUseRelativePath) {
	/* Importers resolve references through the Cloud while they deserialize, and those requests
	 * have nowhere to put a callback, so they get waited on. The scope is what keeps the editor
	 * drawn and cancellable for as long as this import needs the Cloud. */
	const FBlockingRequestScope BlockingScope(FText::Format(
		NSLOCTEXT("Reflection", "CloudImporting", "Reflecting {0}"),
		FText::FromString(FPaths::GetCleanFilename(File))
	));

	/* One import, however many references it reaches through */
	const FAssetUtilities::FRunScope RunScope;

	FUObjectExportContainer* Container = new FUObjectExportContainer(Exports);
	FNiagaraWeightedIntArray::Prepare(*Container);

	/* What this package reaches for is fetched while it is built, rather than one at a time as each
	 * reference is reached. The scope lets go of anything the run never takes. */
	const FCloudPrefetch::FScope PrefetchScope;
	const FReferencePrefetch References { PrefetchReferences(Container) };

	const bool IsBlueprint = Container->FindByType(FString("BlueprintGeneratedClass"))->IsJsonValid();
	
	bool bAnyImportAttempted = false;
	for (FUObjectExport* Export : InDependencyOrder(Container)) {
		if (IsBlueprint) {
			if (Export->GetType() != "BlueprintGeneratedClass") continue;
		}
		
		if (IImporter* Importer = ReadExportAndImport(Container, Export, File, HideNotifications, bUseRelativePath, &bAnyImportAttempted)) OutImporter = Importer;
	}

	/* Nothing matched. Every export gets offered to the reader and most of them are subobjects with
	 * no importer of their own, so this is only worth saying once the whole package has been walked
	 * and come to nothing: otherwise the run counts a file it did not import as one it did. */
	if (OutImporter == nullptr && bAnyImportAttempted) return false;

	/* A redirector the game left where an asset used to be, after the asset moved. What it points
	 * to is the asset that was asked for, so that is what is imported, and the move is said. A
	 * chain of them is followed a few steps and no further. */
	if (OutImporter == nullptr) {
		static int32 Followed = 0;
		const FUObjectExport* Redirector = Container->FindByType(FString("ObjectRedirector"));
		const TSharedPtr<FJsonObject>* Destination = nullptr;
		FString Target;
		if (Redirector->IsJsonValid() && Redirector->JsonObject->TryGetObjectField(TEXT("DestinationObject"), Destination)
			&& (*Destination)->TryGetStringField(TEXT("ObjectPath"), Target) && !Target.IsEmpty() && Followed < 4) {
			/* "/Mount/Path/Asset.113": the number is the export index, not part of the package */
			FString Package = Target;
			{
				int32 Dot;
				if (Package.FindLastChar(TEXT('.'), Dot) && Package.Mid(Dot + 1).IsNumeric()) LeftInline(Package, Dot);
			}
			const TSharedPtr<FJsonObject> Response = Cloud::Export::GetRawBlocking(Package);
			const TArray<TSharedPtr<FJsonValue>>* Moved = nullptr;
			if (Response.IsValid() && Response->TryGetArrayField(TEXT("exports"), Moved) && Moved->Num() > 0) {
				FImportIssues::ReportFor(FPaths::GetBaseFilename(File), File, TEXT("ObjectRedirector"), EImportIssue::Data,
					TEXT("The asset moved in the game, and what it moved to was imported"),
					FString::Printf(TEXT("\"%s\" is a redirector to \"%s\""), *File, *Package));
				++Followed;
				ON_SCOPE_EXIT { --Followed; };
				return ReadExportsAndImport(*Moved, Package, OutImporter, HideNotifications, bUseRelativePath);
			}
		}
	}

	if (OutImporter == nullptr) {
		const FString Name = FPaths::GetBaseFilename(File);

		FString Type;

		for (FUObjectExport* Export : Container->Exports) {
			const FString ExportType = Export->GetType().ToString();

			if (ExportType.IsEmpty()) continue;

			const FString ExportName = Export->GetName().ToString();

			/* The one named after the package is the asset; anything else is a part of it. A
			 * blueprint's class carries a _C the package it lives in does not. */
			if (ExportName == Name || ExportName == Name + TEXT("_C")) {
				Type = ExportType;

				break;
			}

			if (Type.IsEmpty()) Type = ExportType;
		}

		/* Turned away by the blacklist, which is a setting and not a missing importer */
		FString Blacklisted;

		if (FRBlacklist::IsBlacklisted(Type, File, Name, nullptr, &Blacklisted)) {
			FImportIssues::ReportFor(Name, File, Type, EImportIssue::Setting, TEXT("Blacklisted"),
				Blacklisted + TEXT(". Take it off the blacklist in the settings to reflect it."));

			return false;
		}

		/* An importer switched off rather than absent. It reads the same from here and is not the
		 * same thing at all, so it is worth saying which of the two happened. */
		if (ImportTypes::Experimental.Contains(Type) && !GetSettings()->EnableExperiments) {
			FImportIssues::ReportFor(Name, File, Type, EImportIssue::Setting,
				TEXT("This type is behind Enable Experiments"),
				FString::Printf(
					TEXT("'%s' is a %s, which Reflection imports once Enable Experiments is turned on in its settings."),
					*Name, *Type)
			);

			return false;
		}

		FImportIssues::ReportFor(Name, File, Type, EImportIssue::MissingClass,
			FString::Printf(TEXT("Nothing here that can be imported")),
			FString::Printf(
				TEXT("'%s' is a %s, and this build has no importer for one. The file was read and nothing was made from it."),
				*Name, Type.IsEmpty() ? TEXT("type it doesn't recognise") : *Type)
		);

		return false;
	}

	return true;
}

IImporter* IImportReader::ReadExportAndImport(FUObjectExportContainer* Container, FUObjectExport* Export, FString File, const bool HideNotifications, bool bUseRelativePath, bool* bImportAttempted) {
	const FString Type = Export->GetType().ToString();
	FString Name = Export->GetName().ToString();

	const bool IsBlueprint = Type.Contains("BlueprintGeneratedClass");

	/* BlueprintGeneratedClass is post-fixed with _C */
	if (IsBlueprint) {
		Name.Split("_C", &Name, nullptr, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
	}

	/* A font's faces are part of the font.
	 *
	 * A face kept inside a font is a subobject of it, and the font's own import builds it along with
	 * everything else it holds: DeserializeExports runs before a single property is read. Offered
	 * here as well it comes out a second time, beside the font, under a name the game never cooked
	 * and so with no typeface to fill it from.
	 *
	 * Skipped before the package is made rather than refused afterwards, since the package is made
	 * whether the importer wants it or not and an empty one left behind shows as a folder.
	 *
	 * Said of font faces rather than of subobjects at large, deliberately. Plenty is held this way
	 * an offline font holds its texture pages exactly so and those are built here today, with
	 * their contents fetched as they are. Nothing would rebuild them if this stopped offering them,
	 * and what came out instead would be the empty subobject this went to the trouble of curing. */
	/* A Niagara script kept inside something is part of it in the same way.
	 *
	 * An emitter owns the five scripts it runs and a system the two it runs, and they only mean
	 * anything as its subobjects: the emitter's own import makes them and hangs them off the
	 * version it exposes. Offered here as well they come out again as assets of their own, in
	 * packages beside the emitter, and the emitter is then left holding nothing where its scripts
	 * should be. Its PostLoad reads straight through those and takes the editor with it.
	 *
	 * A module or function script is a package of its own and has no outer here, so it still
	 * arrives the ordinary way.
	 *
	 * So is an emitter kept inside another. An emitter that was made from a second one keeps a
	 * copy of what it was made from under itself, and that copy is the same shape as any emitter,
	 * so offered here it is taken as an asset and everything the outer one is made of is built
	 * under the copy instead. The outer emitter then comes out with no scripts, no renderers and
	 * no graph source, and its PostLoad reads through the last of those. */
	static const TArray<FString> HeldByTheirOuter = {
		TEXT("FontFace"), TEXT("NiagaraScript"), TEXT("NiagaraEmitter"), TEXT("NiagaraParameterCollectionInstance")
	};

	if (HeldByTheirOuter.Contains(Type) && Container->Find(Export->GetOuter())->IsJsonValid()) {
		return nullptr;
	}

	const UClass* Class = FindClassByType(Type);

#if REFLECTION_RIGVM
	/* A curve mapping drawn as a rig does not need the class the game kept it in.
	 *
	 * That class comes with a plugin an engine may not have, and where it is missing there is
	 * nothing here to hold the asset. What the mapping is being turned into needs none of it: the
	 * expressions come from the Cloud and what they are drawn into is a rig. So the rig's own class
	 * stands in and the import goes ahead. */
	if (Class == nullptr && Type == TEXT("CurveExpressionsDataAsset") && ImportsCurveMappingAsRig()) {
		Class = UControlRigBlueprint::StaticClass();
	}
#endif

	if (Class == nullptr) return nullptr;

	/* The one named after the file is the asset; anything else in it is a part of it */
	const bool IsMainAsset = Name == FPaths::GetBaseFilename(File);

	/* Check if this export can be imported */
	const bool InheritsDataAsset = Class->IsChildOf(UDataAsset::StaticClass());

	/* A data asset kept inside the file's asset is part of it, not an asset of its own.
	 *
	 * A sound cue template keeps its project defaults this way. Offered here it passes as a data
	 * asset, is built first since the cue names it, and lands in the package as the asset, so the
	 * package opens to a settings object and the cue itself is nowhere. */
	if (InheritsDataAsset && !IsMainAsset) {
		FUObjectExport* Outer = Container->Find(Export->GetOuter());

		if (Outer->IsJsonValid() && Outer->GetName().ToString() == FPaths::GetBaseFilename(File)) {
			return nullptr;
		}
	}

	/* Only the file's own asset falls back to what its class derives from; a part of it that no
	 * importer names stays with whatever builds the asset it belongs to. */
	const bool Importable = CanImport(Type, false, Class);
	const FImporterFactoryDelegate* AncestorFactory = !Importable && IsMainAsset ? FindFactoryForClassAncestor(Class) : nullptr;

	if (!Importable && AncestorFactory == nullptr) return nullptr;

	/* Turned away before the package is made, since it is made whether the importer wants it or not
	 * and an empty one left behind shows as a folder. Asked of what would actually be built, so a
	 * part nothing imports on its own is never named as skipped. */
	FString Blacklisted;

	if (FRBlacklist::IsBlacklisted(Type, File, Name, Class, &Blacklisted)) {
		UE_LOG(LogReflection, Log, TEXT("Not reflecting \"%s\" (%s): %s"), *Name, *Type, *Blacklisted);

		return nullptr;
	}

	if (bUseRelativePath) {
		/* Convert from relative path to full path */
		if (FPaths::IsRelative(File)) File = FPaths::ConvertRelativePathToFull(File);
	}

	/* Named for the file it came in, or for itself where they are being split apart */
	const FString PackageName = GetSettings()->AssetSettings.PackagedAssets == ERPackagedAssets::Separate
		? Name
		: FPaths::GetBaseFilename(File);

	FString FailureReason;
	UPackage* LocalPackage = FAssetUtilities::CreateAssetPackage(PackageName, File, FailureReason);

	if (LocalPackage == nullptr) {
		/* Try fixing our Export Directory Settings using the provided File directory if local package not found */
        UReflectionSettings* PluginSettings = GetSettings();

		GReflectionRuntime.Update();
		LocalPackage = FAssetUtilities::CreateAssetPackage(Name, File, FailureReason);

		if (LocalPackage == nullptr) {
			FString ExportDirectoryCache = GReflectionRuntime.ExportDirectory.Path;
		
			{
				FString DirectoryPathFix;
				if (File.Split(TEXT("Output/Exports/"), &DirectoryPathFix, nullptr, ESearchCase::IgnoreCase, ESearchDir::FromEnd)) {
					DirectoryPathFix = DirectoryPathFix + TEXT("Output/Exports");

					GReflectionRuntime.ExportDirectory.Path = DirectoryPathFix;
					SavePluginSettings(PluginSettings);

					/* Retry creating the asset package */
					LocalPackage = FAssetUtilities::CreateAssetPackage(Name, File, FailureReason);

					/* Undo the change if unsuccessful */
					if (LocalPackage == nullptr) {
						GReflectionRuntime.ExportDirectory.Path = ExportDirectoryCache;

						SavePluginSettings(PluginSettings);
					}
				}
			}
		}
	}

	if (LocalPackage == nullptr) {
		FImportIssues::ReportFor(Name, FString(), Type, EImportIssue::Failed, TEXT("Couldn't create a package for this asset"), FailureReason);

		/* It was an importer that was found and a package that was not. Left unmarked the caller
		 * takes this for no importer existing and adds a Missing Class on top of the real reason. */
		if (bImportAttempted != nullptr) *bImportAttempted = true;

		return nullptr;
	}

	/* Importer ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
	IImporter* Importer = nullptr;
	
	/* Try to find the importer using a factory delegate */
	if (const FImporterFactoryDelegate* Factory = FindFactoryForAssetType(Type)) {
		Importer = (*Factory)();
	}

	/* If it inherits DataAsset, use the data asset importer */
	if (Importer == nullptr && InheritsDataAsset) {
		Importer = new IDataAssetImporter();
	}

	/* A game class deriving from an asset type something imports, built by that importer */
	if (Importer == nullptr && AncestorFactory != nullptr) {
		Importer = (*AncestorFactory)();
	}

	/* By default, (with no existing importer) use the templated importer with the asset class. */
	if (Importer == nullptr) {
		Importer = new ITemplatedImporter<UObject>();
	}

	Export->Package = LocalPackage;
	// Importers are native objects. Keep their serializers alive while nested imports compile assets and collect garbage.
	const TStrongObjectPtr<UObjectSerializer> KeepSerializer(Importer->GetObjectSerializer());
	Importer->Initialize(Export, Container);
	if (bImportAttempted != nullptr) *bImportAttempted = true;

	/* Everything the import reports from here on belongs to this asset, including its references */
	const FImportIssueScope IssueScope(Name, LocalPackage->GetName(), Type);

	/* Import the asset ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
	bool Successful = false; {
		/* Known to be half built for as long as its importer runs (see FAssetUtilities::PackagesInFlight) */
		const FName InFlight = LocalPackage->GetFName();
		FAssetUtilities::PackagesInFlight.Add(InFlight);
		ON_SCOPE_EXIT { FAssetUtilities::PackagesInFlight.RemoveSingle(InFlight); };

		try {
			Successful = Importer->Import();
		} catch (const char* Exception) {
			UE_LOG(LogReflection, Error, TEXT("Importer exception: %s"), *FString(Exception));

			FImportIssues::Report(EImportIssue::Failed, TEXT("The importer threw partway through"), FString(Exception));
		}
	}

	if (!Successful) {
		FImportIssues::Report(EImportIssue::Failed, TEXT("The importer couldn't build this asset"));

		/* The package is made before the importer runs, so an import that builds nothing leaves an
		 * empty one behind and the Content Browser shows the folder it would have lived in.
		 *
		 * Only where it is empty. A package kept together is built by several passes through here,
		 * and one of them failing says nothing about the ones that worked: throwing the package away
		 * then would take everything already in it along with the failure. */
		TArray<UObject*> Held;
		GetObjectsWithOuter(LocalPackage, Held, false);

		/* Every package carries one of these built or not, so counting them keeps the empty one */
		int32 Built = 0;

		for (const UObject* One : Held) {
			if (One == nullptr) continue;

#if !UE5_6_BEYOND
			if (One->IsA<UMetaData>()) continue;
#endif

			Built++;
		}

		/* a package already condemned, and the asset is collected out from under the save. Decided by what
		 * is left in the package: an importer that gives up has usually moved the asset out on the way,
		 * leaving an export naming nothing and a package saved with PKG_ContainsNoAsset. */
		if (Built == 0) {
			LocalPackage->SetDirtyFlag(false);
		}
	}

	if (!Successful && Importer->GetAsset() == nullptr) return nullptr;

	if (HideNotifications) {
		return Importer;
	}

	FString ClassIconType = Type;

	if (Type.Contains("GeneratedClass")) {
		Type.Split("GeneratedClass", &ClassIconType, nullptr);
	}

	/* Failures are on the Reflection Errors window rather than on a notification that expires */
	if (Successful) {
		UE_LOG(LogReflection, Log, TEXT("Successfully reflected \"%s\" as \"%s\""), *Name, *Type);

		AppendNotification(
			FText::FromString("Reflected: " + Name),
			FText::FromString(Type),
			2.0f,
			FSlateIconFinder::FindCustomIconBrushForClass(FindObject<UClass>(nullptr, *("/Script/Engine." + ClassIconType)), TEXT("ClassThumbnail")),
			SNotificationItem::CS_Success,
			false,
			350.0f
		);
	}

	return Importer;
}

IImporter* IImportReader::ImportReference(const FString& File) {
	FString FilePath = File;
	if (FilePath.Contains("\\")) {
		FilePath = File.Replace(TEXT("\\"), TEXT("/"));
	}
	
	TArray<TSharedPtr<FJsonValue>> DataObjects; {
		DeserializeJSON(FilePath, DataObjects);
	}

	IImporter* Importer = nullptr;
	ReadExportsAndImport(DataObjects, FilePath, Importer);
	
	return Importer;
}
