

#include "Serializers/PropertySerializer.h"
#include "Importers/Constructor/ImportIssues.h"

#include "GameplayTagContainer.h"
#include "GameplayTagsEditorModule.h"
#include "GameplayTagsManager.h"
#include "Importers/Constructor/Importer.h"
#include "Serializers/ObjectSerializer.h"
#include "UObject/TextProperty.h"
#include "Internationalization/StringTableCore.h"
#include "Internationalization/StringTableRegistry.h"
#include "Misc/Base64.h"

#include "Distributions.h"

#if ENGINE_UE4
#include "MaterialExpressionIO.h"
#endif

#include "Materials/MaterialExpression.h"

#include "MovieSceneSection.h"
#include "Engine/FontFace.h"
#include "Importers/Types/Cascade/ParticleSystemDecooking.h"
#include "Serializers/Structs/DateTimeSerializer.h"
#include "Serializers/Structs/BitArrayWrapperSerializer.h"
#include "Serializers/Structs/FallbackStructSerializer.h"
#include "Serializers/Structs/ConnectivityCubeSerializer.h"
#include "Serializers/Structs/NiagaraVariableSerializer.h"
#if UE5_4_BEYOND
#include "NiagaraShared.h"
#endif
#include "Serializers/Structs/TimeSpanSerializer.h"

#include "Settings/Runtime.h"
#include "Utilities/AssetPaths.h"

DECLARE_LOG_CATEGORY_CLASS(LogReflectionPropertySerializer, Log, All);

namespace {
	
	bool AlreadyHere(const FSoftObjectPath& Reference) {
		if (Reference.ResolveObject() != nullptr) {
			return true;
		}

		FString Held;

		return PackageFileOf(Reference.GetLongPackageName(), Held);
	}

