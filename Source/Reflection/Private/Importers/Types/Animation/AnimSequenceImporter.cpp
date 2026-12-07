/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Types/Animation/AnimSequenceImporter.h"
#include "Importers/Constructor/ImportJob.h"

#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Importers/Constructor/ImportIssues.h"
#include "Modules/Cloud/Cloud.h"
#include "Modules/Cloud/Remote.h"
#include "Importers/Types/Animation/SAdditiveBaseDialog.h"
#include "Engine/EngineUtilities.h"
#include "Utilities/JsonHelpers.h"
#include "Modules/Cloud/Tools/AnimationData.h"

#if ENGINE_UE5 && ENGINE_MINOR_VERSION >= 2
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#endif

/* Where the Cloud reads a sequence's keys back out of what the cook left of it */
static const FString AnimationURL = TEXT("/api/export/animation");

/* The bone tracks of an animation sequence, a key a frame, rebuilt into the animation itself when
 * the sequence is a difference from another. Null when the Cloud has no sequence at Path, or when
 * it was compressed by something it has no reader for.
 *
 * BasePath names what to rebuild a difference over, for a sequence that says nothing usable about
 * what it was built on. */
static TSharedPtr<FJsonObject> GetAnimation(const FString& Path, const FString& BasePath = FString()) {
	TMap<FString, FString> Parameters = { { TEXT("path"), Path } };

	if (!BasePath.IsEmpty()) {
		Parameters.Add(TEXT("base"), BasePath);
	}

	const TSharedPtr<FJsonObject> Response = Cloud::GetBlocking(AnimationURL, Parameters, {});

	if (!Response.IsValid() || !Response->HasField(TEXT("tracks"))) {
		return nullptr;
	}

	return Response;
}

/* One number out of a flat json array, since keys arrive as one array a channel rather than as an
 * object a key: three numbers a position, four a rotation, three a scale. */
static float ReadKeyFloat(const TArray<TSharedPtr<FJsonValue>>* Values, const int32 Index) {
	return Values != nullptr && Values->IsValidIndex(Index) ? static_cast<float>((*Values)[Index]->AsNumber()) : 0.0f;
}

/* The rate a sequence's frames were laid out at, said exactly. */
static FFrameRate FramesLaidOutAt(const int32 Spans, const float SequenceLength);

/* The rate a sequence was laid out at, which it only answers for itself from UE5 on */
static FFrameRate LaidOutAt(UAnimSequence* Sequence) {
#if ENGINE_UE5
	return Sequence->GetSamplingFrameRate();
#else
	return FramesLaidOutAt(Sequence->GetNumberOfFrames() - 1, Sequence->GetPlayLength());
#endif
}

static FFrameRate FramesLaidOutAt(const int32 Spans, const float SequenceLength) {
	if (Spans <= 0 || SequenceLength <= 0.0f) return FFrameRate(30, 1);

	const double Exact = Spans / static_cast<double>(SequenceLength);
	const int32 Whole = FMath::Max(1, FMath::RoundToInt(Exact));

	if (FMath::IsNearlyEqual(Exact, static_cast<double>(Whole), 0.001)) return FFrameRate(Whole, 1);

	/* Frames over seconds, both as whole numbers, cut down by what the two share */
	constexpr int64 Tick = 100000;

	int64 Top = static_cast<int64>(Spans) * Tick;
	int64 Bottom = static_cast<int64>(FMath::RoundToDouble(static_cast<double>(SequenceLength) * Tick));

	if (Bottom <= 0) return FFrameRate(Whole, 1);

	int64 Left = Top;
	int64 Right = Bottom;

	while (Right != 0) {
		const int64 Rest = Left % Right;

		Left = Right;
		Right = Rest;
	}

	Top /= Left;
	Bottom /= Left;

	/* And a fraction too big to say is worse than a rate that is nearly right */
	if (Top > MAX_int32 || Bottom > MAX_int32) return FFrameRate(Whole, 1);

	return FFrameRate(static_cast<int32>(Top), static_cast<int32>(Bottom));
}

UObject* IAnimSequenceImporter::CreateAsset(UObject* CreatedAsset) {
	/* Reflecting the same sequence twice lands on the package the first import wrote.
	 *
	 * The sequence already there is emptied and filled in again, rather than replaced. Making a
	 * second object over the name destroys the first where it stands, and moving the first aside
	 * instead leaves everything already pointing at it a blend space's samples, a montage's
	 * slots, a graph's play nodes holding an object that belongs to no package any more, which
	 * saves as nothing at all. Reflecting a folder does exactly that: the blend spaces come first
	 * by name, bind to the sequences beside them, and then those sequences are reflected in turn.
	 *
	 * Only the sequence's own keys and marks are cleared. What the import is about to write is
	 * written over anyway, and what it doesn't write is the asset's to keep. */
	if (UAnimSequence* Existing = Cast<UAnimSequence>(StaticFindObjectFast(UAnimSequence::StaticClass(), GetPackage(), StringToName(GetAssetName())))) {
#if ENGINE_UE4
		/* Compression started by the last import can still be running, and it reads the keys this
		 * is about to throw away */
#if !UE4_24_BELOW
		Existing->WaitOnExistingCompression(false);
#endif
		Existing->RemoveAllTracks();
#endif

		Existing->Notifies.Empty();
		Existing->AuthoredSyncMarkers.Empty();

		return IImporter::CreateAsset(Existing);
	}

	return IImporter::CreateAsset(NewObject<UAnimSequence>(GetPackage(), UAnimSequence::StaticClass(), StringToName(GetAssetName()), RF_Public | RF_Standalone | RF_Transactional));
}

USkeleton* IAnimSequenceImporter::ResolveSkeleton() {
	const FUObjectJsonValueExport SkeletonReference = GetAssetDataAsValue().GetObject(TEXT("Skeleton"));

	if (!SkeletonReference.JsonObject.IsValid() || !SkeletonReference.Has(TEXT("ObjectName"))) {
		return nullptr;
	}

	/* Loads it out of the project, and asks the Cloud for it when it isn't there yet */
	TObjectPtr<USkeleton> Skeleton;
	LoadExport<USkeleton>(&SkeletonReference.JsonObject, Skeleton);

	return Skeleton.Get();
}

