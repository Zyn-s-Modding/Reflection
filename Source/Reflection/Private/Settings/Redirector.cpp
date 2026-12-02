/* Copyright Reflection Contributors 2024-2026 */

#include "Settings/Redirector.h"
#include "Engine/Compatibility.h" /* LeftInline and friends */

#include "Importers/Constructor/Asset.h"
#include "Misc/PackageName.h"
#include "Dom/JsonObject.h"

#include "Settings/ReflectionSettings.h"
#include "Settings/Runtime.h"
#include "Importers/Constructor/Importer.h"
#include "Utilities/AssetPaths.h"

/********* Redirect History ************ */
TMap<FString, FString> FRRedirects::History;

bool FRRedirector::IsEnabled() const {
	bool bIsEnabled = Enable;

	if (!GReflectionRuntime.Profile.Name.IsEmpty()) {
		if (Profiles.Num() > 0 && !Profiles.Contains(GReflectionRuntime.Profile.Name)) {
			bIsEnabled = false;
		}
	}

	return bIsEnabled;
}

void FRRedirects::Clear() {
	History.Empty();
}

static bool ApplyPoint(FString& Path, const FString& From, const FString& To) {
	if (From.IsEmpty()) return false;

	const bool bRooted = From.StartsWith(TEXT("/"));
	const int32 At = bRooted ? (Path.StartsWith(From, ESearchCase::IgnoreCase) ? 0 : INDEX_NONE)
		: Path.Find(From, ESearchCase::IgnoreCase, ESearchDir::FromStart);
	if (At == INDEX_NONE) return false;
	const int32 End = At + From.Len();
	if (bRooted && !From.EndsWith(TEXT("/")) && End < Path.Len()
		&& Path[End] != TEXT('/') && Path[End] != TEXT('.') && Path[End] != TEXT(':')) return false;

	FString Replacement = To;
	FString Suffix = Path.RightChop(End);
	if (bRooted && !Replacement.IsEmpty()) {
		if (Replacement.EndsWith(TEXT("/")) && Suffix.StartsWith(TEXT("/"))) RightChopInline(Suffix, 1);
		else if (From.EndsWith(TEXT("/")) && !Replacement.EndsWith(TEXT("/"))) Replacement += TEXT("/");
	}
	Path = Path.Left(At) + Replacement + Suffix;

	return true;
}