	bool ReadSoftReferenceValue(const TSharedRef<FJsonValue>& Value, FString& OutPath, FString& OutSubPath, FString& OutKind) {
		OutPath.Reset();
		OutSubPath.Reset();
		OutKind.Reset();

		if (Value->IsNull()) return true;

		if (Value->Type == EJson::String) {
			OutPath = Value->AsString();

			return true;
		}

		const TSharedPtr<FJsonObject>* Fields = nullptr;

		if (!Value->TryGetObject(Fields) || Fields == nullptr || !Fields->IsValid()) return false;

		(*Fields)->TryGetStringField(TEXT("SubPathString"), OutSubPath);

		if ((*Fields)->TryGetStringField(TEXT("AssetPathName"), OutPath)) return true;

		{
			const TSharedPtr<FJsonValue> Asset = (*Fields)->TryGetField(TEXT("AssetPath"));
			if (Asset.IsValid()) {
				if (Asset->TryGetString(OutPath)) return true;

				const TSharedPtr<FJsonObject>* Named = nullptr;
				FString Package;
				FString Name;

				if (Asset->TryGetObject(Named) && (*Named)->TryGetStringField(TEXT("PackageName"), Package) && (*Named)->TryGetStringField(TEXT("AssetName"), Name)) {
					OutPath = Package.IsEmpty() || Package == TEXT("None") ? FString() : Package + TEXT(".") + Name;

					return true;
				}
			}
		}

		FString Named;
		FString Where;

		if (!(*Fields)->TryGetStringField(TEXT("ObjectName"), Named) || !(*Fields)->TryGetStringField(TEXT("ObjectPath"), Where)) return false;

		if (Named.Split(TEXT("'"), &OutKind, &Named)) {
			Named.Split(TEXT("'"), &Named, nullptr, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
		}

		Where.Split(TEXT("."), &Where, nullptr);

		Named = Named.Replace(TEXT("."), TEXT(":"));

		{
			FString Asset, Inner;
			if (Named.Split(TEXT(":"), &Asset, &Inner)) {
				Named = Asset;

				if (OutSubPath.IsEmpty()) OutSubPath = Inner.Replace(TEXT(":"), TEXT("."));
			}
		}

		if (!Named.IsEmpty() && !Where.IsEmpty()) OutPath = Where + TEXT(".") + Named;

		return true;
	}

	FSoftObjectPath PlaceSoftReference(const FString& InPath, const FString& InSubPath, const FString& Kind) {
		FString Path = InPath;
		FString SubPath = InSubPath;

		{
			int32 Slash;
			if (!SubPath.IsEmpty() && Path.StartsWith(TEXT("/")) && Path.FindLastChar(TEXT('/'), Slash)
				&& !Path.Mid(Slash).Contains(TEXT(".")) && !Path.Contains(TEXT("'"))
				&& !SubPath.Contains(TEXT(".")) && !SubPath.Contains(TEXT(":"))) {
				Path = Path + TEXT(".") + SubPath;
				SubPath.Reset();
			}
		}

		{
			int32 Colon;
			if (SubPath.IsEmpty() && Path.FindLastChar(TEXT(':'), Colon) && Colon > Path.Find(TEXT("."))) {
				FString Asset, Inner;

				if (Path.Split(TEXT(":"), &Asset, &Inner, ESearchCase::CaseSensitive, ESearchDir::FromStart) && Asset.Contains(TEXT("."))) {
					Path = Asset;
					SubPath = Inner;
				}
			}
		}

		const FString Here = FRRedirects::RedirectReference(Path);

		if (Here.IsEmpty()) return FSoftObjectPath();

		const auto Join = [&SubPath](const FString& Asset) {
			return SubPath.IsEmpty() ? FSoftObjectPath(Asset) : FSoftObjectPath(Asset + TEXT(":") + SubPath);
		};

		FSoftObjectPath Reference = Join(Here);

		if (Here.StartsWith(TEXT("/Script/")) || AlreadyHere(Reference)) return Reference;

		FString Asked = Path;

		{
			int32 Quote;
			if (Asked.EndsWith(TEXT("'")) && Asked.FindChar(TEXT('\''), Quote)) {
				Asked = Asked.Mid(Quote + 1, Asked.Len() - Quote - 2);
			}
		}

		if (!Asked.StartsWith(TEXT("/"))) Asked = ToEditorPackagePathDirect(Asked);

		FString Package;
		FString Asset;

		if (!Asked.Split(TEXT("."), &Package, &Asset) || Asset.IsEmpty()) return Reference;

		Asset.Split(TEXT(":"), &Asset, nullptr);

		if (UObject* Landed = IImporter::DownloadWrapper(TObjectPtr<UObject>(), Kind, Asset, Package).Get()) {
			Reference = Join(Landed->GetPathName());
		}

		return Reference;
	}

	TArray<UObject*> GBeingFilled;

	struct FFillScope {
		explicit FFillScope(UObject* InObject) : Object(InObject) { GBeingFilled.Add(Object); }

		~FFillScope() { GBeingFilled.Remove(Object); }

		UObject* Object;
	};

	bool ReadStringTableText(const FJsonObject& Fields, FString Table, FText& Out) {
		FString Key;
		Fields.TryGetStringField(TEXT("Key"), Key);

		{
			FString Package, Name;
			if (Table.StartsWith(TEXT("/")) && Table.Split(TEXT("."), &Package, &Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) {
				Package = ToEditorPackagePath(Package);
				Table = Package + TEXT(".") + Name;

				if (LoadObjectByPath<UObject>(Table) == nullptr) {
					IImporter::DownloadWrapper(TObjectPtr<UObject>(), TEXT("StringTable"), Name, Package);

					LoadObjectByPath<UObject>(Table);
				}
			}
		}

		{
			const FStringTableConstPtr Held = FStringTableRegistry::Get().FindStringTable(FName(*Table));
			if (Held.IsValid() && Held->FindEntry(Key).IsValid()) {
				Out = FText::FromStringTable(FName(*Table), Key);

				return true;
			}
		}

		FString Words;

		if (!Fields.TryGetStringField(TEXT("SourceString"), Words) && !Fields.TryGetStringField(TEXT("LocalizedString"), Words)) {
			return false;
		}

		FImportIssues::Report(EImportIssue::Data, TEXT("String table text was imported as plain text, since its table entry isn't here"),
			FString::Printf(TEXT("%s: %s"), *Table, *Key));

		Out = FText::FromString(Words);

		return true;
	}

	bool ReadText(const TSharedPtr<FJsonValue>& Value, FText& Out) {
		if (!Value.IsValid() || Value->IsNull()) return false;

		if (Value->Type == EJson::String) {
			const FString Written = Value->AsString();

			if (Written.IsEmpty()) {
				Out = FText::GetEmpty();
			} else if (ReadTextFromBuffer(*Written, Out) == nullptr) {
				Out = FText::FromString(Written);
			}

			return true;
		}

		const TSharedPtr<FJsonObject>* Fields = nullptr;

		if (!Value->TryGetObject(Fields)) return false;

		if ((*Fields)->HasField(TEXT("CultureInvariantString"))) {
			FString Words;
			(*Fields)->TryGetStringField(TEXT("CultureInvariantString"), Words);

			Out = Words.IsEmpty() ? FText::GetEmpty() : FText::AsCultureInvariant(Words);

			return true;
		}

		{
			FString Table;
			if ((*Fields)->TryGetStringField(TEXT("TableId"), Table)) {
				return ReadStringTableText(**Fields, Table, Out);
			}
		}

		{
			FString Words;
			if ((*Fields)->TryGetStringField(TEXT("SourceString"), Words)) {
				FString Namespace;
				FString Key;
				(*Fields)->TryGetStringField(TEXT("Namespace"), Namespace);
				(*Fields)->TryGetStringField(TEXT("Key"), Key);

	#if UE5_8_BEYOND
				
				Out = FText::FromString(Words);
	#else
				Out = Key.IsEmpty()
					? FText::FromString(Words)
					: FInternationalization::ForUseOnlyByLocMacroAndGraphNodeTextLiterals_CreateText(*Words, *Namespace, *Key);
	#endif

				return true;
			}
		}

		{
			const TSharedPtr<FJsonObject>* Source = nullptr;

			if ((*Fields)->TryGetObjectField(TEXT("SourceValue"), Source)) {
				FString Kind;
				(*Source)->TryGetStringField(TEXT("Type"), Kind);

				FNumberFormattingOptions Options;
				const TSharedPtr<FJsonObject>* Formatting = nullptr;

				if ((*Fields)->TryGetObjectField(TEXT("FormatOptions"), Formatting)) {
					const FJsonObject& Format = **Formatting;

					bool Flag;
					if (Format.TryGetBoolField(TEXT("AlwaysSign"), Flag)) Options.AlwaysSign = Flag;
					if (Format.TryGetBoolField(TEXT("UseGrouping"), Flag)) Options.UseGrouping = Flag;

					int32 Digits;
					if (Format.TryGetNumberField(TEXT("MinimumIntegralDigits"), Digits)) Options.MinimumIntegralDigits = Digits;
					if (Format.TryGetNumberField(TEXT("MaximumIntegralDigits"), Digits)) Options.MaximumIntegralDigits = Digits;
					if (Format.TryGetNumberField(TEXT("MinimumFractionalDigits"), Digits)) Options.MinimumFractionalDigits = Digits;
					if (Format.TryGetNumberField(TEXT("MaximumFractionalDigits"), Digits)) Options.MaximumFractionalDigits = Digits;

					FString Rounding;
					if (Format.TryGetStringField(TEXT("RoundingMode"), Rounding)) {
						const TPair<const TCHAR*, ERoundingMode> Modes[] = {
							MakeTuple(TEXT("HalfToEven"), ERoundingMode::HalfToEven),
							MakeTuple(TEXT("HalfFromZero"), ERoundingMode::HalfFromZero),
							MakeTuple(TEXT("HalfToZero"), ERoundingMode::HalfToZero),
							MakeTuple(TEXT("FromZero"), ERoundingMode::FromZero),
							MakeTuple(TEXT("ToZero"), ERoundingMode::ToZero),
							MakeTuple(TEXT("ToNegativeInfinity"), ERoundingMode::ToNegativeInfinity),
							MakeTuple(TEXT("ToPositiveInfinity"), ERoundingMode::ToPositiveInfinity),
						};

						for (const TPair<const TCHAR*, ERoundingMode>& Mode : Modes) {
							if (Rounding.EndsWith(Mode.Key)) Options.RoundingMode = Mode.Value;
						}
					}
				}

				FString Named;
				(*Fields)->TryGetStringField(TEXT("TargetCulture"), Named);

				const FCulturePtr Culture = Named.IsEmpty() ? FCulturePtr() : FInternationalization::Get().GetCulture(Named);

				FString Currency;
				(*Fields)->TryGetStringField(TEXT("CurrencyCode"), Currency);

				const TSharedPtr<FJsonValue> Number = (*Source)->TryGetField(TEXT("Value"));

				if (Number.IsValid() && Number->Type == EJson::Number) {
					const bool bWhole = Kind == TEXT("Int") || Kind == TEXT("UInt");
					const double Exact = Number->AsNumber();

					if (!Currency.IsEmpty()) {
						Out = bWhole
							? FText::AsCurrencyBase(static_cast<int64>(Exact), Currency, Culture)
							: FText::AsCurrency(Exact, Currency, &Options, Culture);
					} else if (Kind == TEXT("UInt")) {
						Out = FText::AsNumber(static_cast<uint64>(Exact), &Options, Culture);
					} else if (Kind == TEXT("Int")) {
						Out = FText::AsNumber(static_cast<int64>(Exact), &Options, Culture);
					} else if (Kind == TEXT("Float")) {
						Out = FText::AsNumber(static_cast<float>(Exact), &Options, Culture);
					} else {
						Out = FText::AsNumber(Exact, &Options, Culture);
					}

					return true;
				}
			}
		}

		for (const TCHAR* From : { TEXT("SourceFmt"), TEXT("SourceText") }) {
			if ((*Fields)->HasField(From) && ReadText((*Fields)->TryGetField(From), Out)) {
				FImportIssues::Report(EImportIssue::Data, TEXT("Formatted text was imported as the text it was made from"), Out.ToString());

				return true;
			}
		}

		return false;
	}
}

static FGameplayTag RequestOrMakeGameplayTag(const FString& Named) {
	if (Named.IsEmpty() || Named == TEXT("None")) return FGameplayTag();

	FGameplayTag Asked = FGameplayTag::RequestGameplayTag(FName(*Named), false);

	if (Asked.IsValid()) return Asked;

#if WITH_EDITOR
	if (IGameplayTagsEditorModule* Tags = FModuleManager::Get().LoadModulePtr<IGameplayTagsEditorModule>(TEXT("GameplayTagsEditor"))) {
		if (Tags->AddNewGameplayTagToINI(Named, TEXT(""))) {
			Asked = FGameplayTag::RequestGameplayTag(FName(*Named), false);

			UE_LOG(LogReflectionPropertySerializer, Display, TEXT("\"%s\" is a tag this project hadn't got, so it was added to the list"), *Named);
		}
	}
#endif

	if (!Asked.IsValid()) {
		UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("\"%s\" is a tag this project hasn't got, and it could not be added"), *Named);
	}

	return Asked;
}

namespace {
	
	constexpr int32 ToVersionKey(const int32 Major, const int32 Minor) {
		return Major * 100 + Minor;
	}

	struct FBreakAttributeSlot {
		const TCHAR* Name;

		int32 First;
		int32 Last;

		bool IsPresentIn(const int32 Version) const {
			return (First == 0 || Version >= First) && (Last == 0 || Version <= Last);
		}
	};

