#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "Engine/Compatibility.h"

class UWorld;

class REFLECTION_API FLevelLightingBuild {
public:
	static const TCHAR* Mark;

	static void MarkForBuild(UWorld* World);

	static void Register();

	static void Unregister();

private:
	static void OnMapOpened(const FString& Filename, bool bAsTemplate);

	static bool Wait(float DeltaTime);

	static void OnLightingBuilt();

	static TWeakObjectPtr<UWorld> Waiting;

	static TWeakObjectPtr<UWorld> Building;

	static float Waited;

	static FDelegateHandle Opened;

	static FDelegateHandle Built;

#if ENGINE_UE5
	static FTSTicker::FDelegateHandle Ticking;
#else
	static FDelegateHandle Ticking;
#endif
};