static bool HasOriginalAsset(const FString& Path) {
	if (Path.IsEmpty() || Path.EndsWith(TEXT("/"))) return false;

	const FString Package = FPackageName::ObjectPathToPackageName(Path);
	if (!FPackageName::IsValidLongPackageName(Package)) return false;

	if (const UPackage* InMemory = FindPackage(nullptr, *Package)) {
		TArray<UObject*> Objects;
		GetObjectsWithOuter(InMemory, Objects, false);
		for (const UObject* Object : Objects) {
			if (IsValid(Object) && Object->IsAsset() && !Object->IsA<UObjectRedirector>()) return true;
		}
		if (InMemory->IsFullyLoaded()) return false;
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	TArray<FAssetData> Assets;
	const FName PackageName(*Package);
	Registry.GetAssetsByPackageName(PackageName, Assets, true);
	if (IsEmptyOf(Assets)) {
		FString Filename;
		if (!PackageFileOf(Package, Filename)) return false;
		Registry.ScanFilesSynchronous({Filename});
		Registry.GetAssetsByPackageName(PackageName, Assets, true);
	}
	return Assets.ContainsByPredicate([](const FAssetData& Asset) { return !Asset.IsRedirector(); });
}

/* Whether a property rule is meant for this type, which it is for the one it names and any
 * derived from it */
static bool CoversType(const FRPropertyRedirect& Rule, const UStruct* Type) {
	if (Rule.Type.IsEmpty()) return true;

	for (const UStruct* Each = Type; Each != nullptr; Each = Each->GetSuperStruct()) {
		if (Each->GetName() == Rule.Type) return true;
	}

	return false;
}

/* The first property rule that answers, going through the enabled redirectors in order */
template <typename TPredicate>
static const FRPropertyRedirect* FindPropertyRule(const UStruct* Type, TPredicate Answers) {
	const UReflectionSettings* Settings = GetSettings();

	if (Settings == nullptr || Type == nullptr) return nullptr;

	for (const FRRedirector& Redirect : Settings->Redirectors) {
		if (!Redirect.IsEnabled()) continue;

		for (const FRPropertyRedirect& Rule : Redirect.Properties) {
			if (!Rule.From.IsEmpty() && !Rule.To.IsEmpty() && CoversType(Rule, Type) && Answers(Rule)) {
				return &Rule;
			}
		}
	}

	return nullptr;
}

TSharedPtr<FJsonValue> FRRedirects::RedirectedProperty(const UStruct* Type, const FString& Property, const FJsonObject& Fields) {
	const FRPropertyRedirect* Found = FindPropertyRule(Type, [&Property, &Fields](const FRPropertyRedirect& Rule) {
		return Rule.To == Property && Fields.HasField(Rule.From);
	});

	return Found != nullptr ? Fields.TryGetField(Found->From) : nullptr;
}

bool FRRedirects::PlacesField(const UStruct* Type, const FString& Field) {
	return FindPropertyRule(Type, [Type, &Field](const FRPropertyRedirect& Rule) {
		return Rule.From == Field && Type->FindPropertyByName(FName(*Rule.To)) != nullptr;
	}) != nullptr;
}

void FRRedirects::Redirect(FString& Path, const FString& AlternatePackage) {
	FString Destination = Path;

	const UReflectionSettings* Settings = GetSettings();

	for (const FRRedirector& Redirect : Settings->Redirectors) {
		if (!Redirect.IsEnabled()) continue;

		for (const FRRedirectorPoint& Point : Redirect.Points) {
			ApplyPoint(Destination, Point.From, Point.To);
		}
	}

	/* A run confined to one folder (a commandlet's -onlyunder=) takes in what the game keeps under
	 * a mount this project doesn't have, a game plugin a normal import would create, under that
	 * folder too, and looks for it there. A test import then reaches everything a real one does
	 * without writing anywhere else. Mounts the project has are left to the refusal. */
	if (!FAssetUtilities::OnlyUnder.IsEmpty() && Destination.StartsWith(TEXT("/")) && !FAssetUtilities::IsAllowedDestination(Destination)) {
		const int32 Slash = Destination.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromStart, 1);
		const FString Root = Slash == INDEX_NONE ? Destination + TEXT("/") : Destination.Left(Slash + 1);
		if (Root.Len() > 2 && !PackageMountPointExists(Root)) {
			FString Under = FAssetUtilities::OnlyUnder;
			while (Under.RemoveFromEnd(TEXT("/"))) {}
			Destination = Under + Destination;
		}
	}

	if (Destination.Equals(Path, ESearchCase::CaseSensitive)) return;
	if (Settings->bRedirectOnlyMissingAssets && (HasOriginalAsset(Path) || HasOriginalAsset(AlternatePackage))) return;

	History.Add(Destination, Path);
	Path = MoveTemp(Destination);
}

FRRedirectPreview FRRedirects::Preview(const FString& InPath) {
	FRRedirectPreview Preview;
	Preview.Path = InPath;

	const UReflectionSettings* Settings = GetSettings();

	if (Settings == nullptr) return Preview;

	/* The same order Redirect goes in, since a point works on what the one before it left */
	for (int32 At = 0; At < Settings->Redirectors.Num(); ++At) {
		const FRRedirector& Redirect = Settings->Redirectors[At];

		if (!Redirect.IsEnabled()) continue;

		bool Matched = false;

		for (const FRRedirectorPoint& Point : Redirect.Points) {
			if (ApplyPoint(Preview.Path, Point.From, Point.To)) {
				Matched = true;
			}
		}

		/* Named once however many of its points matched */
		if (Matched) {
			Preview.By.AddUnique(Redirect.GetName());
			Preview.Indices.AddUnique(At);
		}
	}

	if (Preview.Path.Equals(InPath, ESearchCase::CaseSensitive)
		|| (Settings->bRedirectOnlyMissingAssets && HasOriginalAsset(InPath))) {
		return {InPath, {}, {}};
	}

	return Preview;
}

void FRRedirects::Reverse(FString& Path) {
	if (const FString* Original = History.Find(Path)) Path = *Original;
}