	const FBreakAttributeSlot BreakAttributeSlots[] = {
		{ TEXT("BaseColor"),              0,   0   },
		{ TEXT("Metallic"),               0,   0   },
		{ TEXT("Specular"),               0,   0   },
		{ TEXT("Roughness"),              0,   0   },
		{ TEXT("Anisotropy"),             425, 0   },
		{ TEXT("EmissiveColor"),          0,   0   },
		{ TEXT("Opacity"),                0,   0   },
		{ TEXT("OpacityMask"),            0,   0   },
		{ TEXT("Normal"),                 0,   0   },
		{ TEXT("Tangent"),                425, 0   },
		{ TEXT("WorldPositionOffset"),    0,   0   },
		{ TEXT("WorldDisplacement"),      0,   427 },
		{ TEXT("TessellationMultiplier"), 0,   427 },
		{ TEXT("SubsurfaceColor"),        0,   0   },
		{ TEXT("ClearCoat"),              0,   0   },
		{ TEXT("ClearCoatRoughness"),     0,   0   },
		{ TEXT("AmbientOcclusion"),       0,   0   },
		{ TEXT("Refraction"),             0,   0   },
		{ TEXT("CustomizedUV0"),          0,   0   },
		{ TEXT("CustomizedUV1"),          0,   0   },
		{ TEXT("CustomizedUV2"),          0,   0   },
		{ TEXT("CustomizedUV3"),          0,   0   },
		{ TEXT("CustomizedUV4"),          0,   0   },
		{ TEXT("CustomizedUV5"),          0,   0   },
		{ TEXT("CustomizedUV6"),          0,   0   },
		{ TEXT("CustomizedUV7"),          0,   0   },
		{ TEXT("PixelDepthOffset"),       0,   0   },
		{ TEXT("ShadingModel"),           423, 0   },
		{ TEXT("Displacement"),           503, 0   },
	};

	FString GetSourceBreakOutputName(const int32 OutputIndex) {
		if (OutputIndex < 0 || GReflectionRuntime.MajorVersion <= 0 || GReflectionRuntime.MinorVersion < 0) {
			return FString();
		}

		const int32 SourceVersion = ToVersionKey(GReflectionRuntime.MajorVersion, GReflectionRuntime.MinorVersion);

		int32 Index = 0;

		for (const FBreakAttributeSlot& Slot : BreakAttributeSlots) {
			if (!Slot.IsPresentIn(SourceVersion)) {
				continue;
			}

			if (Index == OutputIndex) {
				return Slot.Name;
			}

			Index++;
		}

		return FString();
	}

	int32 FindBreakOutputIndex(const UMaterialExpression* Break, const FString& Name) {
		for (int32 Index = 0; Index < Break->Outputs.Num(); Index++) {
			if (OutputNameToString(Break->Outputs[Index].OutputName) == Name) {
				return Index;
			}
		}

		return INDEX_NONE;
	}

	void RemapBreakMaterialAttributesOutput(FExpressionInput* Input) {
		if (Input == nullptr || Input->Expression == nullptr) {
			return;
		}

		if (Input->Expression->GetClass()->GetName() != TEXT("MaterialExpressionBreakMaterialAttributes")) {
			return;
		}

		const FString AttributeName = GetSourceBreakOutputName(Input->OutputIndex);

		if (AttributeName.IsEmpty()) {
			return;
		}

		const int32 TargetIndex = FindBreakOutputIndex(Input->Expression, AttributeName);

		if (TargetIndex == INDEX_NONE) {
			UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("Disconnected a material attribute input: this engine has no \"%s\""), *AttributeName);

			Input->Expression = nullptr;
			Input->OutputIndex = 0;

			return;
		}

		Input->OutputIndex = TargetIndex;
	}
}

static const FProperty* PointsAtObject(const FProperty* Property) {
	if (Property->IsA<FObjectPropertyBase>() || Property->IsA<FInterfaceProperty>()) return Property;

	return nullptr;
}

static UObject* PointedObject(const FProperty* Property, const void* Value) {
	if (const FObjectPropertyBase* AsObject = CastField<const FObjectPropertyBase>(Property)) {
		return AsObject->GetObjectPropertyValue(Value);
	}

	if (CastField<const FInterfaceProperty>(Property) != nullptr) {
		return static_cast<const FScriptInterface*>(Value)->GetObject();
	}

	return nullptr;
}

static UClass* PointedClass(const FProperty* Property) {
	if (const FObjectPropertyBase* AsObject = CastField<const FObjectPropertyBase>(Property)) {
		return AsObject->PropertyClass;
	}

	if (const FInterfaceProperty* AsInterface = CastField<const FInterfaceProperty>(Property)) {
		return AsInterface->InterfaceClass;
	}

	return nullptr;
}

static void SetObjectPropertyValueChecked(const FProperty* Property, void* OutValue, UObject* Object) {
	
	if (Object == nullptr) {
		const UObject* Current = PointedObject(Property, OutValue);

		if (Current != nullptr && Current->GetOuter() != nullptr && !Current->GetOuter()->IsA<UPackage>()) {
			return;
		}
	}

	const FInterfaceProperty* AsInterface = CastField<const FInterfaceProperty>(Property);

	{
		const UClass* Wanted = PointedClass(Property);
		if (Object != nullptr && Wanted != nullptr) {
			
			const bool bTakes = AsInterface != nullptr
				? Object->GetClass()->ImplementsInterface(Wanted)
				: Object->IsA(Wanted);

			if (!bTakes) {
				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("Skipped '%s': '%s' is a %s, not a %s."),
					*Property->GetName(), *Object->GetPathName(), *Object->GetClass()->GetName(), *Wanted->GetName());

				return;
			}
		}
	}

	if (AsInterface != nullptr) {
		FScriptInterface* Holds = static_cast<FScriptInterface*>(OutValue);

		Holds->SetObject(Object);
		Holds->SetInterface(Object != nullptr && AsInterface->InterfaceClass != nullptr
			? Object->GetClass()->GetInterfaceAddress(AsInterface->InterfaceClass)
			: nullptr);

		return;
	}

	if (const FObjectPropertyBase* AsObject = CastField<const FObjectPropertyBase>(Property)) {
		AsObject->SetObjectPropertyValue(OutValue, Object);
	}
}

void UPropertySerializer::RemapConvertOutput(const UStruct* Struct, void* StructValue) const {
	
	const FObjectProperty* ExpressionProperty = FindFProperty<FObjectProperty>(Struct, TEXT("Expression"));
	const FIntProperty* OutputIndexProperty = FindFProperty<FIntProperty>(Struct, TEXT("OutputIndex"));

	if (ExpressionProperty == nullptr || OutputIndexProperty == nullptr) {
		return;
	}

	void* ExpressionValue = ExpressionProperty->ContainerPtrToValuePtr<void>(StructValue);

	const TArray<UObject*>* Roots = ConvertOutputRoots.Find(ExpressionProperty->GetObjectPropertyValue(ExpressionValue));
	if (Roots == nullptr) {
		return;
	}

	int32* OutputIndexValue = OutputIndexProperty->ContainerPtrToValuePtr<int32>(StructValue);
	if (!Roots->IsValidIndex(*OutputIndexValue)) {
		return;
	}

	ExpressionProperty->SetObjectPropertyValue(ExpressionValue, (*Roots)[*OutputIndexValue]);
	*OutputIndexValue = 0;
}

#if UE5_2_BEYOND
UE_DISABLE_OPTIMIZATION
#else
PRAGMA_DISABLE_OPTIMIZATION
#endif

#if UE5_4_BEYOND
namespace {
	class FNiagaraGeneratedFunctionSerializer final : public FFallbackStructSerializer {
	public:
		using FFallbackStructSerializer::FFallbackStructSerializer;

