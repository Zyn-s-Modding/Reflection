/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Types/Materials/MaterialImporter.h"
#include "RenderingThread.h"
#include "Importers/Types/Materials/MaterialStubs.h"

/* Include Material.h (depends on UE Version) */
#if (ENGINE_UE5 && ENGINE_MINOR_VERSION < 3) || ENGINE_UE4
#include "Materials/Material.h"
#else
#include "MaterialDomain.h"
#endif

/* Cached expression data, and the header holding it, only exist from 4.25 on */
#if !UE4_24_BELOW
#include "MaterialCachedData.h"
#endif
#include "Factories/MaterialFactoryNew.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Engine/Texture.h"
#include "Settings/ReflectionSettings.h"
#include "Modules/Cloud/Cloud.h"
#include "Engine/Log.h"

#if ENGINE_UE5
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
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

#if ENGINE_UE5
class UMaterialAccessor final : public UMaterial {
public:
	FMaterialCachedExpressionData* GetCachedExpressionDataRef() const {
		return CachedExpressionData.Get();
	}
};
#endif

UObject* IMaterialImporter::CreateAsset(UObject* CreatedAsset) {
	/* Reflected again over one that is already loaded.
	 *
	 * The factory would build the new material in the old one's memory, tearing it down underneath
	 * every component still drawing with it. Those keep pointing at a render proxy that no longer
	 * exists, and the next time the scene caches their draw commands it calls through it and the
	 * editor goes down on a render worker. The material already there is rebuilt in place instead,
	 * with the render thread caught up first and the edit bracketed the way the engine expects. */
	if (UMaterial* Existing = FindObject<UMaterial>(GetPackage(), *GetAssetName())) {
		bReplacingLoaded = true;

		FlushRenderingCommands();
		Existing->PreEditChange(nullptr);

		return IImporter::CreateAsset(Existing);
	}

	/* Create Material Factory (factory automatically creates the Material) */
	UMaterialFactoryNew* MaterialFactory = NewObject<UMaterialFactoryNew>();
	UMaterial* Material = Cast<UMaterial>(MaterialFactory->FactoryCreateNew(UMaterial::StaticClass(), GetPackage(), *GetAssetName(), RF_Standalone | RF_Public, nullptr, GWarn));

	return IImporter::CreateAsset(Material);
}

