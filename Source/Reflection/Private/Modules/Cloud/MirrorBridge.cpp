/* Copyright Reflection Contributors 2024-2026 */

#include "Modules/Cloud/MirrorBridge.h"
#include "Engine/Compatibility.h" /* engine version macros */
#if UE4_21_BELOW
#include "Misc/OutputDeviceHelper.h"
#endif

#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "GenericPlatform/GenericPlatformHttp.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Logging/LogVerbosity.h"
#include "Misc/App.h"
#include "Misc/DateTime.h"
#include "Misc/EngineVersion.h"
#include "Misc/Guid.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/UObjectGlobals.h"

#include <atomic>

#include "Engine/Compatibility.h"
#include "Engine/EngineUtilities.h"
#include "Engine/Log.h"
#include "Importers/Constructor/Asset.h"
#include "Importers/Constructor/ImportIssues.h"
#include "Importers/Constructor/ImportJob.h"
#include "Modules/Cloud/Cloud.h"
#include "Modules/Cloud/Prefetch.h"
#include "Modules/Cloud/Remote.h"
#include "Modules/Metadata.h"
#include "Modules/Toolbar/Tools/ImportFromPath.h"
#include "Settings/Redirector.h"
#include "Settings/Runtime.h"
#include "Utilities/AssetPaths.h"
#include "Utilities/ContentBrowser.h"

/* Named rather than anonymous: unity builds put this file in with others that keep globals of the
 * same names in their own anonymous namespaces, which is one namespace once they share a file */
namespace MirrorBridgeImpl {
	TAutoConsoleVariable<int32> CVarMirrorBridge(
		TEXT("Reflection.Mirror.Bridge"),
		1,
		TEXT("Let Mirror's asset browser send assets to this editor. 0 stops asking Mirror for them.")
	);

	/* How long Mirror is asked to hold a request open while it has nothing. Well inside any timeout
	 * the HTTP module puts on a request, and long enough that an idle editor asks a handful of times
	 * a minute. */
	constexpr int32 HoldSeconds = 10;

	/* Between tries while Mirror isn't there, doubling up to the longest */
	constexpr double RetryShortest = 2.0;
	constexpr double RetryLongest = 15.0;

	/* A Mirror that answers but has no bridge is not going to grow one while it stays open */
	constexpr double RetryWithoutBridge = 60.0;

	/* Lines go to Mirror at most this often, so a chatty import is a few requests a second rather
	 * than one per line */
	constexpr double SendInterval = 0.2;

	/* Said even when there is nothing to say, so Mirror can tell a long import from a lost one */
	constexpr double HeartbeatInterval = 15.0;

	constexpr double TickInterval = 0.1;

	struct FBridgeLine {
		int64 Sequence = 0;
		double Time = 0.0;
		FString Category;
		ELogVerbosity::Type Verbosity = ELogVerbosity::Log;
		FString Text;
	};

	double UnixNow() {
		return (FDateTime::UtcNow() - FDateTime(1970, 1, 1)).GetTotalSeconds();
	}

	/* What Reflection says while a job runs, held until it is sent.
	 *
	 * Registered for as long as the bridge is, and only keeping anything while a job is running, so
	 * nothing has to be added to the log or taken out of it while other threads are writing to it. */
	class FBridgeLogCapture final : public FOutputDevice {
	public:
		virtual void Serialize(const TCHAR* Text, const ELogVerbosity::Type Verbosity, const FName& Category) override {
			if (!bCapturing || Text == nullptr) return;

			const ELogVerbosity::Type Level = static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask);

			if (!IsWanted(Level, Category)) return;

			FString Line(Text);
			Line.TrimEndInline();

			if (Line.IsEmpty()) return;

			FScopeLock Lock(&Guard);

			FBridgeLine& Added = Pending.AddDefaulted_GetRef();
			Added.Sequence = ++Sequence;
			Added.Time = UnixNow();
			Added.Category = Category.ToString();
			Added.Verbosity = Level;
			Added.Text = MoveTemp(Line);
		}