		void Deserialize(UScriptStruct* Struct, void* Data, const TSharedPtr<FJsonObject> Json, UObject* Outer) override {
			FFallbackStructSerializer::Deserialize(Struct, Data, Json, Outer);
			auto& Function = *static_cast<FNiagaraDataInterfaceGeneratedFunction*>(Data);
			{
				FString Definition;
				if (Json->TryGetStringField(TEXT("DefinitionName"), Definition)) {
					Function.DefinitionName = FName(*Definition);
				}
			}
			Json->TryGetStringField(TEXT("InstanceName"), Function.InstanceName);
			Json->TryGetNumberField(TEXT("MiscUsageBitMask"), Function.MiscUsageBitMask);

			{
				const TArray<TSharedPtr<FJsonValue>>* Specifiers = nullptr;
				if (Json->TryGetArrayField(TEXT("Specifiers"), Specifiers)) {
					Function.Specifiers.Reset(Specifiers->Num());
					for (const TSharedPtr<FJsonValue>& Entry : *Specifiers) {
						const TSharedPtr<FJsonObject>* Pair = nullptr;
						FString Key;
						FString Value;
						if (Entry.IsValid() && Entry->TryGetObject(Pair)
							&& (*Pair)->TryGetStringField(TEXT("Item1"), Key) && (*Pair)->TryGetStringField(TEXT("Item2"), Value)) {
							Function.Specifiers.Emplace(FName(*Key), FName(*Value));
						}
					}
				}
			}
		}
	};
}
#endif

UPropertySerializer::UPropertySerializer() {
	FallbackStructSerializer = MakeShared<FFallbackStructSerializer>(this);

	UScriptStruct* DateTimeStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/CoreUObject.DateTime"));
	UScriptStruct* TimespanStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/CoreUObject.TimeSpan"));
	check(DateTimeStruct);
	check(TimespanStruct);

	StructSerializers.Add(DateTimeStruct, MakeShared<FDateTimeSerializer>());
	StructSerializers.Add(TimespanStruct, MakeShared<FTimeSpanSerializer>());

	if (UScriptStruct* NiagaraVariableStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/Niagara.NiagaraVariableBase"))) {
		StructSerializers.Add(NiagaraVariableStruct, MakeShared<FNiagaraVariableSerializer>(this));
	}
#if UE5_4_BEYOND
	if (UScriptStruct* Function = FindObject<UScriptStruct>(nullptr, TEXT("/Script/NiagaraShader.NiagaraDataInterfaceGeneratedFunction"))) {
		StructSerializers.Add(Function, MakeShared<FNiagaraGeneratedFunctionSerializer>(this));
	}
#endif

	if (UScriptStruct* ConnectivityCubeStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/FortniteGame.ConnectivityCube"))) {
		StructSerializers.Add(ConnectivityCubeStruct, MakeShared<FConnectivityCubeSerializer>());
	}

	if (UScriptStruct* BitArrayWrapperStruct = FindObject<UScriptStruct>(nullptr, TEXT("/Script/CharacterDynamicsControlCore.BitArrayWrapper"))) {
		StructSerializers.Add(BitArrayWrapperStruct, MakeShared<FBitArrayWrapperSerializer>());
	}
}

void UPropertySerializer::DeserializePropertyField(FProperty* Property, const FJsonObject& Fields,
	const FString& Name, void* Container, UObject* OptionalOuter) {
	const TSharedPtr<FJsonValue> Field = Fields.TryGetField(Name);
	const TArray<TSharedPtr<FJsonValue>>* Elements = nullptr;
	if (Property->ArrayDim > 1 && Field.IsValid() && !Property->IsA<FArrayProperty>()
		&& !Property->IsA<FSetProperty>() && !Property->IsA<FMapProperty>()) {
		Field->TryGetArray(Elements);
	}

	for (int32 Index = 0; Index < Property->ArrayDim; Index++) {
		TSharedPtr<FJsonValue> Value;
		if (Elements != nullptr && Elements->IsValidIndex(Index)) {
			Value = (*Elements)[Index];
		} else if (Index == 0 && Field.IsValid() && Elements == nullptr) {
			Value = Field;
		} else if (Property->ArrayDim > 1) {
			Value = Fields.TryGetField(FString::Printf(TEXT("%s[%d]"), *Name, Index));
		}
		if (Value.IsValid()) {
			DeserializePropertyValue(Property, Value.ToSharedRef(), Property->ContainerPtrToValuePtr<void>(Container, Index), OptionalOuter);
		}
	}
}

