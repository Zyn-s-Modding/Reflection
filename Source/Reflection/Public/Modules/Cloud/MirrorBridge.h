/* Copyright Reflection Contributors 2024-2026 */

#pragma once

#include "CoreMinimal.h"

/* An export Mirror asked for: assets out of one of its profiles, each named the way the export
 * endpoint takes it */
struct FMirrorBridgeJob {
	FString Id;

	/* The profile, by its file id. Every request the job makes is pinned to it, the same as picking
	 * it in the profiles panel pins the editor's. */
	FString Build;
	FString BuildName;

	TArray<FString> Paths;
};

/* Mirror's way into the editor.
 *
 * Mirror cannot reach the editor, so the editor asks: it keeps a request open to Mirror, which
 * Mirror answers the moment somebody exports an asset from its asset browser. The asset is reflected
 * the way Reflect From Path would, and everything Reflection logs while it is at it goes back to
 * Mirror as it is written, along with how each asset went, so whoever asked can follow it there.
 *
 * Asks nothing of anybody while Mirror is closed: a refused connection is retried every few seconds,
 * further apart the longer it goes on. Reflection.Mirror.Bridge 0 switches it off. */
class REFLECTION_API FMirrorBridge {
public:
	/* Imports a job's assets, saying how each one went as it gets through them. The editor's own
	 * reflects them in the open editor; a commandlet hands in its own. */
	using FRunner = TFunction<void(const FMirrorBridgeJob& Job, const TFunction<void(const FString& Path, bool bReflected)>& OnReflected)>;

	/* Starts asking once the editor is up. Nothing in a commandlet, which calls Start itself. */
	static void Register();
	static void Unregister();

	/* For a commandlet serving Mirror, which has no editor loop: asks with Runner, driven by Tick */
	static void Start(FRunner InRunner, bool bHeadless);
	static void Stop();

	static void Tick(float DeltaSeconds);

	/* Sends whatever has been logged since the last send.
	 *
	 * Blocking waits call this, since that is where an import spends most of its time and the editor
	 * loop is not running while it does. Game thread only, and nothing outside a job. */
	static void Pump();

	static bool IsRunningJob();

	/* How long since the last job finished, or since asking started if there has been none */
	static double SecondsIdle();
};
