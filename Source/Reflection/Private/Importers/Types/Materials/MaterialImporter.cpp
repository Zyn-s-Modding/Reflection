
#include "Importers/Types/Materials/MaterialImporter.h"
#include "RenderingThread.h"
#include "Importers/Types/Materials/MaterialStubs.h"

#if (ENGINE_UE5 && ENGINE_MINOR_VERSION < 3) || ENGINE_UE4
#include "Materials/Material.h"
#else
#include "MaterialDomain.h"
#endif

#if !UE4_24_BELOW
#include "MaterialCachedData.h"
#endif
#include "Factories/MaterialFactoryNew.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Engine/Texture.h"
#include "Settings/ReflectionSettings.h"
#include "Modules/Cloud/Cloud.h"
#include "Engine/Log.h"

#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#if ENGINE_UE5
#include "Materials/MaterialAttributeDefinitionMap.h"
#else

#include "MaterialShared.h"
#endif

static bool HasExpressionList(const TSharedPtr<FJsonObject>& Properties) {
	if (!Properties.IsValid()) return false;

	const TArray<TSharedPtr<FJsonValue>>* Expressions = nullptr;
	const TSharedPtr<FJsonObject>* ExpressionCollection = nullptr;

	if (Properties->TryGetObjectField(TEXT("ExpressionCollection"), ExpressionCollection)) {
		(*ExpressionCollection)->TryGetArrayField(TEXT("Expressions"), Expressions);
	} else {
		Properties->TryGetArrayField(TEXT("Expressions"), Expressions);
	}

	return Expressions != nullptr && Expressions->Num() > 0;
}

static bool HasUnreferencedInputs(const TSharedPtr<FJsonObject>& Properties) {
	if (!Properties.IsValid()) return false;

	for (const TPair<FString, TSharedPtr<FJsonValue>>& Each : Properties->Values) {
		const TSharedPtr<FJsonObject> Input = Each.Value.IsValid() && Each.Value->Type == EJson::Object ? Each.Value->AsObject() : nullptr;

		if (!Input.IsValid() || !Input->HasField(TEXT("Expression"))) continue;

		const TSharedPtr<FJsonValue> Expression = Input->TryGetField(TEXT("Expression"));
		FString Named;

		if ((!Expression.IsValid() || Expression->IsNull()) && Input->TryGetStringField(TEXT("ExpressionName"), Named) && !Named.IsEmpty() && Named != TEXT("None")) {
			return true;
		}
	}

	return false;
}

#if ENGINE_UE5
class UMaterialAccessor final : public UMaterial {
public:
	FMaterialCachedExpressionData* GetCachedExpressionDataRef() const {
		return CachedExpressionData.Get();
	}
};
#endif

UObject* IMaterialImporter::CreateAsset(UObject* CreatedAsset) {
	
	if (UMaterial* Existing = FindObject<UMaterial>(GetPackage(), *GetAssetName())) {
		bReplacingLoaded = true;

		FlushRenderingCommands();
		Existing->PreEditChange(nullptr);

		return IImporter::CreateAsset(Existing);
	}

	UMaterialFactoryNew* MaterialFactory = NewObject<UMaterialFactoryNew>();
	UMaterial* Material = Cast<UMaterial>(MaterialFactory->FactoryCreateNew(UMaterial::StaticClass(), GetPackage(), *GetAssetName(), RF_Standalone | RF_Public, nullptr, GWarn));

	return IImporter::CreateAsset(Material);
}