		/* Written to from whichever thread logs, behind its own lock */
		virtual bool CanBeUsedOnAnyThread() const override {
			return true;
		}

		void Begin() {
			FScopeLock Lock(&Guard);

			Pending.Reset();
			Sequence = 0;
			bCapturing = true;
		}

		void End() {
			bCapturing = false;
		}

		TArray<FBridgeLine> Take() {
			FScopeLock Lock(&Guard);

			return MoveTemp(Pending);
		}

	private:
		/* Everything Reflection's own categories say short of verbose, and whatever else in the
		 * editor warns or fails while the job runs, since that is usually the reason an asset came
		 * out wrong */
		static bool IsWanted(const ELogVerbosity::Type Level, const FName& Category) {
			if (Level <= ELogVerbosity::Warning) return true;
			if (Level > ELogVerbosity::Log) return false;

			return Category.ToString().StartsWith(TEXT("LogReflect"));
		}

		FCriticalSection Guard;
		TArray<FBridgeLine> Pending;
		int64 Sequence = 0;
		std::atomic<bool> bCapturing { false };
	};

	FBridgeLogCapture GCapture;
	bool GCaptureRegistered = false;

	bool GStarted = false;
	bool GHeadless = false;
	FMirrorBridge::FRunner GRunner;

#if ENGINE_UE5
	FTSTicker::FDelegateHandle GTickerHandle;
#else
	FDelegateHandle GTickerHandle;
