#pragma once

#include "CoreMinimal.h"

class UWorld;
struct FUObjectExportContainer;

struct FRBuiltDataReadResult {
	bool bFound = false;

	int32 Captures = 0;

	int32 CapturesLinked = 0;

	int32 CapturesWithoutData = 0;

	int32 LeftOut = 0;
};

class REFLECTION_API FBuiltDataRead {
public:
	static FRBuiltDataReadResult Read(UWorld* World, const FString& LevelPath, FUObjectExportContainer& Container);

private:
	static bool ParseGuid(FString Text, FGuid& OutGuid);
};
