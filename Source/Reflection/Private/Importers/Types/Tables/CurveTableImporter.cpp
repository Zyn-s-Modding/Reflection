/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Types/Tables/CurveTableImporter.h"
#include "Dom/JsonObject.h"
#include "Engine/Compatibility.h"

/* 4.22 is where a curve table could hold simple curves, and grew a mode saying which kind it holds.
 * Before that every row is a rich curve, put straight into the row map. */
#if !UE4_21_BELOW
class UCurveTableAccessor final : public UCurveTable {
public:
	void ChangeTableMode(const ECurveTableMode Mode) {
		CurveTableMode = Mode;
	}
};
#endif

UObject* ICurveTableImporter::CreateAsset(UObject* CreatedAsset) {
	return IImporter::CreateAsset(NewObject<UCurveTable>(GetPackage(), UCurveTable::StaticClass(), *GetAssetName(), RF_Public | RF_Standalone));
}

bool ICurveTableImporter::Import() {
	const TSharedPtr<FJsonObject> RowData = GetAssetData()->GetObjectField(TEXT("Rows"));
	UCurveTable* CurveTable = Create<UCurveTable>();

#if UE4_21_BELOW
	for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : RowData->Values) {
		const TSharedPtr<FJsonObject> CurveData = Pair.Value->AsObject();

		FRichCurve* Curve = new FRichCurve();
		GetPropertySerializer()->DeserializeStruct(FRichCurve::StaticStruct(), CurveData.ToSharedRef(), Curve);

		const FName RowName(*Pair.Key);

		if (FRichCurve** Existing = CurveTable->RowMap.Find(RowName)) {
			delete *Existing;
			*Existing = Curve;
		} else {
			CurveTable->RowMap.Add(RowName, Curve);
		}
	}

	CurveTable->Modify(true);
#else
	/* Used to determine curve type */
	ECurveTableMode CurveTableMode = ECurveTableMode::RichCurves; {
		{
			FString CurveMode;
			if (GetAssetData()->TryGetStringField(TEXT("CurveTableMode"), CurveMode))
				CurveTableMode = static_cast<ECurveTableMode>(StaticEnum<ECurveTableMode>()->GetValueByNameString(CurveMode));
		}

		UCurveTableAccessor* CurveTableAccessor = Cast<UCurveTableAccessor>(CurveTable);
		CurveTableAccessor->ChangeTableMode(CurveTableMode);
	}

	/* Loop throughout row data, and deserialize */
	for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : RowData->Values) {
		const TSharedPtr<FJsonObject> CurveData = Pair.Value->AsObject();

		if (CurveTableMode == ECurveTableMode::RichCurves) {
			FRichCurve& Curve = CurveTable->AddRichCurve(FName(*Pair.Key));

			GetPropertySerializer()->DeserializeStruct(Curve.StaticStruct(), CurveData.ToSharedRef(), &Curve);
		} else {
			FSimpleCurve& Curve = CurveTable->AddSimpleCurve(FName(*Pair.Key));
			
			GetPropertySerializer()->DeserializeStruct(Curve.StaticStruct(), CurveData.ToSharedRef(), &Curve);
		}

		/* Update Curve Table */
		CurveTable->OnCurveTableChanged().Broadcast();
		CurveTable->Modify(true);
	}
#endif

	/* Handle edit changes, and add it to the content browser */
	return OnAssetCreation(CurveTable);
}