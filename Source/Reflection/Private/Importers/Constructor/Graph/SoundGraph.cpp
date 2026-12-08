/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Constructor/Graph/SoundGraph.h"

#include "Misc/MessageDialog.h"
#include "Modules/Cloud/Cloud.h"
#include "Sound/SoundCue.h"
#include "Sound/SoundNodeMixer.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/App.h"
#include "Modules/ModuleManager.h"

#include "Engine/Log.h"
#include "Importers/Constructor/Graph/Utilities/SoundNodeLayoutUtilities.h"
#include "Importers/Constructor/ImportIssues.h"
#include "Modules/UI/StyleModule.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"

/* 4.25 and below build this module without the engine's shared PCH (see Reflection.Build.cs),
 * which is where the sound wave type used to come in from */
#if UE4_25_BELOW
#include "Sound/SoundWave.h"
#endif
#include "Engine/EngineUtilities.h"
#include "Utilities/JsonHelpers.h"

namespace {
	const TCHAR* SoundGroupsSection = TEXT("[/Script/Engine.SoundGroups]");

	/* -1 until the ini files have been read */
	int8 GSoundGroupsDeclared = -1;

	bool GWarnedAboutSoundGroups = false;

	/* BaseEngine.ini ships profiles, so what matters is whether the project declared its own */
	bool ProjectDeclaresSoundGroups() {
		TArray<FString> ConfigFiles;
		IFileManager::Get().FindFilesRecursive(ConfigFiles, *FPaths::ProjectConfigDir(), TEXT("*.ini"), true, false);

		for (const FString& ConfigFile : ConfigFiles) {
			FString Contents;

			if (FFileHelper::LoadFileToString(Contents, *ConfigFile) && Contents.Contains(SoundGroupsSection)) {
				return true;
			}
		}

		return false;
	}

	/* -2 until asked, then 1 when the source game declares its own profiles, 0 when it does not,
	 * -1 when its config could not be read */
	int8 GSourceSoundGroups = -2;

	/* Whether the source game's own config declares sound groups. A game that does not runs on
	 * the engine's defaults, which this project already has, so there is nothing to add. */
	int8 SourceDeclaresSoundGroups(const FString& SourcePath) {
		if (GSourceSoundGroups != -2) return GSourceSoundGroups;

		FString Root = SourcePath;
		Root.RemoveFromStart(TEXT("/"));
		{
			int32 Slash;
			if (Root.FindChar(TEXT('/'), Slash)) Root = Root.Left(Slash);
		}
		if (Root.IsEmpty() || Root == TEXT("Game")) Root = FApp::GetProjectName();

		bool bReadAny = false;
		for (const TCHAR* File : { TEXT("Config/DefaultEngine.ini"), TEXT("Config/Windows/WindowsEngine.ini") }) {
			TArray<uint8> Data;
			if (!Cloud::Export::GetBinaryBlocking(Root / File, TEXT("application/octet-stream"), Data)) continue;
			bReadAny = true;

			FString Contents;
			FFileHelper::BufferToString(Contents, Data.GetData(), Data.Num());
			if (Contents.Contains(SoundGroupsSection)) {
				GSourceSoundGroups = 1;
				return GSourceSoundGroups;
			}
		}

		GSourceSoundGroups = bReadAny ? 0 : -1;
		return GSourceSoundGroups;
	}

	/* Whether a node's class here takes fewer inputs than the game wired into it, which makes it a
	 * different class from the game's under the same name, and one a mixer stands in for */
	bool NeedsStandIn(const UClass* Class, const FUObjectExport* Export, int32& OutTakes, int32& OutWires) {
		if (Class == nullptr || !Class->IsChildOf(USoundNode::StaticClass()) || Export == nullptr) return false;
		if (!Export->JsonObject.IsValid() || !Export->JsonObject->HasField(TEXT("Properties"))) return false;

		/* Only a class the project brings. One the engine ships is the engine's own node and takes
		 * what it takes on purpose: a quality level node has as many inputs as the project has
		 * quality levels, and playing the ones past that together would be worse than leaving them. */
		const FName Module(*FPackageName::GetShortName(Class->GetOutermost()->GetName()));
		const FString ModuleFile = FModuleManager::Get().GetModuleFilename(Module);

		if (ModuleFile.IsEmpty() || PathIsUnderDirectory(FPaths::ConvertRelativePathToFull(ModuleFile), FPaths::ConvertRelativePathToFull(FPaths::EngineDir()))) {
			return false;
		}

		const TArray<TSharedPtr<FJsonValue>>* Listed = nullptr;
		const TSharedPtr<FJsonObject>& Properties = Export->GetProperties();

		if (!Properties.IsValid() || !Properties->TryGetArrayField(TEXT("ChildNodes"), Listed)) return false;

		OutTakes = const_cast<UClass*>(Class)->GetDefaultObject<USoundNode>()->GetMaxChildNodes();
		OutWires = Listed->Num();

		return OutWires > OutTakes;
	}

