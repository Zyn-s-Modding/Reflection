
#pragma once

#include "Importers/Types/Texture/TextureTypes.h"

#include "Engine/Compatibility.h"
#include "UObject/MetaData.h"
#include "Dom/JsonObject.h"
#include "CoreMinimal.h"
#include "Serializers/SerializerContainer.h"

#include "Macros.h"

#include "TypesHelper.h"

#include "Registry/RegistrationInfo.h"
#include "ImportIssues.h"
#include "Styling/SlateIconFinder.h"
#include "Importers/Constructor/Asset.h"
#include "Modules/Toolbar/Tools/ImportFromPath.h"
#include "Engine/Package.h"
#include "Utilities/AssetPaths.h"
#include "Settings/Blacklist.h"
#include "Engine/Log.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"

#if UE4_26
#include "UObject/MetaData.h"
#endif

inline bool PackageFileOf(const FString& LongPackageName, FString& OutFilename) {
	if (!FPackageName::IsValidLongPackageName(LongPackageName, false)) return false;

	if (FAssetUtilities::IsKnownMissing(LongPackageName)) return false;

#if ENGINE_UE5
	const bool bExists = FPackageName::DoesPackageExist(LongPackageName, &OutFilename);
#else
	const bool bExists = FPackageName::DoesPackageExist(LongPackageName, nullptr, &OutFilename);
#endif

	if (!bExists && FindPackage(nullptr, *LongPackageName) == nullptr) {
		FAssetUtilities::RememberMissing(LongPackageName);
	}

	return bExists;
}