void UPropertySerializer::DeserializePropertyValue(FProperty* Property, const TSharedRef<FJsonValue>& JsonValue, void* OutValue, UObject* OptionalOuter) {
	const FMapProperty* MapProperty = CastField<const FMapProperty>(Property);
	const FSetProperty* SetProperty = CastField<const FSetProperty>(Property);
	const FArrayProperty* ArrayProperty = CastField<const FArrayProperty>(Property);

	TSharedRef<FJsonValue> NewJsonValue = JsonValue;
	
	if (BlacklistedPropertyNames.Contains(Property->GetName())) {
		return;
	}
	
	if (MapProperty) {
		if (NewJsonValue->IsNull()) {
			return;
		}
		
		FProperty* KeyProperty = MapProperty->KeyProp;
		FProperty* ValueProperty = MapProperty->ValueProp;
		FScriptMapHelper MapHelper(MapProperty, OutValue);
		MapHelper.EmptyValues();

		if (NewJsonValue->Type == EJson::Object) {
			for (const auto& Pair : NewJsonValue->AsObject()->Values) {
				const int32 Index = MapHelper.AddDefaultValue_Invalid_NeedsRehash();
				uint8* PairPtr = MapHelper.GetPairPtr(Index);

				const TSharedRef<FJsonValue> EntryKey = MakeShared<FJsonValueString>(JsonKeyToString(Pair.Key));

				DeserializePropertyValue(KeyProperty, EntryKey, PairPtr);
				DeserializePropertyValue(ValueProperty, Pair.Value.ToSharedRef(), PairPtr + MapHelper.MapLayout.ValueOffset, OptionalOuter);
			}

			MapHelper.Rehash();

			return;
		}

		const TArray<TSharedPtr<FJsonValue>>& PairArray = NewJsonValue->AsArray();

		for (int32 i = 0; i < PairArray.Num(); i++) {
			const TSharedPtr<FJsonObject>& Pair = PairArray[i]->AsObject();
			const TSharedPtr<FJsonValue>& EntryKey = Pair->Values.FindChecked(TEXT("Key"));
			const TSharedPtr<FJsonValue>& EntryValue = Pair->Values.FindChecked(TEXT("Value"));
			const int32 Index = MapHelper.AddDefaultValue_Invalid_NeedsRehash();
			uint8* PairPtr = MapHelper.GetPairPtr(Index);

			DeserializePropertyValue(KeyProperty, EntryKey.ToSharedRef(), PairPtr);
			DeserializePropertyValue(ValueProperty, EntryValue.ToSharedRef(), PairPtr + MapHelper.MapLayout.ValueOffset, OptionalOuter);
		}
		MapHelper.Rehash();

	} else if (SetProperty) {
		FProperty* ElementProperty = SetProperty->ElementProp;
		FScriptSetHelper SetHelper(SetProperty, OutValue);
		const TArray<TSharedPtr<FJsonValue>>& SetArray = NewJsonValue->AsArray();
		SetHelper.EmptyElements();
		uint8* TempElementStorage = static_cast<uint8*>(FMemory::Malloc(GetElementSize(ElementProperty)));
		ElementProperty->InitializeValue(TempElementStorage);

		for (int32 i = 0; i < SetArray.Num(); i++) {
			const TSharedPtr<FJsonValue>& Element = SetArray[i];
			DeserializePropertyValue(ElementProperty, Element.ToSharedRef(), TempElementStorage);

			const int32 NewElementIndex = SetHelper.AddDefaultValue_Invalid_NeedsRehash();
			uint8* NewElementPtr = SetHelper.GetElementPtr(NewElementIndex);

			ElementProperty->CopyCompleteValue_InContainer(NewElementPtr, TempElementStorage);
		}
		SetHelper.Rehash();

		ElementProperty->DestroyValue(TempElementStorage);
		FMemory::Free(TempElementStorage);
	} else if (ArrayProperty) {
		FProperty* ElementProperty = ArrayProperty->Inner;
		FScriptArrayHelper ArrayHelper(ArrayProperty, OutValue);

		{
			TArray<uint8> Bytes;
			if (NewJsonValue->Type == EJson::String && ElementProperty->IsA<FByteProperty>()
				&& FBase64::Decode(NewJsonValue->AsString(), Bytes)) {
				ArrayHelper.EmptyAndAddUninitializedValues(Bytes.Num());

				if (Bytes.Num() > 0) {
					FMemory::Memcpy(ArrayHelper.GetRawPtr(0), Bytes.GetData(), Bytes.Num());
				}
			} else {
				const TArray<TSharedPtr<FJsonValue>>& SetArray = NewJsonValue->AsArray();

				uint8* TempElementStorage = SetArray.Num() > 0
					? static_cast<uint8*>(FMemory::Malloc(static_cast<SIZE_T>(GetElementSize(ElementProperty)) * SetArray.Num(),
						ElementProperty->GetMinAlignment()))
					: nullptr;

				for (int32 i = 0; i < SetArray.Num(); i++) {
					uint8* ElementPtr = TempElementStorage + static_cast<SIZE_T>(GetElementSize(ElementProperty)) * i;

					ElementProperty->InitializeValue(ElementPtr);
					DeserializePropertyValue(ElementProperty, SetArray[i].ToSharedRef(), ElementPtr, OptionalOuter);
				}

				ArrayHelper.EmptyValues();

				for (int32 i = 0; i < SetArray.Num(); i++) {
					uint8* ElementPtr = TempElementStorage + static_cast<SIZE_T>(GetElementSize(ElementProperty)) * i;

					ElementProperty->CopyCompleteValue(ArrayHelper.GetRawPtr(ArrayHelper.AddValue()), ElementPtr);
					ElementProperty->DestroyValue(ElementPtr);
				}

				if (TempElementStorage != nullptr) FMemory::Free(TempElementStorage);
			}
		}
	}
	else if (Property->IsA<FMulticastDelegateProperty>()) {
	} else if (Property->IsA<FDelegateProperty>()) {
	}
	else if (FSoftObjectProperty* SoftObjectProperty = CastField<FSoftObjectProperty>(Property)) {
		FString PathString;
		FString SubPath;

		FString Kind;

		if (!ReadSoftReferenceValue(NewJsonValue, PathString, SubPath, Kind)) return;

		if (Kind.IsEmpty()) Kind = SoftObjectProperty->PropertyClass->GetName();

		*static_cast<FSoftObjectPtr*>(OutValue) = PlaceSoftReference(PathString, SubPath, Kind);
	}
	else if (const FProperty* ObjectProperty = PointsAtObject(Property)) {
		
		TObjectPtr<UObject> Object = nullptr;

		if (NewJsonValue->IsNull()) {
			SetObjectPropertyValueChecked(ObjectProperty, OutValue, nullptr);
		}

		if (NewJsonValue->Type == EJson::String) {
			FString Named = NewJsonValue->AsString();

			FString Kind;

			if (Named.Split(TEXT("'"), &Kind, &Named)) {
				Named.Split(TEXT("'"), &Named, nullptr, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			}

			if (Named.IsEmpty() || Named == TEXT("None")) return;

			const FString Where = FRRedirects::RedirectReference(Named);

			TObjectPtr<UObject> Points = LoadObjectByPath<UObject>(Where);

			if (Points == nullptr && ExportsContainer != nullptr && Named.Contains(TEXT(":"))) {
				FString Leaf;

				if (!Named.Split(TEXT(":"), nullptr, &Leaf, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) {
					Leaf = Named;
				}

				{
					FString Deeper;
					if (Leaf.Split(TEXT("."), nullptr, &Deeper, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) {
						Leaf = Deeper;
					}
				}

				{
					FUObjectExport* Held = ExportsContainer->Find(Leaf);
					if (Held != nullptr && Held->IsJsonValid()) {
						if (Held->Object == nullptr && ObjectSerializer != nullptr) {
							ObjectSerializer->SpawnExport(Held);
						}

						Points = Held->Object;
					}
				}
			}

			if (Points == nullptr && !Named.StartsWith(TEXT("/Script/"))) {
				FString PackagePath;
				FString AssetName;

				if (Named.Split(TEXT("."), &PackagePath, &AssetName)) {
					Points = IImporter::DownloadWrapper(Points, Kind.IsEmpty() ? GetNameSafe(PointedClass(ObjectProperty)) : Kind, AssetName, PackagePath);
				}

				if (Points == nullptr) Points = LoadObjectByPath<UObject>(Where);
			}

			if (Points == nullptr) {
				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("\"%s\" names %s, and nothing of that came back"),
					*GetPropertyName(Property).ToString(), *Named);

				return;
			}

			SetObjectPropertyValueChecked(ObjectProperty, OutValue, Points);

			return;
		}

		if (NewJsonValue->Type == EJson::Object) {
			auto JsonValueAsObject = NewJsonValue->AsObject();

			UObject* const Into = OptionalOuter != nullptr
				? OptionalOuter
				: (ObjectSerializer != nullptr ? ObjectSerializer->Parent : nullptr);

			const TWeakObjectPtr<UObject> Filling(Into);

			FString Reference;

			FString ReferencePath;
			if (ExportsContainer != nullptr && JsonValueAsObject->TryGetStringField(TEXT("ObjectName"), Reference)
				&& JsonValueAsObject->TryGetStringField(TEXT("ObjectPath"), ReferencePath)) {
				FUObjectExport* Held = ExportsContainer->FindByFullObjectName(Reference, ReferencePath);

				if (Held->IsJsonValid() && Held->Object == nullptr && ObjectSerializer != nullptr) {
					ObjectSerializer->SpawnExport(Held);
				}

				if (Held->IsJsonValid() && Held->Object != nullptr) {
					Object = Held->Object;
				}
			}

			if (Importer == nullptr) {
				Importer = new IImporter();
			}

			Importer->SetParent(ObjectSerializer->Parent);

			if (!Object) Importer->LoadExport(&JsonValueAsObject, Object);

			if (Into != nullptr && !Filling.IsValid()) {
				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("\"%s\" was being read into something an import took apart, and was left"),
					*GetPropertyName(Property).ToString());

				return;
			}

			UObject* CurrentObject = PointedObject(ObjectProperty, OutValue);

			if (CurrentObject != nullptr && (!CurrentObject->IsValidLowLevelFast() || !IsValid(CurrentObject))) {
				CurrentObject = nullptr;
			}

			if (CurrentObject != nullptr) {
				if (!Object && CurrentObject->IsA(UActorComponent::StaticClass())) {
					Object = CurrentObject;
				}
			}

			if (!Object && ObjectSerializer->bUseExperimentalSpawning) {
				if (FUObjectExport* TargetExport = ExportsContainer->GetExportByObjectPath(JsonValueAsObject)) {
					FUObjectJsonValueExport Properties = TargetExport->GetObject(TEXT("Properties"));

					if (TargetExport->Has(TEXT("LODData"))) {
						Properties.SetArray(TEXT("LODData"), TargetExport->GetArray(TEXT("LODData")));
					}
					
					ObjectSerializer->SpawnExport(TargetExport);

					if (TargetExport->Object) {
						Object = TargetExport->Object;
					}
				}
			}

			if (Object != nullptr) {
				const bool bIsActorComponent = Object.Get()->IsA(UActorComponent::StaticClass());

				if (!bIsActorComponent || GetPropertyName(ObjectProperty) == "AttachParent" || GetPropertyName(ObjectProperty) == "ComponentTemplate") {
					SetObjectPropertyValueChecked(ObjectProperty, OutValue, Object);
				}

				if (bIsActorComponent && GetPropertyName(ObjectProperty) != "AttachParent" && !GBeingFilled.Contains(Object)) {
					const FFillScope BeingFilled(Object);

					if (FUObjectExport* TargetExport = ExportsContainer->GetExportByObjectPath(JsonValueAsObject)) {
						FUObjectJsonValueExport Properties = TargetExport->GetObject(TEXT("Properties"));

						if (TargetExport->Has(TEXT("LODData"))) {
							Properties.SetArray(TEXT("LODData"), TargetExport->GetArray(TEXT("LODData")));
						}

						ObjectSerializer->DeserializeObjectProperties(Properties.JsonObject, Object);
					}
				}

				if (bIsActorComponent) {
					if (UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(Object.Get())) {
						StaticMeshComponent->PostEditImport();
					}
				}
			}

			if (Object != nullptr) return;

			FString ObjectName = JsonValueAsObject->GetStringField(TEXT("ObjectName"));
			FString ObjectPath = JsonValueAsObject->GetStringField(TEXT("ObjectPath"));
			FString ObjectOuter;
			int ObjectIndex = -1;

			if (ObjectName.Contains(".")) {
				ObjectName.Split(".", &ObjectOuter, &ObjectName);
				ObjectName.Split("'", &ObjectName, nullptr);
			}

			if (ObjectName.Contains(":")) {
				ObjectName.Split(":", nullptr, &ObjectName);
				ObjectName.Split("'", &ObjectName, nullptr);
			}

			if (ObjectPath.Contains(".")) {
				FString ObjectIndexString;
				ObjectPath.Split(".", nullptr, &ObjectIndexString);

				ObjectIndex = FCString::Atoi(*ObjectIndexString);
			}

			if (ExportsContainer) {
				{
					FUObjectExport* Export = ExportsContainer->Find(ObjectName);
					if (Export->IsJsonValid() && Export->Object != nullptr) {
						if (UObject* FoundObject = Export->Object) {
							SetObjectPropertyValueChecked(ObjectProperty, OutValue, FoundObject);
						}
					}
				}
			}

			if (ObjectName.Contains(".")) {
				TArray<FString> Parts;
				ObjectName.ParseIntoArray(Parts, TEXT("."), true);

				FString Penultimate = Parts.Num() > 1 ? Parts[Parts.Num() - 2] : TEXT("");
				FString LastSegment = Parts.Num() > 0 ? Parts.Last() : TEXT("");

				ObjectName = LastSegment;
				ObjectOuter = Penultimate;
			}

			if (!ObjectOuter.IsEmpty()) {
				if (ObjectOuter.Contains(":")) {
					ObjectOuter.Split(":", nullptr, &ObjectOuter);
				}
				
				{
					FUObjectExport* Export = ExportsContainer->Find(ObjectName, ObjectOuter);
					if (Export->IsJsonValid() && Export->Object != nullptr) {
						if (UObject* FoundObject = Export->Object) {
							SetObjectPropertyValueChecked(ObjectProperty, OutValue, FoundObject);
						}
					}
				}
			}

			if (FallbackToParentTrace) {
				if (UObject* Parent = ObjectSerializer->Parent) {
					FString Name = Parent->GetName();

					{
						FUObjectExport* Export = ExportsContainer->Find(ObjectName, Name);
						if (Export->IsJsonValid() && Export->Object != nullptr) {
							if (UObject* FoundObject = Export->Object) {
								SetObjectPropertyValueChecked(ObjectProperty, OutValue, FoundObject);
							}
						}
					}
				}
			}

			if (ObjectIndex != -1 && ExportsContainer) {
				{
					FUObjectExport* Export = ExportsContainer->FindByPositionAndName(ObjectIndex, ObjectName);
					if (Export->IsJsonValid() && Export->Object != nullptr) {
						if (UObject* FoundObject = Export->Object) {
							SetObjectPropertyValueChecked(ObjectProperty, OutValue, FoundObject);
						}
					}
				}
			}

			if (PointedObject(ObjectProperty, OutValue) == nullptr) {
				FString Named;

				JsonValueAsObject->TryGetStringField(TEXT("ObjectName"), Named);

				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("\"%s\" names %s, and nothing of that came back"),
					*GetPropertyName(Property).ToString(), Named.IsEmpty() ? TEXT("something it does not name") : *Named);
			}

#if 0
			FUObjectExport NewExport(JsonValueAsObject);

			const TArray<FName> TreeSegments = NewExport.GetOuterTreeSegments();

			if (TreeSegments.Num() > 0) {
				{
					FUObjectExport& FoundExport = ExportsContainer->FindByTreeSegment(TreeSegments);
					if (FoundExport.Object != nullptr) {
						SetObjectPropertyValueChecked(ObjectProperty, OutValue, FoundExport.Object);
					}
				}
			}
#endif
		}
	}
	else if (const FStructProperty* StructProperty = CastField<const FStructProperty>(Property)) {
		
		if (StructProperty->Struct == TBaseStructure<FGuid>::Get() && NewJsonValue->Type == EJson::String) {
			FGuid::Parse(NewJsonValue->AsString(), *static_cast<FGuid*>(OutValue));

			return;
		}

		if (StructProperty->Struct == FGameplayTag::StaticStruct()) {
			FGameplayTag* GameplayTagStr = static_cast<FGameplayTag*>(OutValue);
			FGameplayTag NewTag = RequestOrMakeGameplayTag(NewJsonValue->AsObject()->GetStringField(TEXT("TagName")));
			*GameplayTagStr = NewTag;
			return;
		}

		if (StructProperty->Struct == FGameplayTagContainer::StaticStruct()) {
			FGameplayTagContainer* GameplayTagContainerStr = static_cast<FGameplayTagContainer*>(OutValue);

			auto GameplayTags = JsonValue->AsArray();

			for (TSharedPtr<FJsonValue> GameplayTagValue : GameplayTags) {
				FString GameplayTagString = GameplayTagValue->AsString();
				const FGameplayTag GameplayTag = RequestOrMakeGameplayTag(GameplayTagString);

				if (GameplayTag.IsValid()) GameplayTagContainerStr->AddTag(GameplayTag);
			}

			return;
		}

		if (StructProperty->Struct == FMovieSceneFrameRange::StaticStruct()) {
			FMovieSceneFrameRange* MovieSceneFrameRange = static_cast<FMovieSceneFrameRange*>(OutValue);
			TSharedPtr<FJsonObject> JsonObject = NewJsonValue->AsObject()->GetObjectField(TEXT("Value"));

			FMovieSceneFrameRange Range;

			const auto ReadBound = [](const TSharedPtr<FJsonObject>& Bound) {
				int32 Kind = 0;

				{
					const TSharedPtr<FJsonValue> Said = Bound->TryGetField(TEXT("Type"));
					if (Said.IsValid()) {
						if (Said->Type == EJson::String) {
							FString Spelled = Said->AsString();

							Spelled.Split(TEXT("::"), nullptr, &Spelled);

							Kind = Spelled == TEXT("Inclusive") ? 1 : Spelled == TEXT("Open") ? 2 : 0;
						} else {
							Kind = static_cast<int32>(Said->AsNumber());
						}
					}
				}

				if (Kind == 2) return TRangeBound<FFrameNumber>::Open();

				FFrameNumber BoundFrame;

				{
					const TSharedPtr<FJsonObject>* Held = nullptr;
					if (Bound->TryGetObjectField(TEXT("Value"), Held)) {
						(*Held)->TryGetNumberField(TEXT("Value"), BoundFrame.Value);
					}
				}

				return Kind == 1 ? TRangeBound<FFrameNumber>::Inclusive(BoundFrame) : TRangeBound<FFrameNumber>::Exclusive(BoundFrame);
			};

			{
				const TSharedPtr<FJsonObject>* Bound = nullptr;
				if (JsonObject->TryGetObjectField(TEXT("LowerBound"), Bound)) {
					Range.Value.SetLowerBound(ReadBound(*Bound));
				}
			}

			{
				const TSharedPtr<FJsonObject>* Bound = nullptr;
				if (JsonObject->TryGetObjectField(TEXT("UpperBound"), Bound)) {
					Range.Value.SetUpperBound(ReadBound(*Bound));
				}
			}

			*MovieSceneFrameRange = Range;

			return;
		}

		if (StructProperty->Struct->IsChildOf(TBaseStructure<FSoftObjectPath>::Get())) {
			FString PathString;
			FString SubPath;
			FString Kind;

			if (!ReadSoftReferenceValue(NewJsonValue, PathString, SubPath, Kind)) return;

			if (Kind.IsEmpty()) {
				Kind = StructProperty->Struct->IsChildOf(TBaseStructure<FSoftClassPath>::Get()) ? TEXT("Class") : TEXT("DataAsset");
			}

			*static_cast<FSoftObjectPath*>(OutValue) = PlaceSoftReference(PathString, SubPath, Kind);

			return;
		}

#if UE5_1_BEYOND
		
		if (StructProperty->Struct == TBaseStructure<FTopLevelAssetPath>::Get()) {
			FString PathString;
			FString SubPath;
			FString Kind;

			if (!ReadSoftReferenceValue(NewJsonValue, PathString, SubPath, Kind)) {
				
				const TSharedPtr<FJsonObject>* Fields = nullptr;
				FString Package;
				FString Name;

				if (!NewJsonValue->TryGetObject(Fields) || !(*Fields)->TryGetStringField(TEXT("PackageName"), Package)
					|| !(*Fields)->TryGetStringField(TEXT("AssetName"), Name)) {
					return;
				}

				PathString = Package.IsEmpty() || Package == TEXT("None") ? FString() : Package + TEXT(".") + Name;
			}

			const FString Here = FRRedirects::RedirectReference(PathString);

			FTopLevelAssetPath& Path = *static_cast<FTopLevelAssetPath*>(OutValue);

			Path = Here.IsEmpty() ? FTopLevelAssetPath() : FTopLevelAssetPath(Here);

			return;
		}
#endif
		
		if ((NewJsonValue->Type == EJson::Number || NewJsonValue->Type == EJson::Boolean)
			&& StructProperty->Struct->FindPropertyByName(TEXT("Default")) != nullptr) {
			const TSharedRef<FJsonObject> Wrapped = MakeShared<FJsonObject>();
			Wrapped->SetField(TEXT("Default"), NewJsonValue);
			NewJsonValue = MakeShared<FJsonValueObject>(Wrapped);
		}

		FString OutString;

		if (JsonValue->Type == EJson::String && JsonValue->TryGetString(OutString)) {
			FGuid GUID = StringToGuid(OutString); 

			TSharedRef<FJsonObject> SharedObject = MakeShareable(new FJsonObject());
			SharedObject->SetNumberField(TEXT("A"), GUID.A); SharedObject->SetNumberField(TEXT("B"), GUID.B);
			SharedObject->SetNumberField(TEXT("C"), GUID.C); SharedObject->SetNumberField(TEXT("D"), GUID.D);

			const TSharedRef<FJsonValue> NewValue = MakeShareable(new FJsonValueObject(SharedObject));
			NewJsonValue = NewValue;
		}

		if (StructProperty->Struct == FFontData::StaticStruct()) {
			FFontData* FontData = static_cast<FFontData*>(OutValue);
			TSharedPtr<FJsonObject> JsonObject = NewJsonValue->AsObject();

			if (JsonObject->HasField(TEXT("LocalFontFaceAsset"))) {
				
				FImportIssues::MarkFieldHandled(TEXT("FontData"), TEXT("LocalFontFaceAsset"));
				TSharedPtr<FJsonObject> LocalFontFaceExport = JsonObject->GetObjectField(TEXT("LocalFontFaceAsset"));

				if (Importer == nullptr) {
					Importer = new IImporter();
				}

				TObjectPtr<UFontFace> FontFacePtr;
				
				Importer->SetParent(ObjectSerializer->Parent);
				Importer->LoadExport(&LocalFontFaceExport, FontFacePtr);

				if (UFontFace* FontFace = FontFacePtr.Get()) {
					*FontData = FFontData(FontFace, 0);
				}
			}
		}

		DeserializeStruct(StructProperty->Struct, NewJsonValue->AsObject().ToSharedRef(), OutValue, OptionalOuter);

		if (ConvertOutputRoots.Num() > 0) {
			RemapConvertOutput(StructProperty->Struct, OutValue);
		}

		if (Property->GetCPPType(nullptr, CPPF_None) == TEXT("FExpressionInput")) {
			RemapBreakMaterialAttributesOutput(static_cast<FExpressionInput*>(OutValue));
		}
		
		if (IsStructPropertyADistribution(StructProperty)) {
			if (FRawDistribution* RawDistribution = static_cast<FRawDistribution*>(OutValue)) {
				const bool IsFloat = IsFloatDistribution(StructProperty);

				const TSharedPtr<FJsonObject> Written = NewJsonValue->Type == EJson::Object ? NewJsonValue->AsObject() : nullptr;

				const TSharedPtr<FJsonValue> Named = Written.IsValid() ? Written->TryGetField(TEXT("Distribution")) : nullptr;

				const bool bPackageNamedOne = Named.IsValid() && !Named->IsNull();

				if (!bPackageNamedOne) {
					SetDistribution(RawDistribution, nullptr, IsFloat);
				}

				if (!GetDistribution(RawDistribution, IsFloat)) {
					if (UDistribution* NewDistribution = DecookDistribution(OptionalOuter, *RawDistribution, IsFloat)) {
						SetDistribution(RawDistribution, NewDistribution, IsFloat);
					}
				}
			}
		}
	}
	else if (const FByteProperty* ByteProperty = CastField<const FByteProperty>(Property)) {
		const UEnum* Enum = ByteProperty->Enum;
		int64 Value = INDEX_NONE;
		if (NewJsonValue->Type == EJson::Number) {
			Value = static_cast<int64>(NewJsonValue->AsNumber());
		} else if (NewJsonValue->Type == EJson::String && Enum != nullptr) {
			const FString Written = NewJsonValue->AsString();
			Value = Enum->GetValueByNameString(Written);
			if (Value == INDEX_NONE) {
				
				FString Number = Written;
				FString EnumName;
				if (!Written.Split(TEXT("::"), &EnumName, &Number) || EnumName == Enum->GetName()) {
					int64 Parsed = 0;
					if (LexTryParseString(Parsed, *Number) && Enum->IsValidEnumValue(Parsed)
						&& !Enum->GetNameStringByValue(Parsed).EndsWith(TEXT("_MAX"))) {
						Value = Parsed;
					}
				}
			}
		} else {
			return;
		}

		if (Enum != nullptr && (Value == INDEX_NONE || !Enum->IsValidEnumValue(Value))) {
			
			if (Enum->GetFName() != FName(TEXT("ENodeAdvancedPins"))) {
				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("Unsupported %s value '%s' for %s; kept the current value"),
					*Enum->GetName(), *NewJsonValue->AsString(), *GetPropertyName(ByteProperty).ToString());
			}
			return;
		}

		ByteProperty->SetIntPropertyValue(OutValue, Value);
	}
	else if (const FNumericProperty* NumberProperty = CastField<const FNumericProperty>(Property)) {
		const double NumberValue = NewJsonValue->AsNumber();
		if (NumberProperty->IsFloatingPoint()) {
			NumberProperty->SetFloatingPointPropertyValue(OutValue, NumberValue);
		}
		
		else {
			NumberProperty->SetIntPropertyValue(OutValue, static_cast<int64>(NumberValue));
		}
	}
	else if (const FBoolProperty* BoolProperty = CastField<const FBoolProperty>(Property)) {
		const bool BooleanValue = NewJsonValue->AsBool();
		BoolProperty->SetPropertyValue(OutValue, BooleanValue);
	}
	else if (Property->IsA<FStrProperty>()) {
		const FString StringValue = NewJsonValue->AsString();
		*static_cast<FString*>(OutValue) = StringValue;
	}
	else if (const FEnumProperty* EnumProperty = CastField<const FEnumProperty>(Property)) {
		
		if (NewJsonValue->Type == EJson::Number) {
			const int64 NumberValue = static_cast<int64>(NewJsonValue->AsNumber());

			if (EnumProperty->GetEnum() != nullptr && !EnumProperty->GetEnum()->IsValidEnumValue(NumberValue)) {
				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("\"%s\" is a %s, which has no %lld, so it was left as it was built"), *GetPropertyName(EnumProperty).ToString(), *EnumProperty->GetEnum()->GetName(), NumberValue);

				return;
			}

			EnumProperty->GetUnderlyingProperty()->SetIntPropertyValue(OutValue, NumberValue);

			return;
		}

		FString EnumAsString = NewJsonValue->AsString();

		if (EnumAsString.Contains("::")) {
			EnumAsString.Split("::", nullptr, &EnumAsString);
		}
		
		int64 EnumerationValue = EnumProperty->GetEnum()->GetValueByNameString(EnumAsString);

		if (EnumerationValue != INDEX_NONE) {
			EnumProperty->GetUnderlyingProperty()->SetIntPropertyValue(OutValue, EnumerationValue);
		}
	}
	else if (Property->IsA<FNameProperty>()) {
		
		const FString NameString = NewJsonValue->AsString();
		*static_cast<FName*>(OutValue) = *NameString;
	}
	else if (const FTextProperty* TextProperty = CastField<const FTextProperty>(Property)) {
		{
			FText Read;
			if (ReadText(NewJsonValue, Read)) {
				TextProperty->SetPropertyValue(OutValue, Read);
			} else if (!NewJsonValue->IsNull()) {
				FImportIssues::Report(EImportIssue::Data, TEXT("Text could not be read, and was left as it was built"), Property->GetName());
			}
		}
	}
	
