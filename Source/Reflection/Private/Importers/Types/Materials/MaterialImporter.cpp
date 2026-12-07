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

#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#if ENGINE_UE5
#include "Materials/MaterialAttributeDefinitionMap.h"
#else
/* UE4 keeps the attribute map beside the material shader code */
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

/* An input that names the node feeding it and points at nothing.
 *
 * A 4.x cook can keep every expression, so the list has no holes in it, and still cut the inputs
 * loose: each one keeps the name of what fed it and drops the reference. Built from that as it
 * stands, every node is there and nothing reaches the material, which draws flat grey. */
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

	/* Reflected again over itself: the last import's nodes are still the material's subobjects
	 * even with the list emptied. Left there, anything naming one of them by path (the cooked
	 * expression list does) finds it and brings it back beside the new graph. */
	if (bReplacingLoaded) {
		/* And its pins and parameter table still name them. A pin the new graph leaves unwired
		 * would keep pointing at a node no longer in the material, and the material editor
		 * goes down building the graph around it. */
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

	/* Define material data from the JSON */
	FUObjectExportContainer* ExpressionContainer = new FUObjectExportContainer();
	TSharedPtr<FJsonObject> Props = FindMaterialData(GetAssetType(), ExpressionContainer);

	/* A cooked material carries no expressions (5.x drops the list, 4.x keeps it with every entry
	 * nulled), so either way the graph is asked of Mirror, which rebuilds it from the shaders */
	if ((!HasExpressionList(Props) || HasNullExpressions(Props) || HasUnreferencedInputs(Props)) && Cloud::Status::IsOpened()) {
		const FString Path = GetPackage()->GetPathName();
		const TSharedPtr<FJsonObject> Reconstructed = Cloud::Export::GetReconstructedMaterialBlocking(Path);
		const TArray<TSharedPtr<FJsonValue>>* ReconstructedExports = nullptr;

		if (Reconstructed.IsValid() && Reconstructed->TryGetArrayField(TEXT("exports"), ReconstructedExports) && ReconstructedExports->Num() > 0) {
			/* The rebuilt graph stands in for the whole expression list. A 4.x cook still keeps the
			 * odd expression the runtime wanted (parameters, mostly), and left in they come through
			 * a second time beside the rebuilt ones, unconnected. Mirror carries what they knew
			 * (their GUIDs and groups) over to the nodes it makes for them. */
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

	/* Pins named by attribute (UE5's AttributeSetNames, which a rebuilt graph also writes) are
	 * turned into the GUIDs this engine keys them by. A 4.x node builds a pin for every input past
	 * the first from AttributeSetTypes, so one left empty is read past its end when the graph opens. */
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

	/* Deserialize any properties.
	 *
	 * A 4.x cooked material keeps its expression list on the material itself, nulled but for the odd
	 * survivor. Once the graph has been rebuilt that list is the cooked one, not ours: applied here it
	 * would put the survivors back into the material beside the rebuilt nodes. */
	TSharedPtr<FJsonObject> AssetProperties = GetAssetData();

	if (bUsedReconstruction && AssetProperties.IsValid()) {
		AssetProperties = MakeShareable(new FJsonObject(*AssetProperties));
		AssetProperties->RemoveField(TEXT("Expressions"));
		AssetProperties->RemoveField(TEXT("ExpressionCollection"));
		AssetProperties->RemoveField(TEXT("EditorComments"));
	}

	GetObjectSerializer()->DeserializeObjectProperties(AssetProperties, Material);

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

	/* Neither wired (a rebuilt graph leaves both empty where they were only defaults): whichever
	 * wired node sits furthest right, so the result lands beside the graph and not wherever it was */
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
		/* Mirror lays a rebuilt graph out in columns running left from zero, and what feeds Base
		 * Color is not always in the rightmost one: a texture read by both Base Color and a Multiply
		 * on Specular sits a column further out. Measured from it, the result lands on top of that
		 * column. So it goes right of the rightmost node, level with the topmost one wired to it. */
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