bool IMaterialImporter::Import() {
	UMaterial* Material = Create<UMaterial>();

#if UE5_1_BEYOND
	Material->GetExpressionCollection().Empty();
#else
	Material->Expressions.Empty();
#endif

	if (bReplacingLoaded) {
		
		for (int32 Property = 0; Property < MP_MAX; Property++) {
			if (FExpressionInput* Input = Material->GetExpressionInputForProperty(static_cast<EMaterialProperty>(Property))) {
				Input->Expression = nullptr;
				Input->OutputIndex = 0;
			}
		}

		Material->EditorParameters.Empty();

		TArray<UObject*> Inner;
		GetObjectsWithOuter(Material, Inner, false);

		for (UObject* Object : Inner) {
			if (UMaterialExpression* Stale = Cast<UMaterialExpression>(Object)) {
				Stale->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_ForceNoResetLoaders);
			}
		}
	}

	FUObjectExportContainer* ExpressionContainer = new FUObjectExportContainer();
	TSharedPtr<FJsonObject> Props = FindMaterialData(GetAssetType(), ExpressionContainer);

	if ((!HasExpressionList(Props) || HasNullExpressions(Props) || HasUnreferencedInputs(Props)) && Cloud::Status::IsOpened()) {
		const FString Path = GetPackage()->GetPathName();
		const TSharedPtr<FJsonObject> Reconstructed = Cloud::Export::GetReconstructedMaterialBlocking(Path);
		const TArray<TSharedPtr<FJsonValue>>* ReconstructedExports = nullptr;

		if (Reconstructed.IsValid() && Reconstructed->TryGetArrayField(TEXT("exports"), ReconstructedExports) && ReconstructedExports->Num() > 0) {
			
			const int Superseded = GetContainer()->RemoveExportsOfTypeStartingWith(TEXT("MaterialExpression"));

			if (Superseded > 0) {
				UE_LOG(LogReflection, Verbose, TEXT("Dropped %d cooked expression(s) from %s in favour of the rebuilt graph"), Superseded, *Path);
			}

			GetContainer()->Append(*ReconstructedExports);
			bUsedReconstruction = true;

			delete ExpressionContainer;
			ExpressionContainer = new FUObjectExportContainer();
			Props = FindMaterialData(GetAssetType(), ExpressionContainer);

			const TArray<TSharedPtr<FJsonValue>>* Warnings = nullptr;
			if (Reconstructed->TryGetArrayField(TEXT("warnings"), Warnings)) {
				for (const TSharedPtr<FJsonValue>& Warning : *Warnings) {
					UE_LOG(LogReflection, Warning, TEXT("Reconstructed material %s: %s"), *Path, *Warning->AsString());
				}
			}

			UE_LOG(LogReflection, Log, TEXT("Reconstructed material %s from its shaders (%d expressions)"), *Path, ExpressionContainer->Num());
		}
	}

	if (HasNullExpressions(Props)) {
		ReportNullExpressions();

		return false;
	}

	ConstructExpressions(ExpressionContainer);

	const UReflectionSettings* Settings = GetSettings();
	
	if (ExpressionContainer->Num() == 0) {
#if ENGINE_UE5
		if (GetModdingAssetSettings().Material.Stubs) {
			CreateStubs(this);
			ReportCreatedStubs();
		}
		else {
#endif
			ReportMaterialDataMissing();
#if ENGINE_UE5
			return false;
		}
#endif
	}

	PropagateExpressions(ExpressionContainer);

#if ENGINE_UE5
	const UEnum* MaterialPropertyEnum = StaticEnum<EMaterialProperty>();
#else
	const UEnum* MaterialPropertyEnum = FindObject<UEnum>(ANY_PACKAGE, TEXT("EMaterialProperty"), true);