#if !UE4_24_BELOW
	else if (CastField<const FFieldPathProperty>(Property)) {
		FFieldPath FieldPath;

		if (NewJsonValue->Type == EJson::String) {
			FieldPath.Generate(*NewJsonValue->AsString());
		} else if (NewJsonValue->Type == EJson::Object) {
			const TSharedPtr<FJsonObject> Said = NewJsonValue->AsObject();

			FString Name;
			FString Where;

			Said->TryGetStringField(TEXT("ObjectName"), Name);
			Said->TryGetStringField(TEXT("ObjectPath"), Where);

			if (Name.Contains(TEXT("'"))) {
				Name.Split(TEXT("'"), nullptr, &Name);
				Name.Split(TEXT("'"), &Name, nullptr, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			}

			FString Holder;
			FString Named;

			if (!Name.Split(TEXT(":"), &Holder, &Named)) {
				Named = Name;
			}

			FString Package = Where;

			{
				int32 Dot;
				if (Where.FindChar(TEXT('.'), Dot)) {
					Package = Where.Left(Dot);
				}
			}

			UStruct* Holds = nullptr;

			if (!Holder.IsEmpty() && !Package.IsEmpty()) {
				Holds = FindObject<UStruct>(nullptr, *(Package + TEXT(".") + Holder));

				if (Holds == nullptr) {
					if (Importer == nullptr) {
						Importer = new IImporter();
					}

					Importer->SetParent(ObjectSerializer->Parent);

					TSharedPtr<FJsonObject> Points = MakeShared<FJsonObject>();

					Points->SetStringField(TEXT("ObjectName"), FString::Printf(TEXT("Class'%s'"), *Holder));
					Points->SetStringField(TEXT("ObjectPath"), Where);

					TObjectPtr<UObject> Found = nullptr;

					Importer->LoadExport(&Points, Found);

					Holds = Cast<UStruct>(Found.Get());
				}
			}

			if (FProperty* Points = Holds != nullptr && !Named.IsEmpty() ? FindFProperty<FProperty>(Holds, *Named) : nullptr) {
				FieldPath = FFieldPath(Points);
			} else if (!Named.IsEmpty()) {
				UE_LOG(LogReflectionPropertySerializer, Warning, TEXT("\"%s\" points at \"%s\" of \"%s\", and %s"),
					*GetPropertyName(Property).ToString(), *Named, Holder.IsEmpty() ? TEXT("nothing") : *Holder,
					Holds != nullptr ? TEXT("what holds it has nothing of that name") : TEXT("this build hasn't got what holds it"));
			}
		}

		*static_cast<FFieldPath*>(OutValue) = FieldPath;
	}
#endif
	else {
		FImportIssues::Report(EImportIssue::Data, TEXT("Unsupported property type"),
			FString::Printf(TEXT("%s (%s)"), *Property->GetName(), *Property->GetClass()->GetName()));
	}
}