bool IMaterialImporter::Import() {
	UMaterial* Material = Create<UMaterial>();

	/* Clear any default expressions the engine adds */
#if UE5_1_BEYOND
	Material->GetExpressionCollection().Empty();
#else
	Material->Expressions.Empty();
#endif

	/* Define material data from the JSON */
	FUObjectExportContainer* ExpressionContainer = new FUObjectExportContainer();
	TSharedPtr<FJsonObject> Props = FindMaterialData(GetAssetType(), ExpressionContainer);

	if (!HasExpressionList(Props) && Cloud::Status::IsOpened()) {
		const FString Path = GetPackage()->GetPathName();
		const TSharedPtr<FJsonObject> Reconstructed = Cloud::Export::GetReconstructedMaterialBlocking(Path);
		const TArray<TSharedPtr<FJsonValue>>* ReconstructedExports = nullptr;

		if (Reconstructed.IsValid() && Reconstructed->TryGetArrayField(TEXT("exports"), ReconstructedExports) && ReconstructedExports->Num() > 0) {
			GetContainer()->Append(*ReconstructedExports);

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

	/* Whatever would be built out of a list with holes in it is not this material */
	if (HasNullExpressions(Props)) {
		ReportNullExpressions();

		return false;
	}

	/* Map out each expression for easier access */
	ConstructExpressions(ExpressionContainer);

	const UReflectionSettings* Settings = GetSettings();
	
	/* If Missing Material Data */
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

	/* Iterate through all the expressions, and set properties */
	PropagateExpressions(ExpressionContainer);

#if ENGINE_UE5
	for (FUObjectExport* Export : ExpressionContainer->Exports) {
		UMaterialExpressionSetMaterialAttributes* Set = Export->Get<UMaterialExpressionSetMaterialAttributes>();
		const TArray<TSharedPtr<FJsonValue>>* Names = nullptr;

		if (Set == nullptr || !Export->GetProperties()->TryGetArrayField(TEXT("AttributeSetNames"), Names)) continue;

		Set->AttributeSetTypes.Reset();

		for (const TSharedPtr<FJsonValue>& Name : *Names) {
			const int64 Property = StaticEnum<EMaterialProperty>()->GetValueByNameString(TEXT("MP_") + Name->AsString());

			Set->AttributeSetTypes.Add(Property != INDEX_NONE ? FMaterialAttributeDefinitionMap::GetID(static_cast<EMaterialProperty>(Property)) : FGuid());
		}

		while (Set->Inputs.Num() < Set->AttributeSetTypes.Num() + 1) {
			Set->Inputs.AddDefaulted();
		}
	}
#endif

	/* A cooked material keeps what it samples only in its cached expression data: the texture
	 * expressions themselves come back holding nothing. Where there is one of each, the one
	 * texture can only be the one expression's */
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
	
	/* Connect all pins using deserializer */
	GetObjectSerializer()->DeserializeObjectProperties(RawConnectionData, EditorOnlyData);

	/* CustomizedUVs defined here */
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

	/* Everything is wired by this point, which is what dropping an output needs */
	PruneMissingMaterialAttributes(Material, EditorOnlyData);
	RebuildFunctionCalls(Material, EditorOnlyData);

	/* Handle edit changes, and add it to the content browser */
	/* Compiled and saved once, at the end, when the graph is whole */
	if (!OnAssetCreation(Material, true)) return false;

	const TSharedPtr<FJsonObject>* ShadingModelsPtr;
	
	if (GetAssetData()->TryGetObjectField(TEXT("ShadingModels"), ShadingModelsPtr)) {
		int ShadingModelField;
		
		if (ShadingModelsPtr->Get()->TryGetNumberField(TEXT("ShadingModelField"), ShadingModelField)) {
#if UE5_1_BEYOND
			Material->GetShadingModels().SetShadingModelField(ShadingModelField);
#else
			/* Not to sure what to do in UE4, no function exists to override it. */
#endif
		}
	}

	/* Deserialize any properties */
	GetObjectSerializer()->DeserializeObjectProperties(GetAssetData(), Material);

#if ENGINE_UE5
	/* Update Cached Expression Data */
	if (AssetExport->GetJsonObject().Has("CachedExpressionData")) {
		FUObjectJsonValueExport CachedExpressionData = AssetExport->GetJsonObject().GetObject("CachedExpressionData");

		UMaterialAccessor* Accessor = Cast<UMaterialAccessor>(Material);
		FMaterialCachedExpressionData* CachedData = Accessor->GetCachedExpressionDataRef();

		/*GetPropertySerializer()->DeserializeStruct(FMaterialCachedExpressionData::StaticStruct(), CachedExpressionData.JsonObject.ToSharedRef(), CachedData);*/
	}
#endif
	
	/* Move Material Result Node ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
	UMaterialExpression* PositionalExpression = EditorOnlyData->BaseColor.Expression;
	if (UMaterialExpression* MaterialAttributes = EditorOnlyData->MaterialAttributes.Expression) {
		if (Material->bUseMaterialAttributes) {
			PositionalExpression = MaterialAttributes;
		}
	}

	if (!PositionalExpression) {
		PositionalExpression = EditorOnlyData->EmissiveColor.Expression;
	}

	if (PositionalExpression) {
		Material->EditorX = PositionalExpression->MaterialExpressionEditorX + PositionalExpression->GetWidth() * 2.5;
		Material->EditorY = PositionalExpression->MaterialExpressionEditorY;
	}
	/* Move Material Result Node ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */

	/* Cached expression data arrived in 4.25; before that ForceRecompileForRendering below is
	 * what walks the expressions the importer just built */
#if !UE4_24_BELOW
	Material->UpdateCachedExpressionData();
#endif

	/* A material only just made has nothing drawing with it, so there are no render states to take
	 * down and build again. Doing it anyway walks every primitive in the editor's worlds. */
	const uint32 UpdateOptions = bReplacingLoaded
		? static_cast<uint32>(FMaterialUpdateContext::EOptions::Default)
		: static_cast<uint32>(FMaterialUpdateContext::EOptions::Default & ~FMaterialUpdateContext::EOptions::RecreateRenderStates);

	FMaterialUpdateContext MaterialUpdateContext(UpdateOptions);
	MaterialUpdateContext.AddMaterial(Material);

	/* From 5.0 PostEditChange below updates the cached expression data and caches the shaders, which
	 * is all ForceRecompileForRendering does, so calling both compiled every material twice */
#if !ENGINE_UE5
	Material->ForceRecompileForRendering();
#endif

	Material->PostEditChange();
	Material->MarkPackageDirty();
	Material->PreEditChange(nullptr);

	Save();

	return true;
}