#endif

	/* Who is asking, which is how Mirror tells two editors apart. One per session. */
	FString GEditorId;

	/* The request Mirror is holding open, if there is one */
	TOptional<FReflectionHttpRequest> GAsking;
	bool bAsking = false;
	double GNextAsk = 0.0;
	double GRetry = RetryShortest;

	/* Handed over by Mirror, not yet started because the editor was busy */
	TArray<FMirrorBridgeJob> GReceived;

	/* Mirror asking where assets would land here, which its asset browser shows before anything is
	 * exported. Answered off the editor's own redirects, the same way the reflect dialog says it. */
	struct FWhereQuery {
		FString Id;

		/* Who the paths belong to, which redirectors are kept to and paths are spelled with */
		FString Project;
		FString Profile;

		TArray<FString> Paths;
	};

	TArray<FWhereQuery> GQueries;

	bool GRunning = false;
	FMirrorBridgeJob GJob;
	double GLastSent = 0.0;
	double GIdleSince = 0.0;

	FString Encode(const FString& Value) {
		return FGenericPlatformHttp::UrlEncode(Value);
	}

	FString Serialize(const TSharedRef<FJsonObject>& Object) {
		FString Written;
		const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Written);
		FJsonSerializer::Serialize(Object, Writer);

		return Written;
	}

	TArray<TSharedPtr<FJsonValue>> LinesToJson(const TArray<FBridgeLine>& Lines) {
		TArray<TSharedPtr<FJsonValue>> Values;
		Values.Reserve(Lines.Num());

		for (const FBridgeLine& Line : Lines) {
			const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
			Object->SetNumberField(TEXT("seq"), static_cast<double>(Line.Sequence));
			Object->SetNumberField(TEXT("time"), Line.Time);
			Object->SetStringField(TEXT("category"), Line.Category);
#if UE4_21_BELOW
			Object->SetStringField(TEXT("verbosity"), FOutputDeviceHelper::VerbosityToString(Line.Verbosity));
#else
			Object->SetStringField(TEXT("verbosity"), ToString(Line.Verbosity));
#endif
			Object->SetStringField(TEXT("text"), Line.Text);

			Values.Add(MakeShared<FJsonValueObject>(Object));
		}

		return Values;
	}

	/* Sent without the build pinned, since the bridge is Mirror's rather than any one profile's, and
	 * not through ExecuteRequestAsync, whose warning on failure would be captured and sent again */
	void PostToMirror(const FString& Path, const TSharedRef<FJsonObject>& Body) {
		const FReflectionHttpRequest Request = FHttpModule::Get().CreateRequest();

		Body->SetStringField(TEXT("editor"), GEditorId);

		Request->SetURL(Cloud::URL + Path);
		Request->SetVerb(TEXT("POST"));
		Request->SetHeader(TEXT("Content-Type"), TEXT("application/json"));
		Request->SetContentAsString(Serialize(Body));
		Request->OnProcessRequestComplete().BindLambda([](FHttpRequestPtr, FHttpResponsePtr, bool) {});
		Request->ProcessRequest();
	}

	FString JobPath(const FString& What) {
		return FString::Printf(TEXT("/api/bridge/jobs/%s/%s"), *GJob.Id, *What);
	}

	void SendLines(const bool bForce) {
		if (!GRunning) return;

		const double Now = FPlatformTime::Seconds();

		if (!bForce && Now - GLastSent < SendInterval) return;

		TArray<FBridgeLine> Lines = GCapture.Take();

		if (Lines.Num() == 0 && Now - GLastSent < HeartbeatInterval) return;

		GLastSent = Now;

		const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetArrayField(TEXT("lines"), LinesToJson(Lines));

		PostToMirror(JobPath(TEXT("log")), Body);
	}

	/* The folder the .uproject sits in, which is what tells two copies of one project apart where
	 * the project's own name is the same */
	FString ProjectFolderName() {
		FString Folder = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		FPaths::NormalizeDirectoryName(Folder);

		const FString Name = FPaths::GetCleanFilename(Folder);

		return Name.IsEmpty() ? FString(FApp::GetProjectName()) : Name;
	}

	void TryAgainLater(const double Seconds) {
		GNextAsk = FPlatformTime::Seconds() + Seconds;
	}

	void Backoff() {
		TryAgainLater(GRetry);
		GRetry = FMath::Min(GRetry * 2.0, RetryLongest);
	}

	TArray<FString> ReadPaths(const TSharedPtr<FJsonObject>& Object) {
		TArray<FString> Read;
		const TArray<TSharedPtr<FJsonValue>>* Paths = nullptr;

		if (Object->TryGetArrayField(TEXT("paths"), Paths)) {
			for (const TSharedPtr<FJsonValue>& Value : *Paths) {
				FString Path;

				if (Value.IsValid() && Value->TryGetString(Path) && !Path.TrimStartAndEnd().IsEmpty()) {
					Read.Add(Path.TrimStartAndEnd());
				}
			}
		}

		return Read;
	}

	/* Mirror sends two kinds of thing: an export to run, and a question about where paths would
	 * land. False when it is neither, or can't be read. */
	bool ReadWork(const FString& Body) {
		TSharedPtr<FJsonObject> Object;

		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Body), Object) || !Object.IsValid()) return false;

		FString Id;
		if (!Object->TryGetStringField(TEXT("id"), Id) || Id.IsEmpty()) return false;

		FString Kind;
		Object->TryGetStringField(TEXT("kind"), Kind);

		if (Kind == TEXT("where")) {
			FWhereQuery& Query = GQueries.AddDefaulted_GetRef();
			Query.Id = Id;
			Object->TryGetStringField(TEXT("project"), Query.Project);
			Object->TryGetStringField(TEXT("profile"), Query.Profile);
			Query.Paths = ReadPaths(Object);

			return true;
		}

		/* Anything that isn't an export is something this build doesn't know how to do, and is
		 * never taken for one */
		if (!Kind.IsEmpty() && Kind != TEXT("export")) return false;

		FMirrorBridgeJob& Job = GReceived.AddDefaulted_GetRef();
		Job.Id = Id;
		Object->TryGetStringField(TEXT("build"), Job.Build);
		Object->TryGetStringField(TEXT("buildName"), Job.BuildName);
		Job.Paths = ReadPaths(Object);

		return true;
	}

	/* The package an import of a cloud path is made at before any redirect, the way
	 * FAssetUtilities::CreateAssetPackage works it out: the project's own content under /Game, and
	 * anything else under the folder its Content sits in, which is the name its plugin mounts as.
	 * FortniteGame/Plugins/GameFeatures/BRCosmetics/Content/A/B is /BRCosmetics/A/B. */
	FString UnredirectedPackagePath(const FString& CloudPath) {
		FString Root;
		FString Rest;

		if (!CloudPath.Split(TEXT("/Content/"), &Root, &Rest)) {
			return ToEditorPackagePathDirect(CloudPath);
		}

		const FString& Project = GReflectionRuntime.Profile.ProjectName;
		const FString Mount = !Project.IsEmpty() && Root.Equals(Project, ESearchCase::IgnoreCase) ? FString(TEXT("Game")) : FPaths::GetCleanFilename(Root);

		return TEXT("/") + Mount + TEXT("/") + Rest;
	}

	/* Where each path lands: engine content wherever the engine content setting puts it, and
	 * everything else at its package path put through a preview of the redirectors, which moves
	 * nothing and records nothing.
	 *
	 * Which redirectors apply and how a path is spelled both follow the profile the paths come from,
	 * which is not necessarily the one the editor last talked to, so that is lent for the answer. */
	void AnswerQueries() {
		const TArray<FWhereQuery> Queries = MoveTemp(GQueries);
		GQueries.Reset();

		for (const FWhereQuery& Query : Queries) {
			const FRCloudProfile Before = GReflectionRuntime.Profile;

			if (!Query.Project.IsEmpty()) GReflectionRuntime.Profile.ProjectName = Query.Project;
			if (!Query.Profile.IsEmpty()) GReflectionRuntime.Profile.Name = Query.Profile;

			TArray<TSharedPtr<FJsonValue>> Results;

			for (const FString& Path : Query.Paths) {
				const FString Direct = UnredirectedPackagePath(Path);

				FString Lands = Direct;
				TArray<TSharedPtr<FJsonValue>> By;

				{
					FString Destination;
					if (FAssetUtilities::TryGetEngineContentDestination(Path, Destination)) {
						Lands = Destination;
						By.Add(MakeShared<FJsonValueString>(TEXT("Redirect Engine Content")));
					} else {
						const FRRedirectPreview Preview = FRRedirects::Preview(Direct);

						if (Preview.Moved()) Lands = Preview.Path;

						for (const FName& Name : Preview.By) {
							By.Add(MakeShared<FJsonValueString>(Name.ToString()));
						}
					}
				}

				const TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
				Result->SetStringField(TEXT("path"), Path);
				Result->SetStringField(TEXT("editorPath"), Direct);
				Result->SetStringField(TEXT("lands"), Lands);

				Result->SetArrayField(TEXT("by"), By);

				Results.Add(MakeShared<FJsonValueObject>(Result));
			}

			GReflectionRuntime.Profile = Before;

			const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
			Body->SetArrayField(TEXT("results"), Results);

			PostToMirror(FString::Printf(TEXT("/api/bridge/queries/%s"), *Query.Id), Body);
		}
	}

	/* Responses are delivered from the HTTP manager's tick, which a blocking wait in the middle of an
	 * unrelated import also drives, so the job is only kept here and started from the next tick */
	void OnAnswered(FHttpRequestPtr, const FHttpResponsePtr Response, const bool bSucceeded) {
		bAsking = false;
		GAsking.Reset();

		/* Mirror isn't open, or its Cloud API is switched off */
		if (!bSucceeded || !Response.IsValid() || Response->GetResponseCode() == 0) {
			Backoff();

			return;
		}

		GRetry = RetryShortest;

		const int32 Code = Response->GetResponseCode();

		/* Nothing came up in time, which is the cue to ask again */
		if (Code == 204) {
			TryAgainLater(0.0);

			return;
		}

		/* A Mirror from before the bridge */
		if (Code == 404) {
			TryAgainLater(RetryWithoutBridge);

			return;
		}

		if (Code != 200) {
			Backoff();

			return;
		}

		if (!ReadWork(Response->GetContentAsString())) {
			UE_LOG(LogReflection, Warning, TEXT("Mirror sent something that could not be read"));

			TryAgainLater(RetryShortest);

			return;
		}

		TryAgainLater(0.0);
	}

	/* Not while something else is importing or the editor is playing, and not while a modal wait
	 * is parked on the game thread: two imports building assets at once is not something the
	 * importers survive */
	bool IsEditorFree() {
		if (GHeadless) return true;

		if (FBlockingRequestScope::IsActive() || FImportJob::IsRunning()) return false;
		if (GEditor != nullptr && GEditor->PlayWorld != nullptr) return false;
		if (GIsSavingPackage || IsGarbageCollecting()) return false;

		return true;
	}

	void Ask() {
		const FReflectionHttpRequest Request = FHttpModule::Get().CreateRequest();

		FString URL = FString::Printf(
			TEXT("%s/api/bridge/next?editor=%s&project=%s&projectFile=%s&engine=%s&plugin=%s&wait=%d&can=where"),
			*Cloud::URL,
			*Encode(GEditorId),
			*Encode(ProjectFolderName()),
			*Encode(FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath())),
			*Encode(FEngineVersion::Current().ToString(EVersionComponent::Patch)),
			*Encode(FRMetadata::Version),
			HoldSeconds
		);

		if (GHeadless) {
			URL += TEXT("&headless=true");
		}

		Request->SetURL(URL);
		Request->SetVerb(TEXT("GET"));
		Request->OnProcessRequestComplete().BindStatic(&OnAnswered);

		bAsking = true;
		GAsking.Emplace(Request);

		if (!Request->ProcessRequest()) {
			bAsking = false;
			GAsking.Reset();

			Backoff();
		}
	}

	/* Reflects the job's assets in the open editor, the way Reflect From Path would */
	void ReflectInEditor(const FMirrorBridgeJob& Job, const TFunction<void(const FString&, bool)>& OnReflected) {
		/* Read out of the profile the asset was picked from, then left the way it was */
		const FString PinnedBefore = Cloud::Build;
		Cloud::Build = Job.Build;

		ON_SCOPE_EXIT {
			Cloud::Build = PinnedBefore;
		};

		GReflectionRuntime.Update();

		/* Same as the reflect button: redirect history is what a running job's references are
		 * turned back with, so it is only cleared with nothing else under way */
		if (!FImportJob::IsRunning()) {
			FRRedirects::Clear();
		}

		/* Cancelled from the progress dialog, which is somebody saying they are done waiting */
		if (!Cloud::EnsureMetadataBlocking()) {
			UE_LOG(LogReflection, Error, TEXT("Mirror would not say which project %s belongs to, so nothing was reflected"),
				*(Job.BuildName.IsEmpty() ? Job.Build : Job.BuildName));

			for (const FString& Path : Job.Paths) OnReflected(Path, false);

			return;
		}

		int32 Reflected = 0;

		FImportIssues::Begin();

		{
			const FScopedImportBrowse BrowseScope;

			/* The next few are fetched while the one before them is being built */
			const FCloudPrefetch::FScope PrefetchScope;
			TToolImportFromPath::QueueAhead(Job.Paths);

			for (const FString& Path : Job.Paths) {
				const bool bReflected = TToolImportFromPath::Import(Path);

				if (bReflected) Reflected++;

				FCloudPrefetch::AdvanceRun();
				OnReflected(Path, bReflected);
			}
		}

		const bool bSuccessful = Reflected == Job.Paths.Num();

		AppendNotification(
			FText::FromString(bSuccessful ? TEXT("Reflected From Mirror") : TEXT("Reflected From Mirror With Failures")),
			FText::FromString(FString::Printf(TEXT("%d of %d"), Reflected, Job.Paths.Num())),
			bSuccessful ? 2.0f : 5.0f,
			bSuccessful ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail,
			true,
			310.0f
		);

		FImportIssues::Finish();
	}

	TSharedRef<FJsonObject> IssueToJson(const FImportIssueAsset& Asset, const FImportIssue& Issue) {
		const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
		Object->SetStringField(TEXT("asset"), Asset.Name);
		Object->SetStringField(TEXT("path"), Asset.Path);
		Object->SetStringField(TEXT("type"), Asset.Type);
		Object->SetStringField(TEXT("kind"), GetImportIssueText(Issue.Kind).ToString());
		Object->SetStringField(TEXT("summary"), Issue.Summary);
		Object->SetStringField(TEXT("detail"), Issue.Detail);
		Object->SetNumberField(TEXT("count"), Issue.Count);

		return Object;
	}

	void RunJob(const FMirrorBridgeJob& Job) {
		GJob = Job;
		GLastSent = FPlatformTime::Seconds();
		GCapture.Begin();

		PostToMirror(JobPath(TEXT("start")), MakeShared<FJsonObject>());

		UE_LOG(LogReflection, Display, TEXT("Mirror sent %d asset(s) from %s"), Job.Paths.Num(),
			*(Job.BuildName.IsEmpty() ? FString(TEXT("the profile it has open")) : Job.BuildName));

		TArray<TPair<FString, bool>> Results;

		/* Held rather than read once at the end: an importer that runs a report of its own per asset
		 * starts it over each time, and these keep what each one said */
		TArray<TSharedPtr<FImportIssueAsset>> IssueAssets;

		const TFunction<void(const FString&, bool)> OnReflected = [&Results, &IssueAssets](const FString& Path, const bool bReflected) {
			Results.Emplace(Path, bReflected);

			for (const TSharedPtr<FImportIssueAsset>& Asset : FImportIssues::GetAssets()) {
				if (Asset.IsValid()) IssueAssets.AddUnique(Asset);
			}

			SendLines(true);
		};

		if (Job.Paths.Num() == 0) {
			UE_LOG(LogReflection, Warning, TEXT("Mirror sent an export with nothing in it"));
		} else if (GRunner) {
			GRunner(Job, OnReflected);
		} else {
			ReflectInEditor(Job, OnReflected);
		}

		int32 Reflected = 0;

		for (const TPair<FString, bool>& Result : Results) {
			if (Result.Value) Reflected++;
		}

		UE_LOG(LogReflection, Display, TEXT("Reflected %d of %d asset(s) Mirror sent"), Reflected, Job.Paths.Num());

		/* Lines can still be on their way to the capture from the log's own thread */
		if (GLog != nullptr) {
			GLog->FlushThreadedLogs();
		}

		GCapture.End();

		const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetArrayField(TEXT("lines"), LinesToJson(GCapture.Take()));

		TArray<TSharedPtr<FJsonValue>> ResultValues;

		for (const TPair<FString, bool>& Result : Results) {
			const TSharedRef<FJsonObject> Object = MakeShared<FJsonObject>();
			Object->SetStringField(TEXT("path"), Result.Key);
			Object->SetBoolField(TEXT("reflected"), Result.Value);

			ResultValues.Add(MakeShared<FJsonValueObject>(Object));
		}

		Body->SetArrayField(TEXT("results"), ResultValues);

		TArray<TSharedPtr<FJsonValue>> IssueValues;

		for (const TSharedPtr<FImportIssueAsset>& Asset : IssueAssets) {
			for (const TSharedPtr<FImportIssue>& Issue : Asset->Issues) {
				if (Issue.IsValid()) IssueValues.Add(MakeShared<FJsonValueObject>(IssueToJson(*Asset, *Issue)));
			}
		}

		Body->SetArrayField(TEXT("issues"), IssueValues);

		PostToMirror(JobPath(TEXT("finish")), Body);

		GRunning = false;
		GIdleSince = FPlatformTime::Seconds();
		TryAgainLater(0.0);
	}

	bool TickFromTicker(float DeltaSeconds) {
		FMirrorBridge::Tick(DeltaSeconds);

		return true;
	}

	void BeginAsking(const bool bHeadless) {
		if (GStarted) return;

		GStarted = true;
		GHeadless = bHeadless;
		GEditorId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		GNextAsk = 0.0;
		GRetry = RetryShortest;
		GIdleSince = FPlatformTime::Seconds();

		if (!GCaptureRegistered && GLog != nullptr) {
			GLog->AddOutputDevice(&GCapture);
			GCaptureRegistered = true;
		}
	}

	void EndAsking() {
		if (!GStarted) return;

		GStarted = false;

		/* Answered after this, it would land in a module that may be gone */
		if (GAsking.IsSet()) {
			const FReflectionHttpRequest Request = GAsking.GetValue();
			GAsking.Reset();

			Request->OnProcessRequestComplete().Unbind();
			Request->CancelRequest();
		}

		bAsking = false;
		GReceived.Reset();
		GQueries.Reset();

		if (GCaptureRegistered && GLog != nullptr) {
			GCapture.End();
			GLog->RemoveOutputDevice(&GCapture);
			GCaptureRegistered = false;
		}
	}

	void Register() {
		if (IsRunningCommandlet() || IsRunningDedicatedServer()) return;
		if (GTickerHandle.IsValid()) return;

		BeginAsking(false);

		const FTickerDelegate Delegate = FTickerDelegate::CreateStatic(&TickFromTicker);

#if ENGINE_UE5
		GTickerHandle = FTSTicker::GetCoreTicker().AddTicker(Delegate, TickInterval);
#else
		GTickerHandle = FTicker::GetCoreTicker().AddTicker(Delegate, TickInterval);
#endif
	}

	void Unregister() {
		if (GTickerHandle.IsValid()) {
#if ENGINE_UE5
			FTSTicker::GetCoreTicker().RemoveTicker(GTickerHandle);
#else
			FTicker::GetCoreTicker().RemoveTicker(GTickerHandle);
#endif

			GTickerHandle.Reset();
		}

		EndAsking();
	}

	void Tick() {
		if (!GStarted) return;

		/* Cheap and changes nothing, so answered whenever the editor is not parked in a wait, even
		 * with an import of its own going on between slices */
		if (GQueries.Num() > 0 && !FBlockingRequestScope::IsActive()) {
			AnswerQueries();
		}

		if (GRunning) return;

		/* Switched off while the editor was open. Whatever Mirror already handed over is let go, and
		 * Mirror gives up on it after a while. */
		if (CVarMirrorBridge.GetValueOnGameThread() == 0) {
			GReceived.Reset();

			return;
		}

		if (GReceived.Num() > 0) {
			if (!IsEditorFree()) return;

			const FMirrorBridgeJob Job = GReceived[0];
			GReceived.RemoveAt(0);

			GRunning = true;

			/* A commandlet has no editor loop for this to be put off onto, and is already on a call
			 * stack of its own */
			if (GHeadless) {
				RunJob(Job);
			} else {
				Cloud::RunWhenSafe([Job]() {
					RunJob(Job);
				});
			}

			return;
		}

		if (bAsking || FPlatformTime::Seconds() < GNextAsk) return;

		/* Left for another editor to take while this one couldn't start it anyway */
		if (!IsEditorFree()) return;

		Ask();
	}
}

void FMirrorBridge::Register() {
	MirrorBridgeImpl::Register();
}

void FMirrorBridge::Unregister() {
	MirrorBridgeImpl::Unregister();
}

void FMirrorBridge::Start(FRunner InRunner, const bool bHeadless) {
	MirrorBridgeImpl::GRunner = MoveTemp(InRunner);
	MirrorBridgeImpl::BeginAsking(bHeadless);
}

void FMirrorBridge::Stop() {
	MirrorBridgeImpl::EndAsking();
	MirrorBridgeImpl::GRunner = nullptr;
}

void FMirrorBridge::Tick(float) {
	MirrorBridgeImpl::Tick();
}

void FMirrorBridge::Pump() {
	if (!MirrorBridgeImpl::GRunning || !IsInGameThread()) return;

	MirrorBridgeImpl::SendLines(false);
}

bool FMirrorBridge::IsRunningJob() {
	return MirrorBridgeImpl::GRunning;
}

double FMirrorBridge::SecondsIdle() {
	return MirrorBridgeImpl::GRunning ? 0.0 : FPlatformTime::Seconds() - MirrorBridgeImpl::GIdleSince;
}
