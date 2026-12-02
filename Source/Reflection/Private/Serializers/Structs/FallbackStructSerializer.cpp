/* Copyright Reflection Contributors 2024-2026 */

#include "Serializers/Structs/FallbackStructSerializer.h"

#include "Serializers/PropertySerializer.h"
#include "Importers/Constructor/ImportIssues.h"

void FFallbackStructSerializer::Deserialize(UScriptStruct* Struct, void* StructValue, const TSharedPtr<FJsonObject> JsonValue, UObject* OptionalOuter) {
	if (JsonValue.IsValid()) FImportIssues::ReportUnplacedFields(Struct, *JsonValue);

	for (FProperty* Property = Struct->PropertyLink; Property; Property = Property->PropertyLinkNext) {
		FString PropertyName = Property->GetName();
		FString ValueName = PropertyName;

#if ENGINE_UE5
		if (Struct->IsChildOf(FPostProcessSettings::StaticStruct())) {
			TArray<FString> DeprecatedInUE5 = {
				"bOverride_BloomConvolutionPreFilter",
				"bOverride_AutoExposureCalibrationConstant",
				"bOverride_LocalExposureContrastScale",
				"bOverride_GrainIntensity",
				"bOverride_GrainJitter",
				"bOverride_AmbientOcclusionDistance",
				"bOverride_LPVIntensity",
				"bOverride_LPVDirectionalOcclusionIntensity",
				"bOverride_LPVDirectionalOcclusionRadius",
				"bOverride_LPVDiffuseOcclusionExponent",
				"bOverride_LPVSpecularOcclusionExponent",
				"bOverride_LPVDiffuseOcclusionIntensity",
				"bOverride_LPVSpecularOcclusionIntensity",
				"bOverride_LPVSize",
				"bOverride_LPVSecondaryOcclusionIntensity",
				"bOverride_LPVSecondaryBounceIntensity",
				"bOverride_LPVGeometryVolumeBias",
				"bOverride_LPVVplInjectionBias",
				"bOverride_LPVEmissiveInjectionIntensity",
				"bOverride_LPVFadeRange",
				"bOverride_LPVDirectionalOcclusionFadeRange",
				"bOverride_ScreenPercentage",
				"bOverride_ReflectionsType",
				"DepthOfFieldMethod",
				"BloomConvolutionPreFilter",
				"ReflectionsType",
				"AutoExposureCalibrationConstant",
				"LocalExposureContrastScale",
				"GrainJitter",
				"GrainIntensity",
				"AmbientOcclusionDistance",
				"LPVIntensity",
				"LPVVplInjectionBias",
				"LPVSize",
				"LPVSecondaryOcclusionIntensity",
				"LPVSecondaryBounceIntensity",
				"LPVGeometryVolumeBias",
				"LPVEmissiveInjectionIntensity",
				"LPVDirectionalOcclusionIntensity",
				"LPVDirectionalOcclusionRadius",
				"LPVDiffuseOcclusionExponent",
				"LPVSpecularOcclusionExponent",
				"LPVDiffuseOcclusionIntensity",
				"LPVSpecularOcclusionIntensity",
				"LPVFadeRange",
				"LPVDirectionalOcclusionFadeRange",
				"ScreenPercentage",
				"Blendables"
			};

			if (DeprecatedInUE5.Contains(PropertyName)) {
				PropertyName = PropertyName + "_DEPRECATED";
			}
		}
#endif
		
		if (PropertySerializer->ShouldDeserializeProperty(Property)) {
			void* PropertyValue = Property->ContainerPtrToValuePtr<void>(StructValue);

			const bool bHasHandledProperty = PassthroughPropertyHandler(Property, PropertyName, PropertyValue, JsonValue, PropertySerializer);

			if (!bHasHandledProperty) {
				/* Called something else by the source (Resources/ReflectionFields.json) */
				if (!JsonValue->HasField(ValueName)) {
					{
						const TSharedPtr<FJsonValue> Aliased = FImportIssues::AliasedValue(Struct, PropertyName, *JsonValue);
						if (Aliased.IsValid()) {
							FJsonObject Renamed;
							Renamed.SetField(ValueName, Aliased);
							PropertySerializer->DeserializePropertyField(Property, Renamed, ValueName, StructValue, OptionalOuter);
							continue;
						}
					}
				}
				PropertySerializer->DeserializePropertyField(Property, *JsonValue, ValueName, StructValue, OptionalOuter);
			}
		}

		if (Struct->IsChildOf(FRichCurveKey::StaticStruct())) {
			FRichCurveKey* RichCurveKey = static_cast<FRichCurveKey*>(StructValue);
			
			if (RichCurveKey->TangentWeightMode == 183) {
				RichCurveKey->TangentWeightMode = RCTWM_WeightedNone;
			}
		}
	}
}