FString FRRedirects::RedirectReference(const FString& Reference) {
	FString Path = Reference.TrimStartAndEnd();

	/* Written with its kind in front of it, Class'/Game/A/B.B_C', which is the path in the quotes */
	{
		int32 Quote;
		if (Path.EndsWith(TEXT("'")) && Path.FindChar(TEXT('\''), Quote) && Quote < Path.Len() - 1) {
			Path = Path.Mid(Quote + 1, Path.Len() - Quote - 2);
		}
	}

	if (Path.IsEmpty() || Path == TEXT("None")) return FString();

	/* The cloud's spelling of a project path, which is what older builds write */
	if (!Path.StartsWith(TEXT("/"))) Path = ToEditorPackagePathDirect(Path);

	/* Code is where the build put it. A point matching anywhere in a path would otherwise reach
	 * into the name of a class. */
	if (Path.StartsWith(TEXT("/Script/"))) return Path;

	/* Moved as the package it is in, since the package is what an imported asset is placed by, and
	 * the asset and anything inside it follow along */
	int32 Cut = INDEX_NONE;
	for (int32 At = 0; At < Path.Len(); ++At) {
		if (Path[At] == TEXT('.') || Path[At] == TEXT(':')) {
			Cut = At;
			break;
		}
	}

	FString Package = Cut == INDEX_NONE ? Path : Path.Left(Cut);
	const FString Rest = Cut == INDEX_NONE ? FString() : Path.RightChop(Cut);

	/* An asset named apart from its package is split out into a package of its own when packages
	 * are kept apart, and the redirect asks after that one as well, as it does for a hard reference */
	FString SplitPackage;

	{
		const UReflectionSettings* Settings = GetSettings();
		if (Settings != nullptr && Settings->bRedirectOnlyMissingAssets && Rest.StartsWith(TEXT("."))) {
			const FString Asset = Rest.RightChop(1);

			if (!Asset.IsEmpty() && !Asset.Contains(TEXT(":")) && !Asset.Contains(TEXT(".")) && Asset != FPackageName::GetShortName(Package)) {
				SplitPackage = FPackageName::GetLongPackagePath(Package) / Asset;
			}
		}
	}

	const FString Before = Package;
	Redirect(Package, SplitPackage);

	/* Engine content the engine hasn't got, which comes in under the engine content folder instead.
	 * Where the engine has it, it is the engine's, the same as a hard reference finds it. */
	if (Package.Equals(Before, ESearchCase::CaseSensitive) && FPackageName::IsValidLongPackageName(Package)
		&& FindPackage(nullptr, *Package) == nullptr && !FPackageName::DoesPackageExist(Package)) {
		{
			FString Destination;
			if (FAssetUtilities::TryGetEngineContentDestination(Package, Destination)) {
				Package = Destination;
			}
		}
	}

	return Package + Rest;
}

TArray<FString> FRRedirects::Sources(const FString& Path) {
	TArray<FString> Found;

	const auto Add = [&Found, &Path](const FString& Candidate) {
		if (!Candidate.IsEmpty() && !Candidate.Equals(Path, ESearchCase::IgnoreCase)) Found.AddUnique(Candidate);
	};

	/* What this session moved, which is the answer where there is one */
	if (const FString* Original = History.Find(Path)) Add(*Original);

	/* Each point backwards, in the reverse of the order they are applied in, so a point that
	 * works on what the one before it left is undone first. A point that didn't match is as
	 * likely as one that did, so every path met along the way stays a candidate. */
	if (const UReflectionSettings* Settings = GetSettings()) {
		TArray<FString> Candidates { Path };

		for (int32 At = Settings->Redirectors.Num() - 1; At >= 0; --At) {
			const FRRedirector& Redirect = Settings->Redirectors[At];

			if (!Redirect.IsEnabled()) continue;

			for (int32 PointAt = Redirect.Points.Num() - 1; PointAt >= 0; --PointAt) {
				const FRRedirectorPoint& Point = Redirect.Points[PointAt];

				/* A point that takes something out leaves nothing to say what was there */
				if (Point.To.IsEmpty() || Point.From.IsEmpty()) continue;

				const int32 Known = Candidates.Num();

				for (int32 Index = 0; Index < Known; ++Index) {
					FString Back = Candidates[Index];

					if (ApplyPoint(Back, Point.To, Point.From)) Candidates.AddUnique(Back);
				}
			}
		}

		/* Kept only where the redirect run forwards comes back to Path, which is the check that
		 * a backwards point stood for what the forward one does */
		for (const FString& Candidate : Candidates) {
			if (Preview(Candidate).Path.Equals(Path, ESearchCase::IgnoreCase)) Add(Candidate);
		}
	}

	/* And engine content, which lands in the engine content folder under its own mount. The folder
	 * can be any depth, so each way of cutting the front off is tried and kept where it leads back. */
	TArray<FString> Segments;
	Path.ParseIntoArray(Segments, TEXT("/"));

	for (int32 Cut = 1; Cut < Segments.Num(); ++Cut) {
		const FString Candidate = TEXT("/") + FString::Join(TArray<FString>(Segments.GetData() + Cut, Segments.Num() - Cut), TEXT("/"));

		FString Destination;
		if (FAssetUtilities::TryGetEngineContentDestination(Candidate, Destination) && Destination.Equals(Path, ESearchCase::IgnoreCase)) {
			Add(Candidate);
		}
	}

	return Found;
}
