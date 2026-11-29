/* Copyright Reflection Contributors 2024-2026 */

#pragma once

#include "CoreMinimal.h"
#include "Redirector.generated.h"

class FJsonObject;
class FJsonValue;

/* A point in a redirector */
USTRUCT()
struct FRRedirectorPoint {
	GENERATED_BODY()
public:
	/* Case-insensitive match.
	 * Start with '/' to match a complete path prefix.
	 * Omit it to replace the first occurrence inside the path. */
	UPROPERTY(EditAnywhere, Config, Category = RedirectorPoint)
	FString From;

	/* Replacement for the matching part of the path.
	 * A prefix may name a mount or a folder.
	 * Example: "/Zynifier/" */
	UPROPERTY(EditAnywhere, Config, Category = RedirectorPoint)
	FString To;
};

/* A field the export calls one thing and this project's property calls another */
USTRUCT()
struct FRPropertyRedirect {
	GENERATED_BODY()
public:
	/* The class or struct this is kept to, along with everything derived from it. Named without
	 * the prefix, such as "FortItemDefinition". Empty for every type. */
	UPROPERTY(EditAnywhere, Config, Category = PropertyRedirect)
	FString Type;

	/* The field as the export names it */
	UPROPERTY(EditAnywhere, Config, Category = PropertyRedirect)
	FString From;

	/* The property here it is read into. Only where the export has no field of this name. */
	UPROPERTY(EditAnywhere, Config, Category = PropertyRedirect)
	FString To;
};

USTRUCT()
struct FRRedirector {
	GENERATED_BODY()
public:
	bool IsEnabled() const;

	/* What this one is called, which is all anything showing a moved path can say about why */
	FName GetName() const { return Name; }
	void SetName(const FName InName) { Name = InName; }

	/* The toggle on its own, which is not the same question as IsEnabled: that one also asks
	 * whether this redirector is meant for the profile that is loaded */
	bool IsOn() const { return Enable; }
	void SetOn(const bool bOn) { Enable = bOn; }

	/* The profiles this one is kept to, empty for all of them */
	const TArray<FString>& GetProfiles() const { return Profiles; }
	void SetProfiles(const TArray<FString>& InProfiles) { Profiles = InProfiles; }

private:
	/* The name of this redirector. */
	UPROPERTY(EditAnywhere, Config, Category = Redirector)
	FName Name;
	
	/* Master toggle for this redirector.
	 * If false, this redirector is always disabled regardless of any other setting. */
	UPROPERTY(EditAnywhere, Config, Category = Redirector)
	bool Enable = true;

public:
	/* Ordered list of redirect rules applied to the path.
	 * Each point can modify the result of the previous one. */
	UPROPERTY(EditAnywhere, Config, Category = Redirector)
	TArray<FRRedirectorPoint> Points;

	/* Fields read into a property of another name. The first one in order with a field the export
	 * has is the one used. */
	UPROPERTY(EditAnywhere, Config, Category = Redirector)
	TArray<FRPropertyRedirect> Properties;

private:
	/* Optional whitelist of profile names that can use this redirector.
	 * Compared against the current cloud profile (exact match).
	 *
	 * If empty, the redirector is enabled for all profiles. */
	UPROPERTY(EditAnywhere, Config, Category = Metadata)
	TArray<FString> Profiles;
};

/* What a redirect would do to a path, without doing it. */
struct FRRedirectPreview {
	/* The path every matching point left behind, which is where the asset lands */
	FString Path;

	/* The redirectors that moved it, in the order they were applied */
	TArray<FName> By;

	/* The same ones by where they sit in the settings, for anything that has to tell two apart
	 * when both are called the same or neither is called anything */
	TArray<int32> Indices;

	bool Moved() const { return By.Num() > 0; }
};

/* Redirect Handler */
struct FRRedirects {
	static TMap<FString, FString> History;

	static void Clear();
	/* When Path is a folder, pass the full original package path as AlternatePackage.
	 * An asset reference may also pass the package it would have if split apart. */
	static void Redirect(FString& Path, const FString& AlternatePackage = FString());
	static void Reverse(FString& Path);

	/* A reference as the game wrote it (/Mount/Folder/Asset.Asset, with a subobject after a colon,
	 * the kind in front of it in quotes, or the cloud's spelling of a project path), turned into the
	 * object path the same asset has here: its package put through Redirect the way an imported
	 * asset's package is, or into the engine content folder where it is engine content the engine
	 * hasn't got. Code (/Script/) is left where it is. "None" and nothing come back empty.
	 *
	 * A hard reference gets there by being resolved to the object it names. A soft one is only ever
	 * a path, so the path itself has to be moved, or it keeps pointing at where the game kept the
	 * asset while the asset lands somewhere else. */
	static FString RedirectReference(const FString& Reference);

	/* Every path the game could keep an asset at that would land at Path here, most likely first.
	 *
	 * Reverse only knows what this session redirected, so an asset imported in an earlier session
	 * can't be turned back into the path Cloud answers to by it. This runs each redirect point
	 * backwards instead, along with the engine content folder, and keeps each path that a redirect
	 * forwards takes back to Path. More than one point can lead to the same place, so there can be
	 * more than one answer; whoever asks Cloud takes the first one it has. Path itself isn't listed. */
	static TArray<FString> Sources(const FString& Path);

	/* Where a path would end up, for anything that only means to show it.
	 *
	 * Redirect keeps a history so a moved path can be turned back into the one Cloud answers to.
	 * Nothing is being imported here, so there would be nothing to turn back, and a history entry
	 * for a path that was never fetched is one Reverse can later find instead of the real one. */
	static FRRedirectPreview Preview(const FString& Path);

	/* What the property redirects have for a property of Type, out of the fields the export
	 * wrote. Null where none of them has anything for it. */
	static TSharedPtr<FJsonValue> RedirectedProperty(const UStruct* Type, const FString& Property, const FJsonObject& Fields);

	/* Whether a redirect reads this field into a property Type has, so it isn't being left out */
	static bool PlacesField(const UStruct* Type, const FString& Field);
};