	/* "SoundNodeMixer'/Game/Path/Cue.Cue:SoundNodeMixer_0'" down to the export name the map is keyed by */
	FString ExtractNodeName(const FString& ObjectName) {
		const int32 ColonIndex = ObjectName.Find(TEXT(":"));
		const int32 QuoteIndex = ObjectName.Find(TEXT("'"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);

		return ObjectName.Mid(ColonIndex + 1, QuoteIndex - ColonIndex - 1);
	}
}

/* Sound groups are ini-only, with no page in Project Settings to notice them missing on */
void ISoundGraph::NotifySoundGroupsUnconfigured(const FString& SourcePath) {
	if (GSoundGroupsDeclared < 0) {
		GSoundGroupsDeclared = ProjectDeclaresSoundGroups() ? 1 : 0;
	}

	if (GSoundGroupsDeclared == 1) {
		return;
	}

	/* The game shipped without any of its own either, so both run on the same engine defaults */
	if (SourceDeclaresSoundGroups(SourcePath) == 0) {
		return;
	}

	/* Reported every run, since the report is per run */
	FImportIssues::ReportFor(
		TEXT("Project Settings"),
		FString(),
		FString(),
		EImportIssue::Setting,
		TEXT("No [/Script/Engine.SoundGroups] in this project's config"),
		TEXT("Imported audio uses the engine's sound group defaults until the profiles the source game ships with are added to Config/DefaultEngine.ini.")
	);

	if (GWarnedAboutSoundGroups) {
		return;
	}

	GWarnedAboutSoundGroups = true;

	UE_LOG(LogReflection, Warning, TEXT("This project has no %s section in its config, so imported audio falls back on the engine's sound group defaults. Add the profiles the source game uses to Config/DefaultEngine.ini."), SoundGroupsSection);

	/* Not the capped path: said once, and a folder import is when the cap is full */
	AppendNotificationWithHandler(
		FText::FromString("Sound Groups Not Configured"),
		FText::FromString("No [/Script/Engine.SoundGroups] in this project's config, so imported audio uses the engine defaults."),
		10.0f,
		FReflectionStyle::Get().GetBrush("Toolbar.Icon"),
		SNotificationItem::CS_None,
		false,
		420.0f
	);
}

void ISoundGraph::ConstructNodes(USoundCue* SoundCue, TMap<FString, USoundNode*>& OutNodes) {
	/* Everything the graph is wired through: the cue's first node and every node's inputs. A node
	 * whose class this engine hasn't got is still known for one this way, and is reported missing
	 * rather than passed over as something else the package holds. */
	TSet<FString> Wired;

	auto AddWired = [&Wired](const TSharedPtr<FJsonValue>& Value) {
		const TSharedPtr<FJsonObject> Reference = Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;

		{
			FString Named;
			if (Reference.IsValid() && Reference->TryGetStringField(TEXT("ObjectName"), Named)) {
				Wired.Add(ExtractNodeName(Named));
			}
		}
	};

	if (AssetExport != nullptr && AssetExport->JsonObject.IsValid() && AssetExport->JsonObject->HasField(TEXT("Properties"))) {
		{
			const TSharedPtr<FJsonObject>& AssetProperties = AssetExport->GetProperties();
			if (AssetProperties.IsValid()) {
				AddWired(AssetProperties->TryGetField(TEXT("FirstNode")));
			}
		}
	}

	for (const FUObjectExport* Export : GetContainer()->Exports) {
		if (!Export->JsonObject.IsValid() || !Export->JsonObject->HasField(TEXT("Properties"))) continue;

		const TSharedPtr<FJsonObject>& Properties = Export->GetProperties();
		const TArray<TSharedPtr<FJsonValue>>* Children = nullptr;

		if (Properties.IsValid() && Properties->TryGetArrayField(TEXT("ChildNodes"), Children)) {
			for (const TSharedPtr<FJsonValue>& Child : *Children) {
				AddWired(Child);
			}
		}
	}

	for (const FUObjectExport* Export : GetContainer()->Exports) {
		FString Name = Export->GetName().ToString();
		FString Type = Export->GetType().ToString();

		/* A node by what its class is rather than by what it is called. A game's own nodes are
		 * named for the game (FortSoundNodeLicensedContentSwitcher), and asked for by an engine
		 * prefix they were left out: an emote's music cue starts on one, so the cue came out with
		 * nothing on its root and played silence. Where the class isn't here, by being wired in. */
		const UClass* Class = FindClassByType(Type);
		const bool bNode = Class != nullptr ? Class->IsChildOf(USoundNode::StaticClass()) : Wired.Contains(Name);

		if (bNode) {
			/* A class here that can't take the inputs the game wires into it is not the class the
			 * game had: it has the name and none of what the node did with them. A switcher the cook
			 * kept with three inputs, the content on the second and third, came back as a node that
			 * takes one and plays only that, which is the empty first. Dropping the rest leaves the
			 * cue silent, so a mixer of everything it was wired to stands in, and whatever the game
			 * could have played through it still plays. */
			{
				int32 Takes = 0, Wires = 0;
				if (NeedsStandIn(Class, Export, Takes, Wires)) {
					FImportIssues::Report(
						EImportIssue::Data,
						FString::Printf(TEXT("%s takes %d input(s) here, and the game wired %d into it"), *Type, Takes, Wires),
						FString::Printf(TEXT("\"%s\" became a mixer of what it was wired to, so the cue still plays what went through it, without whatever choosing %s did in the game."), *Name, *Type)
					);

					Type = USoundNodeMixer::StaticClass()->GetName();
				}
			}

			USoundNode* SoundCueNode = CreateEmptyNode(FName(*Name), FName(*Type), SoundCue);

			/* Left out rather than stored as a null, which everything downstream would trip on */
			if (SoundCueNode == nullptr) {
				continue;
			}

			OutNodes.Add(Name, SoundCueNode);
		}
	}
}

USoundNode* ISoundGraph::CreateEmptyNode(const FName Name, const FName Type, USoundCue* SoundCue) {
	const UClass* Class = FindClassByType(Type.ToString());

	/* NewObject asserts on a null class, and AllNodes crashes on one that isn't a sound node */
	if (Class == nullptr || !Class->IsChildOf(USoundNode::StaticClass())) {
		UE_LOG(LogReflection, Warning, TEXT("Skipping sound node \"%s\", \"%s\" is not a node type this engine has"), *Name.ToString(), *Type.ToString());

		FImportIssues::Report(
			EImportIssue::MissingClass,
			TEXT("Missing sound node ") + Type.ToString(),
			TEXT("This engine build has no class for it, so the node was left out of the cue.")
		);

		return nullptr;
	}

	/* Set flag to be transactional so it registers with undo system */
	USoundNode* SoundNode = NewObject<USoundNode>(SoundCue, ToNewObjectClass(Class), Name, RF_Transactional);
	SoundCue->AllNodes.Add(SoundNode);
	SoundCue->SetupSoundNode(SoundNode, false);

	return SoundNode;
}

void ISoundGraph::SetupNodes(const USoundCue* SoundCueAsset, TMap<FString, USoundNode*> SoundCueNodes) {
	NotifySoundGroupsUnconfigured();

	/* The graph is built on the cue's first node, so no nodes means nothing to wire together */
	if (SoundCueAsset == nullptr || SoundCueAsset->SoundCueGraph == nullptr) {
		return;
	}

	const TSharedPtr<FJsonObject> AssetProperties = AssetExport->GetProperties();

	/* If Node is connected to Root Node */
	if (AssetProperties.IsValid() && AssetProperties->HasField(TEXT("FirstNode"))) {
		const TSharedPtr<FJsonObject> FirstNodeProp = AssetProperties->TryGetField(TEXT("FirstNode"))->AsObject();

		if (FirstNodeProp.IsValid() && FirstNodeProp->HasTypedField<EJson::String>(TEXT("ObjectName"))) {
			const FString ChildNodeName = ExtractNodeName(FirstNodeProp->GetStringField(TEXT("ObjectName")));

			USoundNode** FirstNode = SoundCueNodes.Find(ChildNodeName);

			/* The root node comes with the graph, so an empty graph has nothing to hang the cue off */
			UEdGraphNode* RootNode =SoundCueAsset->SoundCueGraph->Nodes.IsValidIndex(0) ? SoundCueAsset->SoundCueGraph->Nodes[0] : nullptr;

			/* Connect Node to Root Node */
			if (FirstNode && *FirstNode && RootNode) {
				ConnectEdGraphNode((*FirstNode)->GetGraphNode(), RootNode, 0);
			}
		}
	}

	/* Connections done here */
	for (FUObjectExport* Export : GetContainer()->Exports) {
		/* Make sure it has Properties and it's one of the nodes built above */
		if (!Export->JsonObject->HasField(TEXT("Properties")) || !SoundCueNodes.Contains(Export->GetName().ToString())) {
			continue;
		}

		TSharedPtr<FJsonObject> NodeProperties = Export->GetProperties();

		USoundNode** CurrentNode = SoundCueNodes.Find(Export->GetName().ToString());

		/* Nodes the construction pass skipped never made it into the map */
		if (CurrentNode == nullptr || *CurrentNode == nullptr) {
			continue;
		}

		USoundNode* Node = *CurrentNode;

		/* Filter only node with ChildNodes and handle the pins */
		if (NodeProperties->HasField(TEXT("ChildNodes"))) {
			TArray<TSharedPtr<FJsonValue>> CurrentNodeChildNodes = NodeProperties->TryGetField(TEXT("ChildNodes"))->AsArray();

			/* A mixer standing in for a node that couldn't take its inputs plays each of them once.
			 * An input the game wired to two pins, to be picked either way, is one sound and not two
			 * on top of each other, and an empty pin is nothing to mix. */
			{
				int32 Takes = 0, Wires = 0;
				if (NeedsStandIn(FindClassByType(Export->GetType().ToString()), Export, Takes, Wires)) {
					TArray<TSharedPtr<FJsonValue>> Distinct;
					TSet<FString> Seen;

					for (const TSharedPtr<FJsonValue>& Value : CurrentNodeChildNodes) {
						const TSharedPtr<FJsonObject> Child = Value.IsValid() && Value->Type == EJson::Object ? Value->AsObject() : nullptr;

						FString Named;
						if (!Child.IsValid() || !Child->TryGetStringField(TEXT("ObjectName"), Named)) continue;

						bool bAlready = false;
						Seen.Add(Named, &bAlready);

						if (!bAlready) Distinct.Add(Value);
					}

					CurrentNodeChildNodes = MoveTemp(Distinct);
				}
			}

			/* Save an index of the current connection */
			int32 ConnectionIndex = 0;

			for (const TSharedPtr<FJsonValue>& CurrentNodeValue : CurrentNodeChildNodes) {
				/* An entry that names nothing is an empty input, and still holds its pin */
				const TSharedPtr<FJsonObject> CurrentNodeChildNode =CurrentNodeValue.IsValid() ? CurrentNodeValue->AsObject() : nullptr;

				/* Insert a child node if it doesn't exist */
				if (!Node->ChildNodes.IsValidIndex(ConnectionIndex)) {
					/* InsertChildNode asserts past the end and won't grow a node that is full */
					if (ConnectionIndex > Node->ChildNodes.Num() || Node->ChildNodes.Num() >= Node->GetMaxChildNodes()) {
						UE_LOG(LogReflection, Warning, TEXT("\"%s\" node \"%s\" (%s) lists %d child nodes, the class takes %d - the rest were left unconnected"),
							*GetAssetName(), *Export->GetName().ToString(), *Export->GetType().ToString(), CurrentNodeChildNodes.Num(), Node->GetMaxChildNodes());

						FImportIssues::Report(
							EImportIssue::Data,
							FString::Printf(TEXT("%s lists more child nodes than %s takes"), *Export->GetName().ToString(), *Export->GetType().ToString()),
							FString::Printf(TEXT("%d listed, %d connected - the rest were left off."), CurrentNodeChildNodes.Num(), Node->GetMaxChildNodes())
						);

						break;
					}

					Node->InsertChildNode(ConnectionIndex);
				}

				if (CurrentNodeChildNode.IsValid() && CurrentNodeChildNode->HasTypedField<EJson::String>(TEXT("ObjectName"))) {
					const FString CurrentChildNodeName = ExtractNodeName(CurrentNodeChildNode->GetStringField(TEXT("ObjectName")));

					USoundNode** CurrentChildNode = SoundCueNodes.Find(CurrentChildNodeName);
					const int CurrentPin = ConnectionIndex + 1;

					/* Connect it */
					if (CurrentChildNode && *CurrentChildNode) {
						ConnectSoundNode(*CurrentChildNode, Node, CurrentPin);
					}
				}

				ConnectionIndex++;
			}
		}

		/* Deserialize Node Properties */
		GetObjectSerializer()->DeserializeObjectProperties(RemovePropertiesShared(NodeProperties, TArray<FString> {
			"ChildNodes",
			"SoundWaveAssetPtr"
		}), *CurrentNode);

		/* Import Sound Wave */
		if (Cast<USoundNodeWavePlayer>(Node) != nullptr) {
			const auto WavePlayerNode = Cast<USoundNodeWavePlayer>(Node);

			if (NodeProperties->HasField(TEXT("SoundWaveAssetPtr"))) {
				FString AssetPtr;

				/* Two shapes for the same thing: the path on its own, or an object carrying it */
				if (NodeProperties->HasTypedField<EJson::String>(TEXT("SoundWaveAssetPtr"))) {
					AssetPtr = NodeProperties->GetStringField(TEXT("SoundWaveAssetPtr"));
				} else {
					const TSharedPtr<FJsonObject> AssetPtrObject = NodeProperties->TryGetField(TEXT("SoundWaveAssetPtr"))->AsObject();

					if (AssetPtrObject.IsValid()) {
						AssetPtrObject->TryGetStringField(TEXT("AssetPathName"), AssetPtr);

						FString SubPath;
						int32 Slash;
						if (AssetPtrObject->TryGetStringField(TEXT("SubPathString"), SubPath) && !SubPath.IsEmpty()
							&& AssetPtr.FindLastChar(TEXT('/'), Slash) && !AssetPtr.Mid(Slash).Contains(TEXT("."))
							&& !SubPath.Contains(TEXT(".")) && !SubPath.Contains(TEXT(":"))) {
							AssetPtr += TEXT(".") + SubPath;
						}
					}
				}

				if (AssetPtr.IsEmpty()) {
					continue;
				}

				if (!AssetPtr.Contains(TEXT("."))) {
					AssetPtr += TEXT(".") + FPackageName::GetShortName(AssetPtr);
				}

				/* Looked for where it is here, which a redirect may have moved it from */
				TObjectPtr<USoundWave> SoundWave = LoadObjectByPath<USoundWave>(FRRedirects::RedirectReference(AssetPtr));

				/* Asked for the way every other reference is, so a wave under a cue comes through
				 * the wave importer and lands with its settings on it like one reflected on its own */
				if (SoundWave == nullptr) {
					FString WavePath;
					FString WaveName; {
						AssetPtr.Split(".", &WavePath, &WaveName);
					}

					SoundWave = DownloadWrapper<USoundWave>(SoundWave, TEXT("SoundWave"), WaveName, WavePath);
				}

				if (SoundWave != nullptr) {
					WavePlayerNode->SetSoundWave(SoundWave);
				} else if (const FSoftObjectProperty* AssetPtrProperty = FindFProperty<FSoftObjectProperty>(USoundNodeWavePlayer::StaticClass(), TEXT("SoundWaveAssetPtr"))) {
					AssetPtrProperty->SetPropertyValue_InContainer(WavePlayerNode, FSoftObjectPtr(FSoftObjectPath(FRRedirects::RedirectReference(AssetPtr))));
				}
			}
		}
	}

	/* Every wire is in by now, which is what the layout reads */
	OrganizeNodes(SoundCueAsset);
}

void ISoundGraph::OrganizeNodes(const USoundCue* SoundCueAsset) {
	if (SoundCueAsset != nullptr) {
		OrganizeSoundCueGraph(SoundCueAsset->SoundCueGraph);
	}
}

void ISoundGraph::ConnectEdGraphNode(UEdGraphNode* NodeToConnect, UEdGraphNode* NodeToConnectTo, const int Pin = 1) {
	if (NodeToConnect == nullptr || NodeToConnectTo == nullptr) {
		return;
	}

	/* Pins are built by the audio editor, so a node it never reached has none */
	if (!NodeToConnect->Pins.IsValidIndex(0) || !NodeToConnectTo->Pins.IsValidIndex(Pin)) {
		return;
	}

	NodeToConnect->Pins[0]->MakeLinkTo(NodeToConnectTo->Pins[Pin]);
}

void ISoundGraph::ConnectSoundNode(const USoundNode* NodeToConnect, const USoundNode* NodeToConnectTo, const int Pin = 1) {
	if (NodeToConnect == nullptr || NodeToConnectTo == nullptr) {
		return;
	}

	ConnectEdGraphNode(NodeToConnect->GetGraphNode(), NodeToConnectTo->GetGraphNode(), Pin);
}