/* Whether a path the Cloud names is some animation other than the one being built: a sequence that
 * names itself as its base names nothing that can be put under it. */
static bool NamesAnotherSequence(const FString& Path, const FString& AssetName) {
	if (Path.IsEmpty()) return false;

	const int32 Dot = Path.Find(TEXT("."), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
	const FString Named = Dot == INDEX_NONE ? FPackageName::GetShortName(Path) : Path.Mid(Dot + 1);

	return Named != AssetName;
}

/* The base the Cloud rebuilt a difference over, as it says: the one the sequence named where that is
 * another animation, then one handed in or worked out from what the game ships beside it. Empty when
 * it put the difference over the bind pose. */
static FString CloudBaseOf(const TSharedPtr<FJsonObject>& Payload, const FString& AssetName) {
	FString NamedBase;
	FString HandedBase;

	Payload->TryGetStringField(TEXT("refPoseSequence"), NamedBase);
	Payload->TryGetStringField(TEXT("baseUsed"), HandedBase);

	if (NamesAnotherSequence(NamedBase, AssetName)) return NamedBase;
	if (NamesAnotherSequence(HandedBase, AssetName)) return HandedBase;

	return FString();
}

/* The animation an additive sequence is played against here, where the cook kept nothing of it.
 *
 * A cook strips the base an additive names: the game plays the difference as it was compressed and
 * never asks what it was taken from. The editor does ask, and a scaled or frame base naming nothing
 * makes the sequence an invalid additive to it, so its keys are compressed as the whole pose. The
 * sequence still says it is additive, and whatever plays it adds that whole pose on top of the one
 * already there: every bone moves twice as far and scales by two. A female or large emote is the
 * male animation with a corrective difference played additively over it, and that is how the
 * character came out several times its size.
 *
 * The Cloud rebuilt the keys over some base and says which. That is what the engine takes back off
 * here, brought into the project the way any reference is. Where it can't be had, the sequence is
 * put against the bind pose instead, and BuildTracks moves the keys onto that. */
void IAnimSequenceImporter::AssignAdditiveBase(UAnimSequence* AnimSequence, const TSharedPtr<FJsonObject>& Payload) {
	if (AnimSequence == nullptr || !Payload.IsValid()) return;
	if (AnimSequence->AdditiveAnimType == AAT_None) return;

	/* The two kinds of base that are another animation. Measured against the bind pose or a frame of
	 * itself, a difference already has what it needs. */
	if (AnimSequence->RefPoseType != ABPT_AnimScaled && AnimSequence->RefPoseType != ABPT_AnimFrame) return;

	{
		const UAnimSequence* Named = AnimSequence->RefPoseSeq;
		if (Named != nullptr && Named != AnimSequence) return;
	}

	const FString BasePath = CloudBaseOf(Payload, AnimSequence->GetName());

	if (!BasePath.IsEmpty()) {
		FString Package = BasePath;
		FString Object = FPackageName::GetShortName(BasePath);

		BasePath.Split(TEXT("."), &Package, &Object, ESearchCase::CaseSensitive, ESearchDir::FromEnd);

		/* Asked for the way the export would have named it, so it goes through the redirects and is
		 * fetched when the project hasn't got it yet */
		const TSharedPtr<FJsonObject> Reference = MakeShared<FJsonObject>();
		Reference->SetStringField(TEXT("ObjectName"), FString::Printf(TEXT("AnimSequence'%s'"), *Object));
		Reference->SetStringField(TEXT("ObjectPath"), Package + TEXT(".0"));

		TObjectPtr<UAnimSequence> Base;
		LoadExport<UAnimSequence>(&Reference, Base);

		if (Base != nullptr && Base.Get() != AnimSequence) {
			AnimSequence->RefPoseSeq = Base.Get();

			UE_LOG(LogReflection, Display, TEXT("\"%s\" is additive over \"%s\", which the cook left it naming nothing of"),
				*AnimSequence->GetName(), *Base->GetPathName());

			return;
		}

		FImportIssues::Report(
			EImportIssue::MissingAsset,
			TEXT("The animation this additive was built over isn't in this project"),
			FString::Printf(TEXT("\"%s\" couldn't be brought in, so the difference is played against the bind pose instead. Reflect it and then this sequence again to put it back over it."), *BasePath)
		);
	}

	AnimSequence->RefPoseType = ABPT_RefPose;
	AnimSequence->RefPoseSeq = nullptr;
}

bool IAnimSequenceImporter::Import() {
	/* A sequence is keys against a named skeleton's bones, and a bone is named rather than
	 * numbered on the way over. Without the skeleton there is nothing to write the keys onto. */
	USkeleton* Skeleton = ResolveSkeleton();

	if (Skeleton == nullptr) {
		FImportIssues::Report(
			EImportIssue::MissingAsset,
			TEXT("The sequence's skeleton isn't in this project"),
			TEXT("An animation is keys on the bones of the skeleton it names, so the import stops here rather than building one with nothing to play on.")
		);

		return false;
	}

	/* Asked for by the path the game cooked it under. The export names that itself; only when it
	 * doesn't is the path the asset landed at turned back into one. */
	FString FetchPath = GetAssetExport()->HasField(TEXT("Package"))
		? GetAssetExport()->GetStringField(TEXT("Package"))
		: FString();

	if (FetchPath.IsEmpty()) {
		FetchPath = GetPackage()->GetPathName();

		FRRedirects::Reverse(FetchPath);
	}

	const FBlockingRequestScope BlockingScope(FText::Format(
		NSLOCTEXT("Reflection", "FetchingAnimation", "Reading animation from {0}"),
		FText::FromString(FetchPath)
	));

	/* Asked for before the sequence is made rather than after: nothing is created for an animation
	 * whose keys cannot be had, so a Cloud that isn't running leaves the last import standing. */
	TSharedPtr<FJsonObject> Payload = GetAnimation(FetchPath);

	/* A difference with nothing to be put back over: it names a frame of itself, or names an
	 * animation that isn't there, or names none at all, which is what an aim offset pose is left as
	 * once it is cooked. The Cloud knows what a good few of them were built over and says so by
	 * answering with one; this is for the rest, and going without leaves it over the bind pose. */
	if (Payload.IsValid() && Payload->HasField(TEXT("needsBase")) && Payload->GetBoolField(TEXT("needsBase"))) {
		FString BasePath;

		/* Asked only of somebody who asked for this one animation.
		 *
		 * A run of folders is hundreds of these, and stopping on a dialog for each is not a
		 * question, it is a queue. Left unasked, the difference is built over the skeleton's own
		 * pose, which is what going without has always meant. */
		const bool bAsk = !FImportJob::IsRunning() && !IsRunningCommandlet();

		if (!bAsk) {
			UE_LOG(LogReflection, Display, TEXT("\"%s\" is a difference with nothing to put it over, and a run of assets is no place to ask what"), *GetAssetName());
		}

		if (bAsk && SAdditiveBaseDialog::Open(GetAssetName(), BasePath) && !BasePath.IsEmpty()) {
			if (const TSharedPtr<FJsonObject> Rebuilt = GetAnimation(FetchPath, BasePath)) {
				Payload = Rebuilt;

				UE_LOG(LogReflection, Display, TEXT("\"%s\" was built over \"%s\""), *GetAssetName(), *BasePath);
			} else {
				FImportIssues::Report(
					EImportIssue::Data,
					TEXT("The animation it was built over didn't come back"),
					FString::Printf(TEXT("\"%s\" is not something the Cloud could read, so the difference is built over the skeleton's own pose instead."), *BasePath)
				);
			}
		}
	}

	if (!Payload.IsValid()) {
		FImportIssues::Report(
			EImportIssue::Failed,
			TEXT("No animation from the Cloud"),
			TEXT("The Cloud has to be running, and the sequence's keys have to be in a format it can read back.")
		);

		return false;
	}

	UAnimSequence* AnimSequence = Create<UAnimSequence>();
	if (AnimSequence == nullptr) return false;

	AnimSequence->SetSkeleton(Skeleton);

	DeserializeExports(AnimSequence);

	/* Everything the sequence is besides its keys: how fast it plays, what it is additive against,
	 * its notifies and sync markers. What this import writes itself is left out. */
	GetObjectSerializer()->DeserializeObjectProperties(RemovePropertiesShared(GetAssetData(), {
		/* Written here, out of the Cloud's keys */
		"NumFrames",
		"SequenceLength",
		"RawAnimationData",
		"TrackToSkeletonMapTable",

		/* The cook's compressed stream, which is what the Cloud read to get those keys. Saving
		 * compresses the sequence again, so none of it belongs on the asset. */
		"CompressedDataStructure",
		"CompressedTrackToSkeletonMapTable",
		"CompressedRawDataSize",
		"CompressedCurveData",
		"CompressedCurveNames",
		"CompressedByteStream",
		"BoneCompressionSettings",
		"CurveCompressionSettings",

		/* Already set, and the reference in the export points at the cooked package */
		"Skeleton",
		"SkeletonGuid",
	}), AnimSequence);

	/* Before the tracks, which move the keys onto whatever base this settles on */
	AssignAdditiveBase(AnimSequence, Payload);

	/* Held onto across the tracks below, which are what set the length the sequence plays for.
	 * The engine answers a length it considers grown by treating the difference as time inserted
	 * at the old end, and moves every notify and sync marker at or after that point along by it.
	 * The keys arrive before any length does, so the old end is the minimum a sequence starts at,
	 * every mark in the export sits at or after it, and each one is pushed a whole sequence to the
	 * right and clamped to the end. The engine's own import suppresses that while it populates,
	 * through a flag nothing outside the class can set. Put back afterwards instead, at the times
	 * the export gave them. */
	const TArray<FAnimSyncMarker> AuthoredMarkers = AnimSequence->AuthoredSyncMarkers;
	const TArray<FAnimNotifyEvent> AuthoredNotifies = AnimSequence->Notifies;

	/* Off the sequence while it builds, too: building checks every notify against the rows laid
	 * out for them, which come later, and complains of each one on a row not made yet */
	AnimSequence->Notifies.Reset();

	const int32 WrittenTracks = BuildTracks(AnimSequence, Skeleton, Payload);

	if (WrittenTracks == 0) {
		AnimSequence->Notifies = AuthoredNotifies;

		FImportIssues::Report(
			EImportIssue::Failed,
			TEXT("None of the animation's bones are on this skeleton"),
			TEXT("Every track the Cloud sent names a bone the skeleton hasn't got, so there is nothing for the sequence to move.")
		);

		return false;
	}

	UE_LOG(LogReflection, Display, TEXT("\"%s\" built %d track(s) over %d frame(s), %.4fs at %s, against skeleton \"%s\""),
		*GetAssetName(), WrittenTracks, static_cast<int32>(Payload->GetIntegerField(TEXT("numFrames"))),
		AnimSequence->GetPlayLength(), *LaidOutAt(AnimSequence).ToPrettyText().ToString(), *Skeleton->GetName());

	AnimSequence->AuthoredSyncMarkers = AuthoredMarkers;
	AnimSequence->Notifies = AuthoredNotifies;

	/* Sorting is what puts the markers in the order the sync system walks them and works out the
	 * names it matches them against, which are derived from the markers rather than saved beside
	 * them. It is also what tells the blend spaces already bound to this sequence to look at its
	 * markers again: a blend space asked to sync against markers it cannot place brings the editor
	 * down inside the engine's own tick, where the import has nothing to catch. */
	AnimSequence->SortSyncMarkers();

	/* After the notifies are back, since the rows are laid out to hold them */
	BuildAnimNotifyTracks(AnimSequence);

	/* After the tracks: building them initializes the model, which takes the curves with it */
	if (!ReadAnimationCurves(this, AnimSequence)) {
		FImportIssues::Report(
			EImportIssue::Data,
			TEXT("The animation's curves weren't read"),
			TEXT("The sequence imports without them, so anything driven by a curve stays still.")
		);
	}

	AnimSequence->PostEditChange();

	return OnAssetCreation(AnimSequence);
}

#if ENGINE_UE5 && ENGINE_MINOR_VERSION >= 2
/* One bone of a sequence as the Cloud sent it, pointing into the payload it came in */
struct FCloudBoneKeys {
	const TArray<TSharedPtr<FJsonValue>>* Positions = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Rotations = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Scales = nullptr;
};

static TMap<FName, FCloudBoneKeys> CloudKeysByBone(const TSharedPtr<FJsonObject>& Payload) {
	TMap<FName, FCloudBoneKeys> ByBone;

	const TArray<TSharedPtr<FJsonValue>>* TracksJson = nullptr;
	if (!Payload.IsValid() || !Payload->TryGetArrayField(TEXT("tracks"), TracksJson)) return ByBone;

	for (const TSharedPtr<FJsonValue>& TrackValue : *TracksJson) {
		const TSharedPtr<FJsonObject> TrackJson = TrackValue.IsValid() ? TrackValue->AsObject() : nullptr;
		if (!TrackJson.IsValid()) continue;

		FString BoneName;
		if (!TrackJson->TryGetStringField(TEXT("bone"), BoneName) || BoneName.IsEmpty()) continue;

		FCloudBoneKeys& Keys = ByBone.Add(FName(*BoneName));

		TrackJson->TryGetArrayField(TEXT("positions"), Keys.Positions);
		TrackJson->TryGetArrayField(TEXT("rotations"), Keys.Rotations);
		TrackJson->TryGetArrayField(TEXT("scales"), Keys.Scales);
	}

	return ByBone;
}

/* A frame of a bone the Cloud sent, held at either end. A channel with no keys is the fallback. */
static FTransform ReadCloudKey(const FCloudBoneKeys& Keys, const int32 Frame, const FTransform& Fallback) {
	FVector Translation = Fallback.GetTranslation();
	FQuat Rotation = Fallback.GetRotation();
	FVector Scale = Fallback.GetScale3D();

	if (const int32 Count = Keys.Positions != nullptr ? Keys.Positions->Num() / 3 : 0) {
		const int32 Key = FMath::Clamp(Frame, 0, Count - 1);

		Translation = FVector(ReadKeyFloat(Keys.Positions, Key * 3), ReadKeyFloat(Keys.Positions, Key * 3 + 1), ReadKeyFloat(Keys.Positions, Key * 3 + 2));
	}

	if (const int32 Count = Keys.Rotations != nullptr ? Keys.Rotations->Num() / 4 : 0) {
		const int32 Key = FMath::Clamp(Frame, 0, Count - 1);

		Rotation = FQuat(ReadKeyFloat(Keys.Rotations, Key * 4), ReadKeyFloat(Keys.Rotations, Key * 4 + 1), ReadKeyFloat(Keys.Rotations, Key * 4 + 2), ReadKeyFloat(Keys.Rotations, Key * 4 + 3));
	}

	if (const int32 Count = Keys.Scales != nullptr ? Keys.Scales->Num() / 3 : 0) {
		const int32 Key = FMath::Clamp(Frame, 0, Count - 1);

		Scale = FVector(ReadKeyFloat(Keys.Scales, Key * 3), ReadKeyFloat(Keys.Scales, Key * 3 + 1), ReadKeyFloat(Keys.Scales, Key * 3 + 2));
	}

	return FTransform(Rotation, Translation, Scale);
}

/* Between two frames, the way the Cloud reads a base whose frames don't land on the one asked for */
static FTransform ReadCloudKeyAt(const FCloudBoneKeys& Keys, const float Position, const FTransform& Fallback) {
	const int32 Previous = FMath::FloorToInt(Position);
	const float Alpha = Position - Previous;

	const FTransform From = ReadCloudKey(Keys, Previous, Fallback);
	if (Alpha <= 0.0f) return From;

	const FTransform To = ReadCloudKey(Keys, Previous + 1, Fallback);

	FQuat Rotation = FQuat::Slerp(From.GetRotation(), To.GetRotation(), Alpha);
	Rotation.Normalize();

	return FTransform(Rotation, FMath::Lerp(From.GetTranslation(), To.GetTranslation(), Alpha), FMath::Lerp(From.GetScale3D(), To.GetScale3D(), Alpha));
}

/* How the editor reads a pose when it bakes a difference: the animation as it is, with every bone
 * that has a track moved from the skeleton the animation was authored on onto this one.
 *
 * The bake reads both ends that way, each with its own source: the difference with the one it
 * names, the base with the one the base names. So what a difference holds is not this pose minus
 * that one, it is this pose retargeted minus that one retargeted. A female emote's corrective names
 * the female skeleton and its base the male one, and the two disagree about where every bone sits. */
class FBakeRetarget {
public:
	FBakeRetarget(const USkeleton* InSkeleton, const TArray<FTransform>& InSource)
		: Skeleton(InSkeleton)
		, Source(InSource)
		, Target(InSkeleton->GetReferenceSkeleton().GetRefBonePose())
	{
	}

	/* What the bake reads for a bone holding In */
	FTransform Apply(const int32 BoneIndex, const FTransform& In) const {
		if (!Source.IsValidIndex(BoneIndex) || !Target.IsValidIndex(BoneIndex)) return In;

		const FTransform& From = Source[BoneIndex];
		const FTransform& To = Target[BoneIndex];

		FTransform Out = In;

		switch (Skeleton->GetBoneTranslationRetargetingMode(BoneIndex)) {
		case EBoneTranslationRetargetingMode::AnimationScaled: {
			const float FromLength = From.GetTranslation().Size();

			if (FromLength > UE_KINDA_SMALL_NUMBER) {
				Out.ScaleTranslation(To.GetTranslation().Size() / FromLength);
			}

			break;
		}

		case EBoneTranslationRetargetingMode::Skeleton:
			Out.SetTranslation(To.GetTranslation());
			break;

		case EBoneTranslationRetargetingMode::AnimationRelative:
			Out.SetRotation(Out.GetRotation() * From.GetRotation().Inverse() * To.GetRotation());
			Out.SetTranslation(Out.GetTranslation() + (To.GetTranslation() - From.GetTranslation()));
			Out.SetScale3D(Out.GetScale3D() * (To.GetScale3D() * FTransform::GetSafeScaleReciprocal(From.GetScale3D())));
			Out.NormalizeRotation();
			break;

		case EBoneTranslationRetargetingMode::OrientAndScale: {
			FQuat Turn;
			float Scale;

			if (OrientAndScale(BoneIndex, Turn, Scale)) {
				const FVector Animated = Out.GetTranslation();

				Out.SetTranslation((Animated - From.GetTranslation()).IsNearlyZero(BONE_TRANS_RT_ORIENT_AND_SCALE_PRECISION)
					? To.GetTranslation()
					: Turn.RotateVector(Animated) * Scale);
			}

			break;
		}

		default:
			break;
		}

		return Out;
	}

	/* What a bone has to hold for the bake to read In. A bone whose translation the bake replaces with
	 * this skeleton's own reads the same whatever it holds, and is left as it is. */
	FTransform Invert(const int32 BoneIndex, const FTransform& In) const {
		if (!Source.IsValidIndex(BoneIndex) || !Target.IsValidIndex(BoneIndex)) return In;

		const FTransform& From = Source[BoneIndex];
		const FTransform& To = Target[BoneIndex];

		FTransform Out = In;

		switch (Skeleton->GetBoneTranslationRetargetingMode(BoneIndex)) {
		case EBoneTranslationRetargetingMode::AnimationScaled: {
			const float FromLength = From.GetTranslation().Size();
			const float ToLength = To.GetTranslation().Size();

			if (FromLength > UE_KINDA_SMALL_NUMBER && ToLength > UE_KINDA_SMALL_NUMBER) {
				Out.ScaleTranslation(FromLength / ToLength);
			}

			break;
		}

		case EBoneTranslationRetargetingMode::AnimationRelative:
			Out.SetRotation(Out.GetRotation() * To.GetRotation().Inverse() * From.GetRotation());
			Out.SetTranslation(Out.GetTranslation() - (To.GetTranslation() - From.GetTranslation()));
			Out.SetScale3D(Out.GetScale3D() * (From.GetScale3D() * FTransform::GetSafeScaleReciprocal(To.GetScale3D())));
			Out.NormalizeRotation();
			break;

		case EBoneTranslationRetargetingMode::OrientAndScale: {
			FQuat Turn;
			float Scale;

			if (OrientAndScale(BoneIndex, Turn, Scale)) {
				Out.SetTranslation(Turn.Inverse().RotateVector(Out.GetTranslation()) / Scale);
			}

			break;
		}

		default:
			break;
		}

		return Out;
	}

private:
	/* The turn and stretch the engine caches for a bone retargeted by orientation and scale, and
	 * whether it caches one at all: not where the two skeletons agree, nor for a bone at its parent */
	bool OrientAndScale(const int32 BoneIndex, FQuat& OutTurn, float& OutScale) const {
		const FVector From = Source[BoneIndex].GetTranslation();
		const FVector To = Target[BoneIndex].GetTranslation();

		if (From.Equals(To, BONE_TRANS_RT_ORIENT_AND_SCALE_PRECISION)) return false;

		const float FromLength = From.Size();
		const float ToLength = To.Size();

		if (FMath::IsNearlyZero(FromLength * ToLength)) return false;

		OutTurn = FQuat::FindBetweenNormals(From / FromLength, To / ToLength);
		OutScale = ToLength / FromLength;

		return true;
	}

	const USkeleton* Skeleton;
	const TArray<FTransform>& Source;
	const TArray<FTransform>& Target;
};

/* The keys of a difference, written so the editor's bake comes back to the difference the game
 * shipped.
 *
 * The Cloud sends a difference as the animation, put back over its own copy of the base: the one
 * the sequence names in the build being read, a stand-in handed to it, or the bind pose when it has
 * neither. The engine works the difference out again from whatever the sequence names here, and
 * the two are often not the same pose. A cook from one build and a base imported from another, or
 * a base that was itself only ever a difference and was rebuilt over something picked by hand, and
 * every bone comes out moved by however far apart the two bases are. A hang glider lean imported
 * over the bind pose and played against the glide pose had its IK bones over a metre out.
 *
 * And the engine doesn't take the plain difference of the two either. It reads each end retargeted
 * by the skeleton it names (FBakeRetarget), the way the game's own bake did. Keys that only sum
 * plainly back to the base come out of the bake moved by however far the two retarget sources
 * disagree: a female corrective over a male base had its upper arms 8.5 cm off and the body read
 * as broken.
 *
 * So the Cloud's base is asked for too and the difference taken back out of the keys, the base this
 * project reads put under it the way the bake will read it (the animation the sequence names, the
 * bind pose, or the sequence's own frame), and the result read back through this sequence's own
 * retargeting. Each end reads its base the way it does: a scaled base runs its whole length against
 * the sequence, a frame base is the one frame the sequence names, and the Cloud reads a base it was
 * handed along its length whatever kind the sequence says it is. Only a difference in a bone's own
 * space: a mesh space difference is not made by taking one pose off another. */
static void RebaseOntoProjectBase(const UAnimSequence* AnimSequence, const USkeleton* Skeleton, const FReferenceSkeleton& RefSkeleton, const TSharedPtr<FJsonObject>& Payload, const int32 NumFrames, TArray<FName>& BoneNames, TArray<TArray<FVector>>& PositionKeys, TArray<TArray<FQuat>>& RotationKeys, TArray<TArray<FVector>>& ScaleKeys) {
	FString AdditiveType;
	FString RefPoseType;

	Payload->TryGetStringField(TEXT("additiveType"), AdditiveType);
	Payload->TryGetStringField(TEXT("refPoseType"), RefPoseType);

	if (AdditiveType != TEXT("AAT_LocalSpaceBase") || AnimSequence->AdditiveAnimType != AAT_LocalSpaceBase) return;
	if (Skeleton == nullptr) return;

	/* What the bake takes off here: the animation the sequence names, the bind pose, or a frame of
	 * the sequence itself */
	const UAnimSequence* ProjectBase = nullptr;
	bool bProjectScaled = false;
	bool bOwnFrame = false;

	switch (AnimSequence->RefPoseType) {
	case ABPT_RefPose:
		break;

	case ABPT_AnimScaled:
	case ABPT_AnimFrame:
		/* Nothing named here leaves the engine nothing to take off, and the keys are left as sent */
		ProjectBase = AnimSequence->RefPoseSeq.Get();
		if (ProjectBase == nullptr || ProjectBase == AnimSequence) return;

		bProjectScaled = AnimSequence->RefPoseType == ABPT_AnimScaled;
		break;

	case ABPT_LocalAnimFrame:
		bOwnFrame = true;
		break;

	default:
		return;
	}

	const IAnimationDataModel* ProjectModel = ProjectBase != nullptr ? ProjectBase->GetDataModel() : nullptr;
	if (ProjectBase != nullptr && ProjectModel == nullptr) return;

	/* What the Cloud put the keys over, picked the way it picks: the base the sequence names unless
	 * that is the sequence itself, then whatever was handed in, then the bind pose. A named base the
	 * Cloud couldn't load was passed over there as well, so failing to get it here goes the same way.
	 * One measured against the bind pose had nothing else put under it. */
	const FString AssetName = AnimSequence->GetName();
	const bool bCookedScaled = RefPoseType == TEXT("ABPT_AnimScaled");
	const bool bCloudTakesBase = bCookedScaled || RefPoseType == TEXT("ABPT_AnimFrame") || RefPoseType == TEXT("ABPT_LocalAnimFrame");

	FString NamedBase;
	FString HandedBase;

	Payload->TryGetStringField(TEXT("refPoseSequence"), NamedBase);
	Payload->TryGetStringField(TEXT("baseUsed"), HandedBase);

	TSharedPtr<FJsonObject> CloudBase;
	FString CloudBaseName;
	bool bCloudScaled = bCookedScaled;

	if (bCloudTakesBase && NamesAnotherSequence(NamedBase, AssetName)) {
		CloudBase = GetAnimation(NamedBase);
		CloudBaseName = NamedBase;
	}

	if (bCloudTakesBase && !CloudBase.IsValid() && !HandedBase.IsEmpty()) {
		CloudBase = GetAnimation(HandedBase);
		CloudBaseName = HandedBase;
		bCloudScaled = true;
	}

	const TMap<FName, FCloudBoneKeys> CloudBaseKeys = CloudKeysByBone(CloudBase);

	/* How each end is read: this sequence by the skeleton it names, the base by the one it names */
	const FBakeRetarget Own(Skeleton, AnimSequence->GetRetargetTransforms());

	const bool bBaseRetargets = ProjectBase != nullptr && ProjectBase->GetSkeleton() == Skeleton;
	const FBakeRetarget BaseRead(Skeleton, bBaseRetargets ? ProjectBase->GetRetargetTransforms() : RefSkeleton.GetRefBonePose());

	/* Where along the sequence a key sits, which is where along its base a scaled base is read */
	auto AlongSequence = [NumFrames](const int32 Key) {
		return NumFrames > 1 ? FMath::Clamp(static_cast<double>(Key) / (NumFrames - 1), 0.0, 1.0) : 0.0;
	};

	/* The frame each end reads its base at. The Cloud spreads the index over the frames the base
	 * has; the engine over the keys it samples, across the length it plays for. */
	const int32 CloudBaseFrames = CloudBase.IsValid() ? FMath::Max(1, static_cast<int32>(CloudBase->GetIntegerField(TEXT("numFrames")))) : 1;
	const float CloudFrameFraction = FMath::Clamp(static_cast<float>(Payload->GetIntegerField(TEXT("refFrameIndex"))) / CloudBaseFrames, 0.0f, 1.0f);

	auto CloudPositionAt = [&](const int32 Key) {
		const float Fraction = bCloudScaled ? static_cast<float>(AlongSequence(Key)) : CloudFrameFraction;

		return Fraction * (CloudBaseFrames - 1);
	};

	const int32 ProjectSampledKeys = ProjectBase != nullptr ? ProjectBase->GetNumberOfSampledKeys() : 0;
	const double ProjectFrameFraction = ProjectSampledKeys > 0 ? FMath::Clamp(static_cast<double>(AnimSequence->RefFrameIndex) / ProjectSampledKeys, 0.0, 1.0) : 0.0;

	auto ProjectTimeAt = [&](const int32 Key) {
		const double Fraction = bProjectScaled ? AlongSequence(Key) : ProjectFrameFraction;

		return ProjectModel->GetFrameRate().AsFrameTime(ProjectBase->GetPlayLength() * Fraction);
	};

	/* Either end read along its length moves every frame, so every track gets a key a frame */
	const bool bEveryFrame = bCloudScaled || bProjectScaled;

	auto HoldTo = [](auto& Keys, const int32 Count) {
		if (Keys.Num() == 0 || Keys.Num() >= Count) return;

		const auto Held = Keys.Last();

		Keys.Reserve(Count);

		while (Keys.Num() < Count) {
			Keys.Add(Held);
		}
	};

	/* Every bone either base moves, not only the ones the difference does. A bone the difference
	 * leaves alone still holds the Cloud's base, and has to be made to hold this one instead or the
	 * engine reads the gap between the two as part of the difference. */
	TArray<FName> Bones = BoneNames;

	for (const TPair<FName, FCloudBoneKeys>& Pair : CloudBaseKeys) {
		Bones.AddUnique(Pair.Key);
	}

	if (ProjectModel != nullptr) {
		for (int32 BoneIndex = 0; BoneIndex < RefSkeleton.GetNum(); ++BoneIndex) {
			const FName BoneName = RefSkeleton.GetBoneName(BoneIndex);

			if (ProjectModel->IsValidBoneTrackName(BoneName)) {
				Bones.AddUnique(BoneName);
			}
		}
	}

	for (const FName& BoneName : Bones) {
		const int32 BoneIndex = RefSkeleton.FindBoneIndex(BoneName);
		if (BoneIndex == INDEX_NONE) continue;

		const FTransform BindPose = RefSkeleton.GetRefBonePose()[BoneIndex];

		const FCloudBoneKeys* CloudKeys = CloudBaseKeys.Find(BoneName);
		const bool bProjectTrack = ProjectModel != nullptr && ProjectModel->IsValidBoneTrackName(BoneName);

		int32 Track = BoneNames.IndexOfByKey(BoneName);

		/* A bone the Cloud sent nothing for sits at the bind pose, both in the sequence and in the
		 * Cloud's base, and is given a track of its own to hold this project's base in */
		if (Track == INDEX_NONE) {
			Track = BoneNames.Add(BoneName);

			PositionKeys.Add({ BindPose.GetTranslation() });
			RotationKeys.Add({ BindPose.GetRotation() });
			ScaleKeys.Add({ BindPose.GetScale3D() });
		}

		if (bEveryFrame) {
			const int32 Count = FMath::Max(1, NumFrames);

			HoldTo(PositionKeys[Track], Count);
			HoldTo(RotationKeys[Track], Count);
			HoldTo(ScaleKeys[Track], Count);
		}

		const int32 TrackKeys = FMath::Min3(PositionKeys[Track].Num(), RotationKeys[Track].Num(), ScaleKeys[Track].Num());

		FTransform CloudPose = BindPose;
		FTransform ReadBase = BindPose;

		for (int32 Key = 0; Key < TrackKeys; ++Key) {
			/* Read again only where a base moves along the sequence; otherwise once is every key */
			if (Key == 0 || bEveryFrame) {
				CloudPose = CloudKeys != nullptr ? ReadCloudKeyAt(*CloudKeys, CloudPositionAt(Key), BindPose) : BindPose;

				/* The base as the bake reads it. A bone the base has no track for is left at the bind
				 * pose and not retargeted. A frame of the sequence itself is the bind pose here, since
				 * the difference is nothing at that frame and so the bone is written holding it. */
				if (bProjectTrack) {
					ReadBase = BaseRead.Apply(BoneIndex, ProjectModel->EvaluateBoneTrackTransform(BoneName, ProjectTimeAt(Key), EAnimInterpolationType::Linear));
				} else if (bOwnFrame) {
					ReadBase = Own.Apply(BoneIndex, BindPose);
				} else {
					ReadBase = BindPose;
				}
			}

			FVector& Position = PositionKeys[Track][Key];
			FQuat& Rotation = RotationKeys[Track][Key];
			FVector& Scale = ScaleKeys[Track][Key];

			/* The Cloud's own sums undone, which leaves the difference the game shipped: a turn after
			 * the base's, a move from it, and a scale against it */
			const FQuat TurnedBy = Rotation * CloudPose.GetRotation().Inverse();
			const FVector MovedBy = Position - CloudPose.GetTranslation();
			const FVector ScaledBy = Scale * FTransform::GetSafeScaleReciprocal(CloudPose.GetScale3D());

			/* Put back over the base as the bake reads it, and taken back to what this sequence has
			 * to hold for the bake to read that */
			FQuat Turned = TurnedBy * ReadBase.GetRotation();
			Turned.Normalize();

			const FTransform Held = Own.Invert(BoneIndex, FTransform(Turned, MovedBy + ReadBase.GetTranslation(), ScaledBy * ReadBase.GetScale3D()));

			Position = Held.GetTranslation();
			Rotation = Held.GetRotation();
			Rotation.Normalize();
			Scale = Held.GetScale3D();
		}
	}

	UE_LOG(LogReflection, Display, TEXT("\"%s\" was moved off %s and onto %s, read the way the bake reads \"%s\""),
		*AssetName,
		CloudBase.IsValid() ? *FString::Printf(TEXT("\"%s\""), *CloudBaseName) : TEXT("the bind pose"),
		ProjectBase != nullptr ? *FString::Printf(TEXT("\"%s\""), *ProjectBase->GetName()) : (bOwnFrame ? TEXT("its own frame") : TEXT("the bind pose")),
		*AnimSequence->GetRetargetTransformsSourceName().ToString());
}
#endif

int32 IAnimSequenceImporter::BuildTracks(UAnimSequence* AnimSequence, USkeleton* Skeleton, const TSharedPtr<FJsonObject>& Payload) const {
	const TArray<TSharedPtr<FJsonValue>>* TracksJson = nullptr;

	if (!Payload->TryGetArrayField(TEXT("tracks"), TracksJson)) return 0;

	const int32 NumFrames = FMath::Max(1, Payload->GetIntegerField(TEXT("numFrames")));

	const float SequenceLength = Payload->HasField(TEXT("sequenceLength"))
		? static_cast<float>(Payload->GetNumberField(TEXT("sequenceLength")))
		: 0.0f;

	const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();

	TArray<FName> BoneNames;
	TArray<TArray<FVector>> PositionKeys;
	TArray<TArray<FQuat>> RotationKeys;
	TArray<TArray<FVector>> ScaleKeys;

	for (const TSharedPtr<FJsonValue>& TrackValue : *TracksJson) {
		const TSharedPtr<FJsonObject> TrackJson = TrackValue.IsValid() ? TrackValue->AsObject() : nullptr;
		if (!TrackJson.IsValid()) continue;

		FString BoneName;
		if (!TrackJson->TryGetStringField(TEXT("bone"), BoneName) || BoneName.IsEmpty()) continue;

		const int32 BoneIndex = RefSkeleton.FindBoneIndex(FName(*BoneName));
		if (BoneIndex == INDEX_NONE) continue;

		/* The Cloud sends an additive sequence as the animation rather than as the difference, the
		 * way the engine keeps its own, so a channel with no keys is the bind pose either way */
		const FTransform RefPose = RefSkeleton.GetRefBonePose()[BoneIndex];

		const TArray<TSharedPtr<FJsonValue>>* Positions = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Rotations = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Scales = nullptr;

		TrackJson->TryGetArrayField(TEXT("positions"), Positions);
		TrackJson->TryGetArrayField(TEXT("rotations"), Rotations);
		TrackJson->TryGetArrayField(TEXT("scales"), Scales);

		/* A channel the cook left out comes back with no keys, and the bone holds the pose it is
		 * played against rather than moving to nothing */
		const int32 PositionCount = Positions != nullptr ? Positions->Num() / 3 : 0;
		const int32 RotationCount = Rotations != nullptr ? Rotations->Num() / 4 : 0;
		const int32 ScaleCount = Scales != nullptr ? Scales->Num() / 3 : 0;

		TArray<FVector> TrackPositions;
		TArray<FQuat> TrackRotations;
		TArray<FVector> TrackScales;

		if (PositionCount == 0) {
			TrackPositions.Add(RefPose.GetTranslation());
		} else {
			TrackPositions.Reserve(PositionCount);

			for (int32 Key = 0; Key < PositionCount; ++Key) {
				TrackPositions.Add(FVector(
					ReadKeyFloat(Positions, Key * 3),
					ReadKeyFloat(Positions, Key * 3 + 1),
					ReadKeyFloat(Positions, Key * 3 + 2)
				));
			}
		}

		if (RotationCount == 0) {
			TrackRotations.Add(RefPose.GetRotation());
		} else {
			TrackRotations.Reserve(RotationCount);

			for (int32 Key = 0; Key < RotationCount; ++Key) {
				FQuat Rotation(
					ReadKeyFloat(Rotations, Key * 4),
					ReadKeyFloat(Rotations, Key * 4 + 1),
					ReadKeyFloat(Rotations, Key * 4 + 2),
					ReadKeyFloat(Rotations, Key * 4 + 3)
				);

				Rotation.Normalize();

				TrackRotations.Add(Rotation);
			}
		}

		if (ScaleCount == 0) {
			TrackScales.Add(RefPose.GetScale3D());
		} else {
			TrackScales.Reserve(ScaleCount);

			for (int32 Key = 0; Key < ScaleCount; ++Key) {
				TrackScales.Add(FVector(
					ReadKeyFloat(Scales, Key * 3),
					ReadKeyFloat(Scales, Key * 3 + 1),
					ReadKeyFloat(Scales, Key * 3 + 2)
				));
			}
		}

		/* The three channels go in as one track, and the controller takes them only if all three
		 * are the same length: a bone whose rotation was keyed and whose translation was left
		 * constant arrives as sixty keys against one, and the track is refused whole. So a channel
		 * shorter than the track it belongs to is held at its last value for the rest of it, which
		 * is the pose it was in anyway. */
		const int32 TrackKeys = FMath::Max3(TrackPositions.Num(), TrackRotations.Num(), TrackScales.Num());

		/* The key held onto is copied out first. Growing the array it came from moves the array,
		 * and the element would then be read back through a reference to the memory it has just
		 * been freed from. */
		auto HoldLastKey = [](auto& Keys, const int32 Count) {
			if (Keys.Num() >= Count) return;

			const auto Held = Keys.Last();

			Keys.Reserve(Count);

			while (Keys.Num() < Count) {
				Keys.Add(Held);
			}
		};

		HoldLastKey(TrackPositions, TrackKeys);
		HoldLastKey(TrackRotations, TrackKeys);
		HoldLastKey(TrackScales, TrackKeys);

		BoneNames.Add(FName(*BoneName));
		PositionKeys.Add(MoveTemp(TrackPositions));
		RotationKeys.Add(MoveTemp(TrackRotations));
		ScaleKeys.Add(MoveTemp(TrackScales));
	}

	if (BoneNames.Num() == 0) return 0;

#if ENGINE_UE5 && ENGINE_MINOR_VERSION >= 2
	RebaseOntoProjectBase(AnimSequence, Skeleton, RefSkeleton, Payload, NumFrames, BoneNames, PositionKeys, RotationKeys, ScaleKeys);
#endif

	/* The rate the frames were laid out at, which is the sequence's own: the last frame lands on
	 * the end of it rather than a frame beyond it. */
	const int32 FrameSpans = FMath::Max(1, NumFrames - 1);

	const FFrameRate FrameRate = FramesLaidOutAt(NumFrames > 1 ? FrameSpans : 0, SequenceLength);

/* 5.2 is where raw animation data moved behind the data model and its controller */
#if ENGINE_UE5 && ENGINE_MINOR_VERSION >= 2
	IAnimationDataController& Controller = AnimSequence->GetController();

	Controller.OpenBracket(NSLOCTEXT("Reflection", "BuildAnimationSequence", "Building animation sequence"), false);
	Controller.InitializeModel();

	Controller.SetFrameRate(FrameRate, false);
	Controller.SetNumberOfFrames(FFrameNumber(FrameSpans), false);

	for (int32 Track = 0; Track < BoneNames.Num(); ++Track) {
		Controller.AddBoneCurve(BoneNames[Track], false);
		Controller.SetBoneTrackKeys(BoneNames[Track], PositionKeys[Track], RotationKeys[Track], ScaleKeys[Track], false);
	}

	Controller.NotifyPopulated();
	Controller.CloseBracket(false);
#elif ENGINE_UE4
#if UE4_21_BELOW
	/* The frame count was a plain member before 4.22 */
	AnimSequence->NumFrames = NumFrames;
#else
	AnimSequence->SetRawNumberOfFrame(NumFrames);
#endif
	AnimSequence->SequenceLength = SequenceLength > 0.0f
		? SequenceLength
		: (NumFrames > 1 ? (NumFrames - 1) / 30.0f : 1.0f);

	for (int32 Track = 0; Track < BoneNames.Num(); ++Track) {
		FRawAnimSequenceTrack RawTrack;

		RawTrack.PosKeys = PositionKeys[Track];
		RawTrack.RotKeys = RotationKeys[Track];
		RawTrack.ScaleKeys = ScaleKeys[Track];

		AnimSequence->AddNewRawTrack(BoneNames[Track], &RawTrack);
	}

	/* Compresses what was just written, which is what the sequence plays from */
	AnimSequence->PostProcessSequence();
#else
	/* 5.0 and 5.1 have the data model and the same controller in front of it, under the names it
	 * was first written with: the model is emptied rather than initialized, a bone gets a track
	 * rather than a curve, and the span is set as the seconds it plays for rather than the frames
	 * it holds. Emptying it leaves 30fps over a minimum length behind, so the rate is set before
	 * the length and the length worked back out of it: a length the rate divides exactly is what
	 * lands the model on the frame count the branch above sets directly. */
	IAnimationDataController& Controller = AnimSequence->GetController();

	Controller.OpenBracket(NSLOCTEXT("Reflection", "BuildAnimationSequence", "Building animation sequence"), false);
	Controller.ResetModel(false);

	Controller.SetFrameRate(FrameRate, false);
	Controller.SetPlayLength(static_cast<float>(FrameRate.AsSeconds(FFrameNumber(FrameSpans))), false);

	for (int32 Track = 0; Track < BoneNames.Num(); ++Track) {
		Controller.AddBoneTrack(BoneNames[Track], false);
		Controller.SetBoneTrackKeys(BoneNames[Track], PositionKeys[Track], RotationKeys[Track], ScaleKeys[Track], false);
	}

	Controller.NotifyPopulated();
	Controller.CloseBracket(false);

#endif

	return BoneNames.Num();
}
