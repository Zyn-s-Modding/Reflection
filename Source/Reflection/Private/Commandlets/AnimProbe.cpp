/* Copyright Reflection Contributors 2024-2026 */

#include "CoreMinimal.h"
#include "Engine/Compatibility.h" /* engine version macros */
#include "Engine/AssetCompatibility.h" /* MeshRefSkeleton */
#include "GameFramework/WorldSettings.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "Misc/PackageName.h"
#include "Engine/World.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Components/SkeletalMeshComponent.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimSequenceBase.h"
#include "Animation/AnimBlueprintGeneratedClass.h"
#include "ReferenceSkeleton.h"

DECLARE_LOG_CATEGORY_CLASS(LogReflectAnimProbe, Log, All);

/* Named rather than anonymous: a unity build puts this beside other files' anonymous namespaces */
namespace ReflectAnimProbe {
	template <typename T>
	T* LoadNamed(FString Path) {
		if (Path.IsEmpty()) return nullptr;
		if (!Path.Contains(TEXT("."))) Path += TEXT(".") + FPackageName::GetShortName(Path);
		return LoadObject<T>(nullptr, *Path);
	}

	UClass* LoadAnimClass(FString Path) {
		if (Path.IsEmpty()) return nullptr;
		if (!Path.Contains(TEXT("."))) Path += TEXT(".") + FPackageName::GetShortName(Path) + TEXT("_C");
		else if (!Path.EndsWith(TEXT("_C"))) Path += TEXT("_C");
		return LoadObject<UClass>(nullptr, *Path);
	}

	USkeletalMeshComponent* MakeComponent(UWorld* World, AActor* Holder, USkeletalMesh* Mesh) {
		USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(Holder);
		Component->SetSkeletalMesh(Mesh);
#if UE4_21_BELOW
		Component->MeshComponentUpdateFlag = EMeshComponentUpdateFlag::AlwaysTickPoseAndRefreshBones;
#else
		Component->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
#endif
		Component->bEnableUpdateRateOptimizations = false;
		Component->SetUpdateAnimationInEditor(true);
		return Component;
	}

	void Step(USkeletalMeshComponent* Component, const float DeltaTime) {
		Component->TickAnimation(DeltaTime, false);
		Component->RefreshBoneTransforms(nullptr);
		Component->FinalizeBoneTransform();
	}

	/* Largest distance between where each named bone sits on one component and on the other, in world space */
	void Compare(const TCHAR* Label, const USkeletalMeshComponent* A, const USkeletalMeshComponent* B, const TArray<FName>& Bones) {
		double Worst = 0.0;
		FName WorstBone;
		int32 Compared = 0;

		for (const FName& Bone : Bones) {
			if (A->GetBoneIndex(Bone) == INDEX_NONE || B->GetBoneIndex(Bone) == INDEX_NONE) continue;

			const double Distance = FVector::Dist(A->GetBoneLocation(Bone, EBoneSpaces::WorldSpace), B->GetBoneLocation(Bone, EBoneSpaces::WorldSpace));
			Compared++;

			if (Distance > Worst) {
				Worst = Distance;
				WorstBone = Bone;
			}
		}

		UE_LOG(LogReflectAnimProbe, Display, TEXT("%s: %d bone(s) compared, worst %.3f cm at \"%s\""), Label, Compared, Worst, *WorstBone.ToString());
	}

	/* The component's mesh went behind an accessor in 5.1 */
	USkeletalMesh* MeshOf(const USkeletalMeshComponent* Component) {
#if UE5_1_BEYOND
		return Component->GetSkeletalMeshAsset();
#else
		return Component->SkeletalMesh;
#endif
	}

	TArray<FName> BoneNames(const USkeletalMeshComponent* Component) {
		TArray<FName> Names;
		if (MeshOf(Component) == nullptr) return Names;

		const FReferenceSkeleton& Skeleton = MeshRefSkeleton(MeshOf(Component));
		for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index) Names.Add(Skeleton.GetBoneName(Index));

		return Names;
	}
}