#endif
	for (FUObjectExport* Export : ExpressionContainer->Exports) {
		if (MaterialPropertyEnum == nullptr) break;

		UMaterialExpressionSetMaterialAttributes* Set = Export->Get<UMaterialExpressionSetMaterialAttributes>();
		const TArray<TSharedPtr<FJsonValue>>* Names = nullptr;

		if (Set == nullptr || !Export->GetProperties()->TryGetArrayField(TEXT("AttributeSetNames"), Names)) continue;

		Set->AttributeSetTypes.Reset();

		for (const TSharedPtr<FJsonValue>& Name : *Names) {
			const int64 Property = MaterialPropertyEnum->GetValueByNameString(TEXT("MP_") + Name->AsString());

			Set->AttributeSetTypes.Add(Property != INDEX_NONE ? FMaterialAttributeDefinitionMap::GetID(static_cast<EMaterialProperty>(Property)) : FGuid());
		}

		while (Set->Inputs.Num() < Set->AttributeSetTypes.Num() + 1) {
			Set->Inputs.AddDefaulted();
		}
	}

	if (AssetExport->GetJsonObject().Has("CachedExpressionData")) {
		const TSharedPtr<FJsonObject> Cached = AssetExport->GetJsonObject().GetObject("CachedExpressionData").JsonObject;
		const TArray<TSharedPtr<FJsonValue>>* Referenced = nullptr;

		if (Cached.IsValid() && Cached->TryGetArrayField(TEXT("ReferencedTextures"), Referenced) && Referenced->Num() == 1) {
			TArray<UMaterialExpressionTextureBase*> Sampling;

#if UE5_1_BEYOND
			for (UMaterialExpression* Expression : Material->GetExpressions()) {
#else
			for (UMaterialExpression* Expression : Material->Expressions) {
#endif
				if (UMaterialExpressionTextureBase* TextureExpression = Cast<UMaterialExpressionTextureBase>(Expression)) {
					Sampling.Add(TextureExpression);
				}
			}

			if (Sampling.Num() == 1 && Sampling[0]->Texture == nullptr) {
				const TSharedPtr<FJsonObject> Reference = (*Referenced)[0]->AsObject();
				TObjectPtr<UTexture> Texture = nullptr;

				LoadExport<UTexture>(&Reference, Texture);

				if (Texture != nullptr) {
					Sampling[0]->Texture = Texture;
				}
			}
		}
	}

#if UE5_1_BEYOND
	UMaterialEditorOnlyData* EditorOnlyData = Material->GetEditorOnlyData();
#else
	UMaterial* EditorOnlyData = Material;
#endif
	
	TArray<FString> IgnoredProperties = TArray<FString> {
		"ParameterGroupData",
		"ExpressionCollection",
		"CustomizedUVs"
	};

	const TSharedPtr<FJsonObject> RawConnectionData = TSharedPtr<FJsonObject>(Props);
	for (FString Property : IgnoredProperties) {
		if (RawConnectionData->HasField(Property)) {
			RawConnectionData->RemoveField(Property);
		}
	}
	
	GetObjectSerializer()->DeserializeObjectProperties(RawConnectionData, EditorOnlyData);

	const TArray<TSharedPtr<FJsonValue>>* InputsPtr;
	
	if (Props->TryGetArrayField(TEXT("CustomizedUVs"), InputsPtr)) {
		int i = 0;
		for (const auto& InputValue : *InputsPtr) {
			FJsonObject* InputObject = InputValue->AsObject().Get();
			FName InputExpressionName = GetExpressionName(InputObject);

			if (ExpressionContainer->Contains(InputExpressionName)) {
				FExpressionInput Input = PopulateExpressionInput(InputObject, ExpressionContainer->Find<UMaterialExpression>(InputExpressionName));
				RemapConvertOutput(Input);

				EditorOnlyData->CustomizedUVs[i] = *reinterpret_cast<FVector2MaterialInput*>(&Input);
			}
			i++;
		}
	}

	const TArray<TSharedPtr<FJsonValue>>* StringParameterGroupData;
	if (Props->TryGetArrayField(TEXT("ParameterGroupData"), StringParameterGroupData)) {
		TArray<FParameterGroupData> ParameterGroupData;

		for (const auto& ParameterGroupDataObject : *StringParameterGroupData) {
			if (ParameterGroupDataObject->IsNull()) continue;
			FParameterGroupData GroupData;

			FString GroupName;
			if (ParameterGroupDataObject->AsObject()->TryGetStringField(TEXT("GroupName"), GroupName)) GroupData.GroupName = GroupName;
			int GroupSortPriority;
			if (ParameterGroupDataObject->AsObject()->TryGetNumberField(TEXT("GroupSortPriority"), GroupSortPriority)) GroupData.GroupSortPriority = GroupSortPriority;

			ParameterGroupData.Add(GroupData);
		}

		EditorOnlyData->ParameterGroupData = ParameterGroupData;
	}

	PruneMissingMaterialAttributes(Material, EditorOnlyData);
	RebuildFunctionCalls(Material, EditorOnlyData);

	if (!OnAssetCreation(Material, true)) return false;

	const TSharedPtr<FJsonObject>* ShadingModelsPtr;
	
	if (GetAssetData()->TryGetObjectField(TEXT("ShadingModels"), ShadingModelsPtr)) {
		int ShadingModelField;
		
		if (ShadingModelsPtr->Get()->TryGetNumberField(TEXT("ShadingModelField"), ShadingModelField)) {
#if UE5_1_BEYOND
			Material->GetShadingModels().SetShadingModelField(ShadingModelField);
#else
			
#endif
		}
	}

	TSharedPtr<FJsonObject> AssetProperties = GetAssetData();

	if (bUsedReconstruction && AssetProperties.IsValid()) {
		AssetProperties = MakeShareable(new FJsonObject(*AssetProperties));
		AssetProperties->RemoveField(TEXT("Expressions"));
		AssetProperties->RemoveField(TEXT("ExpressionCollection"));
		AssetProperties->RemoveField(TEXT("EditorComments"));

		/* On UE4, pin connections (FExpressionInput) live on UMaterial itself rather than on a
		 * separate EditorOnlyData object.  The raw export carries those pins with null Expression
		 * references, which would overwrite the connections that reconstruction just set.  Strip
		 * every field that looks like an ExpressionInput so only scalar properties survive. */
		TArray<FString> PinFields;
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Field : AssetProperties->Values) {
			if (!Field.Value.IsValid() || Field.Value->Type != EJson::Object) continue;
			if (Field.Value->AsObject()->HasField(TEXT("Expression")))
				PinFields.Add(Field.Key);
		}
		for (const FString& Pin : PinFields) AssetProperties->RemoveField(Pin);
	}

	GetObjectSerializer()->DeserializeObjectProperties(AssetProperties, Material);

