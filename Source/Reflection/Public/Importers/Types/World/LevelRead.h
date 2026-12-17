
#pragma once

#include "CoreMinimal.h"
#include "Serializers/SerializerContainer.h"

class AActor;
struct FUObjectExport;

struct FRLevelReadResult {
	
	FString Level;

	int32 Placed = 0;

	int32 MissingBlueprints = 0;

	int32 UnusableClasses = 0;

	int32 LeftOut = 0;

	int32 SubLevels = 0;

	int32 MissingSubLevels = 0;

	int32 HLODsTied = 0;
	int32 HLODsUntied = 0;

	bool bLevelBlueprint = false;

	int32 Failed = 0;

	int32 Missing() const {
		return MissingBlueprints + UnusableClasses + Failed;
	}
};

class REFLECTION_API FLevelRead : public USerializerContainer {
public:
	
	static bool Handles(const TArray<TSharedPtr<FJsonValue>>& Exports);

	static bool FromCloud(const TArray<TSharedPtr<FJsonValue>>& Exports, const FString& Path, FRLevelReadResult* OutResult = nullptr);

private:
	FRLevelReadResult Read(const TArray<TSharedPtr<FJsonValue>>& Exports, const FString& Path);

	bool Allows(const FUObjectExport* Export, bool& bOutMayFetch) const;

	UClass* ClassOf(FUObjectExport* Export, bool bMayFetch, TMap<FString, UClass*>& Known, FRLevelReadResult& Result) const;

	UWorld* LevelFor(UPackage* Package) const;

	void ReadWorldSettings(UWorld* World, FUObjectExport* Export) const;

	void ReadChildActors(struct FUObjectExportContainer& Container, const TArray<FUObjectExport*>& Children, FRLevelReadResult& Result);

	int32 RemoveOrphanedChildren(UWorld* World, const TSet<FName>& Listed) const;

	/* Gives every mesh LOD and reflection capture with no id of its own one, as the lighting build files its results under it */
	int32 GiveLightingIds(UWorld* World) const;

	static void SubLevelsNamed(const TArray<TSharedPtr<FJsonValue>>& Exports, FUObjectExport* World, TArray<FString>& OutNamed);

	void ReadSubLevels(const TArray<FString>& Named, FRLevelReadResult& Result) const;

	void ReadHLODs(UWorld* World, const TArray<class ALODActor*>& Actors, FRLevelReadResult& Result) const;

	void ReadHLODSetup(UWorld* World, const TArray<class ALODActor*>& Actors) const;

	/* Lays the level's script back out into the level's own blueprint, and puts what the level's
	 * script actor held back onto the one the compiled blueprint spawns */
	bool ReadLevelBlueprint(UWorld* World, struct FUObjectExportContainer& Container, FUObjectExport* ScriptActor, const FString& Name);
};