/* Plays a body and an attached head the way a character does, with nothing drawing them, and says
 * how far apart their shared bones end up: for telling a head that follows its body from one left
 * standing in its bind pose, and a body whose anim blueprint keeps the animation's pose from one
 * whose rig throws it somewhere else.
 *
 * -animprobe=/Mount/Path/BodyMesh -probeanim=/Mount/Path/Sequence [-probeleader=/Mount/Path/BaseMesh]
 *     [-probebodyanim=/Mount/Path/BodyAnimBP] [-probehead=/Mount/Path/HeadMesh -probeheadanim=/Mount/Path/HeadAnimBP]
 *     [-probeseconds=1] */
bool RunAnimProbe(const FString& Params, int32& OutResult) {
	using namespace ReflectAnimProbe;

	FString BodyPath;
	if (!FParse::Value(*Params, TEXT("animprobe="), BodyPath) || BodyPath.IsEmpty()) return false;

	OutResult = 1;

	FString SequencePath, BodyAnimPath, HeadPath, HeadAnimPath;
	FParse::Value(*Params, TEXT("probeanim="), SequencePath);
	FParse::Value(*Params, TEXT("probebodyanim="), BodyAnimPath);
	FParse::Value(*Params, TEXT("probehead="), HeadPath);
	FParse::Value(*Params, TEXT("probeheadanim="), HeadAnimPath);

	float Seconds = 1.0f;
	FParse::Value(*Params, TEXT("probeseconds="), Seconds);

	USkeletalMesh* BodyMesh = LoadNamed<USkeletalMesh>(BodyPath);
	UAnimSequenceBase* Sequence = LoadNamed<UAnimSequenceBase>(SequencePath);

	if (BodyMesh == nullptr || Sequence == nullptr) {
		UE_LOG(LogReflectAnimProbe, Error, TEXT("needs a body mesh and a sequence (%s, %s)"), BodyMesh ? TEXT("mesh found") : TEXT("no mesh"), Sequence ? TEXT("sequence found") : TEXT("no sequence"));
		return true;
	}

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("AnimProbe"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);

	ON_SCOPE_EXIT {
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
	};

	AActor* Holder = World->GetWorldSettings();

	/* What the animation alone puts the body in, to measure the anim blueprint against. Played on
	 * the mesh the animation was made for where it isn't the body's own, as a character's base mesh
	 * plays it under the parts that copy from it: -probeleader=/Mount/Path/BaseMesh */
	FString LeaderPath;
	FParse::Value(*Params, TEXT("probeleader="), LeaderPath);
	USkeletalMesh* LeaderMesh = LoadNamed<USkeletalMesh>(LeaderPath);

	USkeletalMeshComponent* Reference = MakeComponent(World, Holder, LeaderMesh != nullptr ? LeaderMesh : BodyMesh);
	Reference->SetAnimationMode(EAnimationMode::AnimationSingleNode);
	Reference->RegisterComponentWithWorld(World);
	Reference->PlayAnimation(Sequence, true);

	USkeletalMeshComponent* Body = MakeComponent(World, Holder, BodyMesh);
	Body->RegisterComponentWithWorld(World);

	UClass* BodyAnim = LoadAnimClass(BodyAnimPath);
	if (BodyAnim != nullptr) {
		/* The body's own anim blueprint copies its pose from a leader mesh, as a character's does: the
		 * reference plays the animation and the body follows it through its blueprint */
		Body->AttachToComponent(Reference, FAttachmentTransformRules::SnapToTargetNotIncludingScale);
		Body->SetAnimationMode(EAnimationMode::AnimationBlueprint);
		Body->SetAnimInstanceClass(BodyAnim);
	} else {
		Body->SetAnimationMode(EAnimationMode::AnimationSingleNode);
		Body->PlayAnimation(Sequence, true);
	}

	USkeletalMeshComponent* Head = nullptr;
	if (USkeletalMesh* HeadMesh = LoadNamed<USkeletalMesh>(HeadPath)) {
		Head = MakeComponent(World, Holder, HeadMesh);
		Head->AttachToComponent(Body, FAttachmentTransformRules::SnapToTargetNotIncludingScale);
		Head->RegisterComponentWithWorld(World);

		if (UClass* HeadAnim = LoadAnimClass(HeadAnimPath)) {
			Head->SetAnimationMode(EAnimationMode::AnimationBlueprint);
			Head->SetAnimInstanceClass(HeadAnim);
		} else {
			UE_LOG(LogReflectAnimProbe, Warning, TEXT("no head anim blueprint at \"%s\""), *HeadAnimPath);
		}
	}

	UE_LOG(LogReflectAnimProbe, Display, TEXT("body anim %s, head anim %s"),
		Body->GetAnimInstance() ? *Body->GetAnimInstance()->GetClass()->GetName() : TEXT("none"),
		Head && Head->GetAnimInstance() ? *Head->GetAnimInstance()->GetClass()->GetName() : TEXT("none"));

	const float DeltaTime = 1.0f / 30.0f;
	const int32 Ticks = FMath::Max(1, FMath::RoundToInt(Seconds / DeltaTime));

	for (int32 Tick = 0; Tick < Ticks; ++Tick) {
		Step(Reference, DeltaTime);
		Step(Body, DeltaTime);
		if (Head != nullptr) Step(Head, DeltaTime);
	}

	const TArray<FName> BodyBones = BoneNames(Body);
	Compare(TEXT("body against the animation"), Body, Reference, BodyBones);

	/* Every body bone whose name holds -probebones=<text>, with how far the body's blueprint moved it
	 * off its bind pose relative to its parent: bones only the body has, which nothing in the
	 * animation reaches, are what a rig drives, and a rig that does nothing leaves them at zero */
	FString BoneFilter;
	if (FParse::Value(*Params, TEXT("probebones="), BoneFilter) && !BoneFilter.IsEmpty() && MeshOf(Body) != nullptr) {
		const FReferenceSkeleton& Skeleton = MeshRefSkeleton(MeshOf(Body));
		const TArray<FTransform>& Bind = Skeleton.GetRefBonePose();

		for (int32 Index = 0; Index < Skeleton.GetNum(); ++Index) {
			const FName Bone = Skeleton.GetBoneName(Index);
			if (!Bone.ToString().Contains(BoneFilter)) continue;

			const int32 Parent = Skeleton.GetParentIndex(Index);
			const FTransform Own = Body->GetBoneTransform(Index, FTransform::Identity);
			const FTransform Local = Parent == INDEX_NONE ? Own : Own.GetRelativeTransform(Body->GetBoneTransform(Parent, FTransform::Identity));

			UE_LOG(LogReflectAnimProbe, Display, TEXT("  bone %s: %.3f cm and %.2f deg off its bind pose"), *Bone.ToString(),
				FVector::Dist(Local.GetLocation(), Bind[Index].GetLocation()),
				FMath::RadiansToDegrees(Local.GetRotation().AngularDistance(Bind[Index].GetRotation())));
		}
	}

	if (Head != nullptr) {
		const TArray<FName> HeadBones = BoneNames(Head);
		Compare(TEXT("head against the body"), Head, Body, HeadBones);

		/* And against its own bind pose, which is where a head that doesn't follow stays */
		USkeletalMeshComponent* Still = MakeComponent(World, Holder, MeshOf(Head));
		Still->AttachToComponent(Body, FAttachmentTransformRules::SnapToTargetNotIncludingScale);
		Still->RegisterComponentWithWorld(World);
		Still->SetAnimationMode(EAnimationMode::AnimationSingleNode);
		Step(Still, DeltaTime);
		Compare(TEXT("head against its bind pose"), Head, Still, HeadBones);
	}

	/* A handful of bones by name, for reading the numbers above */
	for (const TCHAR* Bone : { TEXT("pelvis"), TEXT("spine_05"), TEXT("neck_01"), TEXT("head"), TEXT("upperarm_l"), TEXT("hand_l"), TEXT("thigh_r"), TEXT("foot_r") }) {
		if (Body->GetBoneIndex(Bone) == INDEX_NONE) continue;
		const FVector OnBody = Body->GetBoneLocation(Bone, EBoneSpaces::WorldSpace);
		const FVector OnReference = Reference->GetBoneLocation(Bone, EBoneSpaces::WorldSpace);
		FString OnHead = TEXT("-");
		if (Head != nullptr && Head->GetBoneIndex(Bone) != INDEX_NONE) OnHead = Head->GetBoneLocation(Bone, EBoneSpaces::WorldSpace).ToString();
		UE_LOG(LogReflectAnimProbe, Display, TEXT("  %s: animation %s, body %s, head %s"), Bone, *OnReference.ToString(), *OnBody.ToString(), *OnHead);
	}

	OutResult = 0;
	return true;
}