#if ENGINE_UE5
	
	if (AssetExport->GetJsonObject().Has("CachedExpressionData")) {
		FUObjectJsonValueExport CachedExpressionData = AssetExport->GetJsonObject().GetObject("CachedExpressionData");

		UMaterialAccessor* Accessor = Cast<UMaterialAccessor>(Material);
		FMaterialCachedExpressionData* CachedData = Accessor->GetCachedExpressionDataRef();

	}
#endif
	
	UMaterialExpression* PositionalExpression = EditorOnlyData->BaseColor.Expression;
	if (UMaterialExpression* MaterialAttributes = EditorOnlyData->MaterialAttributes.Expression) {
		if (Material->bUseMaterialAttributes) {
			PositionalExpression = MaterialAttributes;
		}
	}

	if (!PositionalExpression) {
		PositionalExpression = EditorOnlyData->EmissiveColor.Expression;
	}

	if (!PositionalExpression) {
		for (int32 Property = 0; Property < MP_MAX; Property++) {
			const FExpressionInput* Input = Material->GetExpressionInputForProperty(static_cast<EMaterialProperty>(Property));
			UMaterialExpression* Wired = Input ? Input->Expression : nullptr;

			if (Wired && (!PositionalExpression || Wired->MaterialExpressionEditorX > PositionalExpression->MaterialExpressionEditorX)) {
				PositionalExpression = Wired;
			}
		}
	}

	if (bUsedReconstruction) {
		
		int32 Right = MIN_int32;
		int32 Top = MAX_int32;

#if UE5_1_BEYOND
		for (UMaterialExpression* Expression : Material->GetExpressions()) {
#else
		for (UMaterialExpression* Expression : Material->Expressions) {
#endif
			if (Expression) Right = FMath::Max(Right, Expression->MaterialExpressionEditorX);
		}

		for (int32 Property = 0; Property < MP_MAX; Property++) {
			const FExpressionInput* Input = Material->GetExpressionInputForProperty(static_cast<EMaterialProperty>(Property));
			if (Input && Input->Expression) Top = FMath::Min(Top, Input->Expression->MaterialExpressionEditorY);
		}

		if (Right != MIN_int32) {
			Material->EditorX = Right + 300;
			Material->EditorY = Top != MAX_int32 ? Top : 0;
		}
	} else if (PositionalExpression) {
		Material->EditorX = PositionalExpression->MaterialExpressionEditorX + PositionalExpression->GetWidth() * 2.5;
		Material->EditorY = PositionalExpression->MaterialExpressionEditorY;
	}
	
#if !UE4_24_BELOW
	Material->UpdateCachedExpressionData();
#endif

	const uint32 UpdateOptions = bReplacingLoaded
		? static_cast<uint32>(FMaterialUpdateContext::EOptions::Default)
		: static_cast<uint32>(FMaterialUpdateContext::EOptions::Default & ~FMaterialUpdateContext::EOptions::RecreateRenderStates);

	FMaterialUpdateContext MaterialUpdateContext(UpdateOptions);
	MaterialUpdateContext.AddMaterial(Material);

#if !ENGINE_UE5
	Material->ForceRecompileForRendering();
#endif

	Material->PostEditChange();
	Material->MarkPackageDirty();
	Material->PreEditChange(nullptr);

	Save();

	return true;
}