void UPropertySerializer::DisablePropertySerialization(const UStruct* Struct, const FName PropertyName) {
	FProperty* Property = Struct->FindPropertyByName(PropertyName);
	checkf(Property, TEXT("Cannot find Property %s in Struct %s"), *PropertyName.ToString(), *Struct->GetPathName());
	BlacklistedProperties.Add(Property);
}

void UPropertySerializer::AddStructSerializer(UScriptStruct* Struct, const TSharedPtr<FStructSerializer>& Serializer) {
	StructSerializers.Add(Struct, Serializer);
}

bool UPropertySerializer::ShouldDeserializeProperty(FProperty* Property) const {
	
	if (Property->HasAnyPropertyFlags(CPF_Deprecated)) {
		return false;
	}
	
	if (this != nullptr && this && BlacklistedProperties.IsValidIndex(0) && BlacklistedProperties.Contains(Property)) {
		return false;
	}
	
	return true;
}

void UPropertySerializer::DeserializeStruct(UScriptStruct* Struct, const TSharedRef<FJsonObject>& Properties, void* OutValue, UObject* OptionalOuter) const {
	FStructSerializer* StructSerializer = GetStructSerializer(Struct);
	StructSerializer->Deserialize(Struct, OutValue, Properties, OptionalOuter);
}

FStructSerializer* UPropertySerializer::GetStructSerializer(const UScriptStruct* Struct) const {
	check(Struct);

	for (const UStruct* Walk = Struct; Walk != nullptr; Walk = Walk->GetSuperStruct()) {
		const UScriptStruct* AsScriptStruct = Cast<UScriptStruct>(Walk);

		if (AsScriptStruct == nullptr) continue;

		if (TSharedPtr<FStructSerializer> const* StructSerializer = StructSerializers.Find(const_cast<UScriptStruct*>(AsScriptStruct))) {
			if (ensure(StructSerializer->IsValid())) {
				return StructSerializer->Get();
			}
		}
	}

	return FallbackStructSerializer.Get();
}

#if UE5_2_BEYOND
UE_ENABLE_OPTIMIZATION
#else
PRAGMA_ENABLE_OPTIMIZATION
#endif