inline bool PackageHoldsAsset(const FString& LongPackageName) {
	FString Held;

	const UPackage* Standing = FPackageName::IsValidLongPackageName(LongPackageName, false)
		? FindPackage(nullptr, *LongPackageName)
		: nullptr;

	if (Standing == nullptr && !PackageFileOf(LongPackageName, Held)) return false;

	if (Standing != nullptr) {
		TArray<UObject*> Inside;
		GetObjectsWithOuter(Standing, Inside, false);

		for (const UObject* One : Inside) {
			if (One == nullptr) continue;

#if !UE5_6_BEYOND
			
			if (One->IsA<UMetaData>()) continue;
#endif

			return true;
		}

		return false;
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();

	TArray<FAssetData> Found;
	Registry.GetAssetsByPackageName(*LongPackageName, Found, true);

	if (Found.Num() > 0) return true;

	Registry.ScanFilesSynchronous({ Held }, true);
	Registry.GetAssetsByPackageName(*LongPackageName, Found, true);

	return Found.Num() > 0;
}

inline bool PackageHoldsOnlyStrays(const FString& LongPackageName, const FString& Wanted) {
	if (!PackageHoldsAsset(LongPackageName)) return false;

	const FString Main = FPackageName::GetShortName(LongPackageName);

	if (UPackage* Standing = FindPackage(nullptr, *LongPackageName)) {
		if (FindObject<UObject>(Standing, *Main) != nullptr || (!Wanted.IsEmpty() && FindObject<UObject>(Standing, *Wanted) != nullptr)) return false;
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();

	TArray<FAssetData> Found;
	Registry.GetAssetsByPackageName(*LongPackageName, Found, true);

	for (const FAssetData& One : Found) {
		const FString Named = One.AssetName.ToString();

		if (Named == Main || Named == Wanted) return false;
	}

	return Found.Num() > 0;
}

class REFLECTION_API IImporter : public USerializerContainer {
public:
    
    IImporter() {}

    virtual ~IImporter() override {}

public:
    
    virtual bool Import() {
        return false;
    }

    virtual void Validate(UObject* Asset) const {}

    virtual UObject* CreateAsset(UObject* CreatedAsset = nullptr);

    template<typename T>
    T* Create() {
        UObject* TargetAsset = CreateAsset(nullptr);

        return Cast<T>(TargetAsset);
    }

public:
    
    template<class T = UObject>
    void LoadExport(const TSharedPtr<FJsonObject>* PackageIndex, TObjectPtr<T>& Object);

    template<class T = UObject>
    TArray<TObjectPtr<T>> LoadExport(const TArray<TSharedPtr<FJsonValue>>& PackageArray, TArray<TObjectPtr<T>> Array);

public:
    void Save() const;

    bool OnAssetCreation(UObject* Asset, bool bFinishedLater = false) const;
    
public:
    
    template <class T = UObject>
    FORCEINLINE static TObjectPtr<T> DownloadWrapper(TObjectPtr<T> InObject, FString Type, const FString Name, const FString Path, const FString Lands = FString(), const FString Within = FString());
    
};

template <class T>
TObjectPtr<T> IImporter::DownloadWrapper(TObjectPtr<T> InObject, FString Type, const FString Name, const FString Path, const FString Lands, const FString Within) {
    const UReflectionSettings* Settings = GetSettings();

    if ((
        InObject == nullptr ||
            (Settings->AssetSettings.Texture.ReflectExistingTextures && Type == "Texture2D")
        )
        && (Settings->AssetSettings.bRedirectEngineContent || (!Path.StartsWith("Engine/") && !Path.StartsWith("/Engine/")))
    ) {
        const UObject* DefaultObject = GetClassDefaultObject(T::StaticClass());

        if (DefaultObject != nullptr && !Name.IsEmpty() && !Path.IsEmpty()) {
            bool DownloadStatus = false;

            FString NewPath = Path;
            FRRedirects::Reverse(NewPath);

            const FString Reflected = Type + TEXT("'") + NewPath + TEXT(".") + Name + TEXT("'");

            if (InObject != nullptr && FAssetUtilities::ReflectedThisRun.Contains(Reflected)) {
                return InObject;
            }

            FAssetUtilities::ReflectedThisRun.Add(Reflected);
            
            const FString Asked = FSoftObjectPath(Type + "'" + NewPath + "." + Name + "'").ToString();
            const FString Landing = Lands.IsEmpty() ? Asked : FSoftObjectPath(Type + "'" + Lands + "'").ToString();
            FString Destination;
            const bool bRedirectedEngineContent = FAssetUtilities::TryGetEngineContentDestination(Landing, Destination);
            const FString& Where = bRedirectedEngineContent ? Destination : Landing;

            if (FRBlacklist::IsBlacklisted(Type, Asked) || FRBlacklist::IsPathBlacklisted(Where)) {
                UE_LOG(LogReflection, Log, TEXT("Blacklisted reference \"%s\" left to what the project has"), *Asked);

                return InObject;
            }

            if (InObject == nullptr && bRedirectedEngineContent) {
                if (T* ProjectAsset = LoadObjectByPath<T>(Where)) return ProjectAsset;
            }

            if (InObject == nullptr && Path.StartsWith(TEXT("/Script/"))) {
                FImportIssues::ReportUnresolvedReference(Type, Name, Path, Within);

                return InObject;
            }

            if (InObject == nullptr && PackageHoldsAsset(FSoftObjectPath(Where).GetLongPackageName())
                && !PackageHoldsOnlyStrays(FSoftObjectPath(Where).GetLongPackageName(), FSoftObjectPath(Where).GetAssetName())) {
                FImportIssues::ReportUnresolvedReference(Type, Name, Path, Within);

                return InObject;
            }

            if (FAssetUtilities::ConstructAsset(Asked, Landing, Type, InObject, DownloadStatus) && DownloadStatus) {
                AppendNotification(
                    FText::FromString(Name),
                    FText::FromString(Type),
                    2.0f,
                    FSlateIconFinder::FindCustomIconBrushForClass(FindObject<UClass>(nullptr, *("/Script/Engine." + Type)), TEXT("ClassThumbnail")),
                    SNotificationItem::CS_Success,
                    false,
                    310.0f
                );
            }

            if (InObject == nullptr) {
                FImportIssues::ReportUnresolvedReference(Type, Name, Path, Within);
            }
        }
    }

    return InObject;
}

template <typename T>
void IImporter::LoadExport(const TSharedPtr<FJsonObject>* PackageIndex, TObjectPtr<T>& Object) {
	
	FString ObjectType, ObjectName, ObjectPath, Outer;
	PackageIndex->Get()->GetStringField(TEXT("ObjectName")).Split("'", &ObjectType, &ObjectName);

	ObjectPath = PackageIndex->Get()->GetStringField(TEXT("ObjectPath"));
	ObjectPath.Split(".", &ObjectPath, nullptr);

	ObjectName = ObjectName.Replace(TEXT("'"), TEXT(""));

	const bool bWithin = ObjectName.Contains(TEXT(":"));

	const FString Spelled = ObjectName;

	ObjectName = ObjectName.Replace(TEXT(":"), TEXT("."));

	if (ObjectName.Contains(".")) {
		FString Chain;
		ObjectName.Split(".", &Chain, &ObjectName, ESearchCase::IgnoreCase, ESearchDir::FromEnd);

		Chain.Split(".", nullptr, &Outer, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
	}

	ObjectPath = ToEditorPackagePathDirect(ObjectPath);
	const UReflectionSettings* Settings = GetSettings();
	const bool bSplitTexture = FTextureTypes::IsSupported(ObjectType) && Settings->AssetSettings.PackagedAssets == ERPackagedAssets::Separate;
	FString SplitPackage;
	if (Settings->bRedirectOnlyMissingAssets && FPackageName::GetShortName(ObjectPath) != ObjectName) {
		if (bSplitTexture) SplitPackage = ObjectPath + TEXT("_Texture");
		else if (!bWithin) SplitPackage = FPackageName::GetLongPackagePath(ObjectPath) / ObjectName;
	}
	FRRedirects::Redirect(ObjectPath, SplitPackage);

	FString Held;

	if (bWithin && PackageFileOf(ObjectPath, Held) && FPaths::GetExtension(Held, true) == FPackageName::GetMapPackageExtension()) {
		return;
	}

	FString Lands;

	if (bSplitTexture) {
		FString Leaf;

		if (ObjectPath.Split(TEXT("/"), nullptr, &Leaf, ESearchCase::CaseSensitive, ESearchDir::FromEnd) && !Leaf.IsEmpty() && Leaf != ObjectName) {
			Lands = ObjectPath + TEXT("_Texture.") + Leaf + TEXT("_Texture");
		}
	}

	TObjectPtr<T> LoadedObject = Lands.IsEmpty() ? nullptr : LoadObjectByPath<T>(Lands);

	if (!LoadedObject && bWithin) {
		LoadedObject = LoadObjectByPath<T>(Spelled.StartsWith(TEXT("/")) ? Spelled : ObjectPath + TEXT(".") + Spelled);
	}

	if (!LoadedObject) LoadedObject = LoadObjectByPath<T>(ObjectPath + "." + ObjectName);

	if (!LoadedObject) {
		FString NewObjectPath;
		FString ObjectFileName; {
			ObjectPath.Split("/", &NewObjectPath, &ObjectFileName, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
		}

		NewObjectPath = NewObjectPath + "/" + ObjectName;

		if (ObjectFileName != ObjectName) {
			LoadedObject = LoadObjectByPath<T>(NewObjectPath + "." + ObjectName);
		}
	}

	if (GetParent() != nullptr) {
		if (!Outer.IsEmpty() && GetParent()->IsA(AActor::StaticClass())) {
			const AActor* NewLoadedObject = Cast<AActor>(GetParent());
			auto Components = NewLoadedObject->GetComponents();
		
			for (UActorComponent* Component : Components) {
				
#if UE4_24_BELOW
				if (TIsDerivedFrom<T, UActorComponent>::IsDerived) {
#else
				if constexpr (TIsDerivedFrom<T, UActorComponent>::Value) {
#endif
					if (ObjectName == Component->GetName()) {
						if (Component->IsA(T::StaticClass())) {
							LoadedObject = Cast<T>(Component);
						}
					}
				}
			}
		}
	}
	
	if (!LoadedObject && ObjectName.Contains("MaterialExpression")) {
		FString SplitObjectName;
		ObjectPath.Split("/", nullptr, &SplitObjectName, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
		LoadedObject = LoadObjectByPath<T>(ObjectPath + "." + SplitObjectName + ":" + ObjectName);
	}

	Object = LoadedObject;

	if (!Object && GetObjectSerializer() != nullptr && GetPropertySerializer() != nullptr && GetPropertySerializer()->ExportsContainer != nullptr) {
		FUObjectExport* Export = GetPropertySerializer()->ExportsContainer->Find(ObjectName);

		if (Export != nullptr && Export->IsJsonValid() && Export->Object == nullptr) {
			GetObjectSerializer()->SpawnExport(Export);
		}

		if (Export && Export->IsJsonAndObjectValid() && Export->Object != nullptr && Export->Object->IsA(T::StaticClass())) {
			Object = TObjectPtr<T>(Cast<T>(Export->Object));
		}
	}

	if (!Object && bWithin && !Spelled.StartsWith(TEXT("/"))) {
		FString Owner;

		if (Spelled.Split(TEXT(":"), &Owner, nullptr) && !Owner.Contains(TEXT(".")) && FPackageName::GetShortName(ObjectPath) == Owner
			&& !FAssetUtilities::IsInFlight(FName(*ObjectPath)) && LoadObjectByPath<UObject>(ObjectPath + TEXT(".") + Owner) == nullptr) {
			TToolImportFromPath::Import(ToCloudPackagePath(ObjectPath));

			if (T* Inside = LoadObjectByPath<T>(ObjectPath + TEXT(".") + Spelled)) {
				Object = Inside;

				return;
			}
		}
	}

	if (!Object) {
		if (ObjectType == "WidgetBlueprintGeneratedClass") return;

		Object = DownloadWrapper(LoadedObject, ObjectType, ObjectName, ObjectPath, Lands, bWithin ? Spelled : FString());
	}
}

template <typename T>
TArray<TObjectPtr<T>> IImporter::LoadExport(const TArray<TSharedPtr<FJsonValue>>& PackageArray, TArray<TObjectPtr<T>> Array) {
	for (const TSharedPtr<FJsonValue>& ArrayElement : PackageArray) {
		const TSharedPtr<FJsonObject> ObjectPtr = ArrayElement->AsObject();
		TObjectPtr<T> Out;
		
		LoadExport<T>(&ObjectPtr, Out);

		Array.Add(Out);
	}

	return Array;
}
