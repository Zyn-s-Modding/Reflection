/* Copyright Reflection Contributors 2024-2026 */

#include "CoreMinimal.h"
#include "Misc/Parse.h"
#include "Misc/PackageName.h"
#include "Serialization/ArchiveUObject.h"
#include "UObject/LazyObjectPtr.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPtr.h"
#include "UObject/UObjectHash.h"
#include "Engine/Compatibility.h" /* the asset registry, from wherever this engine keeps it */

#include "Importers/Constructor/Importer.h"
#include "Settings/Redirector.h"

DECLARE_LOG_CATEGORY_CLASS(LogReflectReferences, Log, All);

/* Named rather than anonymous: a unity build puts this beside other files' anonymous namespaces */
namespace ReflectReferenceCheck {
	/* Everything a package's objects point at outside it, read off the objects the way a save reads
	 * them, so a reference held in a struct, an array, a map key or an instanced object is met the
	 * same as one held outright */
	class FReferenceLister final : public FArchiveUObject {
	public:
		explicit FReferenceLister(const UPackage* InPackage) : Package(InPackage) {
			SetIsSaving(true);
			SetIsPersistent(true);
			ArIsObjectReferenceCollector = true;
			ArShouldSkipBulkData = true;
		}

		virtual FArchive& operator<<(UObject*& Object) override {
			if (Object != nullptr && Object != Package && !Object->IsIn(Package)) Hard.Add(Object->GetPathName());

			return *this;
		}

#if !UE4_21_BELOW
		virtual FArchive& operator<<(FObjectPtr& Value) override {
			UObject* Object = Value.Get();

			return *this << Object;
		}
#endif

		virtual FArchive& operator<<(FWeakObjectPtr& Value) override {
			UObject* Object = Value.Get();

			return *this << Object;
		}

		virtual FArchive& operator<<(FLazyObjectPtr& Value) override {
			UObject* Object = Value.Get();

			return *this << Object;
		}

		virtual FArchive& operator<<(FSoftObjectPath& Value) override {
			if (!Value.IsNull()) Soft.Add(Value.ToString());

			return *this;
		}

		virtual FArchive& operator<<(FSoftObjectPtr& Value) override {
			FSoftObjectPath Path = Value.ToSoftObjectPath();

			return *this << Path;
		}

		virtual FString GetArchiveName() const override { return TEXT("FReferenceLister"); }

		TSet<FString> Hard;
		TSet<FString> Soft;

	private:
		const UPackage* Package;
	};

	/* Somewhere content is kept, as opposed to code, memory or nothing */
	bool IsContent(const FString& PackageName) {
		return FPackageName::IsValidLongPackageName(PackageName)
			&& !PackageName.StartsWith(TEXT("/Script/"))
			&& !PackageName.StartsWith(TEXT("/Memory/"))
			&& !PackageName.StartsWith(TEXT("/Temp/"));
	}

	struct FTally {
		int32 Packages = 0;
		int32 References = 0;
		int32 Unredirected = 0;
		int32 Missing = 0;
	};

	/* One reference, said out loud where a redirect would still move it or there is nothing there */
	void CheckOne(const FString& Owner, const FString& Kind, const FString& Reference, FTally& Tally) {
		const FString PackageName = FPackageName::ObjectPathToPackageName(Reference);

		if (!IsContent(PackageName)) return;

		Tally.References++;

		const FRRedirectPreview Preview = FRRedirects::Preview(PackageName);

		if (Preview.Moved()) {
			Tally.Unredirected++;

			FString Filename;
			const bool bLanded = FindPackage(nullptr, *Preview.Path) != nullptr || PackageFileOf(Preview.Path, Filename);

			UE_LOG(LogReflectReferences, Warning, TEXT("UNREDIRECTED %s: %s reference to \"%s\" should be \"%s\"%s"),
				*Owner, *Kind, *Reference, *Preview.Path, bLanded ? TEXT(" (which is there)") : TEXT(" (which isn't there either)"));

			return;
		}

		FString Filename;

		if (FindPackage(nullptr, *PackageName) == nullptr && !PackageFileOf(PackageName, Filename)) {
			Tally.Missing++;

			UE_LOG(LogReflectReferences, Warning, TEXT("MISSING %s: %s reference to \"%s\", and there is nothing there"),
				*Owner, *Kind, *Reference);
		}
	}

	void CheckPackage(UPackage* Package, FTally& Tally) {
		if (Package == nullptr) return;

		Tally.Packages++;

		TArray<UObject*> Held;
		GetObjectsWithOuter(Package, Held, true);

		FReferenceLister Lister(Package);

		for (UObject* Object : Held) {
			if (Object == nullptr || Object->HasAnyFlags(RF_Transient)) continue;

			Object->Serialize(Lister);
		}

		const FString Owner = Package->GetName();

		for (const FString& Reference : Lister.Hard) CheckOne(Owner, TEXT("hard"), Reference, Tally);
		for (const FString& Reference : Lister.Soft) CheckOne(Owner, TEXT("soft"), Reference, Tally);
	}

	void Report(const FTally& Tally) {
		UE_LOG(LogReflectReferences, Display, TEXT("REFCHECK %d package(s), %d reference(s): %d unredirected, %d to nothing"),
			Tally.Packages, Tally.References, Tally.Unredirected, Tally.Missing);
	}
}

/* Every reference held by each of these packages, checked against the redirects: see RunReferenceCheck */
void ReportPackageReferences(const TArray<FString>& PackageNames) {
	ReflectReferenceCheck::FTally Tally;

	for (const FString& Name : PackageNames) {
		UPackage* Package = FindPackage(nullptr, *Name);

		if (Package == nullptr) Package = LoadPackage(nullptr, *Name, LOAD_None);

		ReflectReferenceCheck::CheckPackage(Package, Tally);
	}

	ReflectReferenceCheck::Report(Tally);
}

/* -refcheck=/Mount/Folder or /Mount/Folder/Package: loads each package there and says which of the
 * references it holds a redirect would still move, and which point at nothing at all. Nothing is
 * imported or saved. */
bool RunReferenceCheck(const FString& Params, int32& OutResult) {
	FString Root;
	FString Importing;

	/* With -path it is the import's own packages that are checked, once the import is done */
	if (!FParse::Value(*Params, TEXT("refcheck="), Root) || Root.IsEmpty() || FParse::Value(*Params, TEXT("path="), Importing)) {
		return false;
	}

	while (Root.Len() > 1 && Root.RemoveFromEnd(TEXT("/"))) {}

	TArray<FString> Names;

	FString Filename;

	if (PackageFileOf(Root, Filename)) {
		Names.Add(Root);
	} else {
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();

		Registry.ScanPathsSynchronous({ Root }, true);

		TArray<FAssetData> Assets;
		Registry.GetAssetsByPath(FName(*Root), Assets, true);

		for (const FAssetData& Asset : Assets) Names.AddUnique(Asset.PackageName.ToString());
	}

	Names.Sort();

	UE_LOG(LogReflectReferences, Display, TEXT("checking the references of %d package(s) under %s"), Names.Num(), *Root);

	ReportPackageReferences(Names);

	OutResult = 0;

	return true;
}
