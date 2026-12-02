/* Copyright Reflection Contributors 2024-2026 */

#pragma once

#include "Importers/Types/Blueprint/AnimationBlueprintImporter.h"
#include "Engine/Compatibility.h" /* IsEmptyOf, for containers that predate IsEmpty */
#include "Importers/Types/Blueprint/BlueprintImporter.h"
#include "AnimationBlueprintUtilities.h"
#include "AnimationStateGraph.h"
#include "AnimationStateMachineGraph.h"
#include "AnimationStateMachineSchema.h"
#include "AnimationTransitionGraph.h"
#include "AnimGraphNode_TransitionResult.h"
#include "AnimStateConduitNode.h"
#include "AnimStateEntryNode.h"
#include "AnimStateNode.h"
#include "AnimStateTransitionNode.h"
#include "EdGraphUtilities.h"
#include "Animation/AnimNode_TransitionResult.h"
#include "Serializers/ObjectSerializer.h"
#include "Importers/Types/Blueprint/GraphLayout.h"

inline void AutoLayoutStateMachineGraph(UAnimationStateMachineGraph* StateMachineGraph)  {
    if (!StateMachineGraph) { 
        return; 
    }

    UAnimStateNodeBase* InitialState = nullptr; {
        if (StateMachineGraph->EntryNode) {
            const UEdGraphPin* EntryPin = StateMachineGraph->EntryNode->FindPin(TEXT("Entry"));
        	
            if (EntryPin && EntryPin->LinkedTo.Num() > 0) { 
                InitialState = Cast<UAnimStateNodeBase>(EntryPin->LinkedTo[0]->GetOwningNode()); 
            }
        }
    }
    
    if (!InitialState) {
        return;
    }
    
    TMap<UAnimStateNodeBase*, int32> StateLevels;
    TQueue<UAnimStateNodeBase*> NodesToProcess;
    
    StateLevels.Add(InitialState, 0);
    NodesToProcess.Enqueue(InitialState);
    
    TMap<UAnimStateNodeBase*, TArray<UAnimStateNodeBase*>> OutgoingTransitions;
	
    for (UEdGraphNode* Node : StateMachineGraph->Nodes) {
        const UAnimStateTransitionNode* TransitionNode = Cast<UAnimStateTransitionNode>(Node);
        if (!TransitionNode) { 
            continue; 
        }
        
        const UEdGraphPin* InPin = TransitionNode->GetInputPin();
        const UEdGraphPin* OutPin = TransitionNode->GetOutputPin();
    	
        if (InPin && OutPin && InPin->LinkedTo.Num() > 0 && OutPin->LinkedTo.Num() > 0) {
            UAnimStateNodeBase* FromState = Cast<UAnimStateNodeBase>(InPin->LinkedTo[0]->GetOwningNode());
            UAnimStateNodeBase* ToState = Cast<UAnimStateNodeBase>(OutPin->LinkedTo[0]->GetOwningNode());
        	
            if (FromState && ToState) { 
                OutgoingTransitions.FindOrAdd(FromState).AddUnique(ToState); 
            }
        }
    }
    
    while (!IsEmptyOf(NodesToProcess)) {
        UAnimStateNodeBase* Current;
        NodesToProcess.Dequeue(Current);
    	
        const int32 CurrentLevel = StateLevels.FindChecked(Current);
    	
        if (OutgoingTransitions.Contains(Current)) {
            for (UAnimStateNodeBase* NextState : OutgoingTransitions[Current]) {
                const int32 NextLevel = CurrentLevel + 1;
            	
                if (!StateLevels.Contains(NextState) || NextLevel < StateLevels[NextState]) {
                    StateLevels.Add(NextState, NextLevel);
                    NodesToProcess.Enqueue(NextState);
                }
            }
        }
    }
    
    /* A state nothing reaches from the entry still has to go somewhere. Each one starts a level count
     * of its own from wherever is left, so it and whatever it leads to are laid out the same way, in a
     * band of their own under the rest rather than piled on the origin. */
    TArray<TArray<UAnimStateNodeBase*>> Bands;
    {
        TArray<UAnimStateNodeBase*> Reached;
        for (const TPair<UAnimStateNodeBase*, int32>& Pair : StateLevels) Reached.Add(Pair.Key);
        Bands.Add(Reached);

        for (UEdGraphNode* Node : StateMachineGraph->Nodes) {
            UAnimStateNodeBase* Lost = Cast<UAnimStateNodeBase>(Node);
            if (!Lost || Lost->IsA<UAnimStateTransitionNode>() || StateLevels.Contains(Lost)) continue;

            TArray<UAnimStateNodeBase*> Band;
            StateLevels.Add(Lost, 0);
            NodesToProcess.Enqueue(Lost);
            Band.Add(Lost);

            while (!IsEmptyOf(NodesToProcess)) {
                UAnimStateNodeBase* Current;
                NodesToProcess.Dequeue(Current);

                if (const TArray<UAnimStateNodeBase*>* Next = OutgoingTransitions.Find(Current)) {
                    for (UAnimStateNodeBase* NextState : *Next) {
                        if (StateLevels.Contains(NextState)) continue;

                        StateLevels.Add(NextState, StateLevels.FindChecked(Current) + 1);
                        NodesToProcess.Enqueue(NextState);
                        Band.Add(NextState);
                    }
                }
            }

            Bands.Add(Band);
        }
    }

    /* Where each state comes from, for ordering a column by what leads into it */
    TMap<UAnimStateNodeBase*, TArray<UAnimStateNodeBase*>> IncomingTransitions;
    for (const TPair<UAnimStateNodeBase*, TArray<UAnimStateNodeBase*>>& Pair : OutgoingTransitions) {
        for (UAnimStateNodeBase* To : Pair.Value) IncomingTransitions.FindOrAdd(To).AddUnique(Pair.Key);
    }

    /* Room between columns for the transition icons and the arrows round them, and between states */
    constexpr double ColumnGap = 180.0;
    constexpr double RowGap = 70.0;
    constexpr double BandGap = 240.0;

    double BandTop = 0.0;

    for (const TArray<UAnimStateNodeBase*>& Band : Bands) {
        if (Band.Num() == 0) continue;

        TMap<int32, TArray<UAnimStateNodeBase*>> StatesByLevel;
        int32 Deepest = 0;

        for (UAnimStateNodeBase* State : Band) {
            const int32 Level = StateLevels.FindChecked(State);
            StatesByLevel.FindOrAdd(Level).Add(State);
            Deepest = FMath::Max(Deepest, Level);
        }

        /* Each column in the order of what leads into it from the column before, so the transitions
         * between them cross as little as they can. Two sweeps settle most of it. */
        TMap<UAnimStateNodeBase*, double> Rank;
        for (const TPair<int32, TArray<UAnimStateNodeBase*>>& Pair : StatesByLevel) {
            for (int32 Index = 0; Index < Pair.Value.Num(); ++Index) Rank.Add(Pair.Value[Index], Index);
        }

        for (int32 Sweep = 0; Sweep < 2; ++Sweep) {
            for (int32 Level = 1; Level <= Deepest; ++Level) {
                TArray<UAnimStateNodeBase*>* Column = StatesByLevel.Find(Level);
                if (!Column) continue;

                TMap<UAnimStateNodeBase*, double> Wants;
                for (UAnimStateNodeBase* State : *Column) {
                    double Sum = 0.0;
                    int32 Count = 0;

                    if (const TArray<UAnimStateNodeBase*>* From = IncomingTransitions.Find(State)) {
                        for (UAnimStateNodeBase* One : *From) {
                            const int32* OneLevel = StateLevels.Find(One);
                            if (OneLevel && *OneLevel < Level && Rank.Contains(One)) {
                                Sum += Rank[One];
                                Count++;
                            }
                        }
                    }

                    Wants.Add(State, Count > 0 ? Sum / Count : Rank[State]);
                }

                Column->StableSort([&Wants](const UAnimStateNodeBase& A, const UAnimStateNodeBase& B) {
                    return Wants[&A] < Wants[&B];
                });

                for (int32 Index = 0; Index < Column->Num(); ++Index) Rank.Add((*Column)[Index], Index);
            }
        }

        /* Measured, since a state is as wide as its name and the widest one decides the column */
        TMap<UAnimStateNodeBase*, FVector2D> Sizes;
        for (UAnimStateNodeBase* State : Band) Sizes.Add(State, MeasureGraphNode(State).Size);

        TArray<double> ColumnHeight;
        ColumnHeight.SetNumZeroed(Deepest + 1);
        double Tallest = 0.0;

        for (const TPair<int32, TArray<UAnimStateNodeBase*>>& Pair : StatesByLevel) {
            double Height = 0.0;
            for (UAnimStateNodeBase* State : Pair.Value) Height += Sizes[State].Y + RowGap;

            ColumnHeight[Pair.Key] = FMath::Max(0.0, Height - RowGap);
            Tallest = FMath::Max(Tallest, ColumnHeight[Pair.Key]);
        }

        double Left = 0.0;

        for (int32 Level = 0; Level <= Deepest; ++Level) {
            const TArray<UAnimStateNodeBase*>* Column = StatesByLevel.Find(Level);
            if (!Column) continue;

            double Widest = 0.0;
            for (UAnimStateNodeBase* State : *Column) Widest = FMath::Max<double>(Widest, Sizes[State].X);

            /* Centred on the band's tallest column, so a column of one sits level with the middle */
            double Top = BandTop + (Tallest - ColumnHeight[Level]) * 0.5;

            for (UAnimStateNodeBase* State : *Column) {
                const FVector2D& Size = Sizes[State];

                State->NodePosX = FMath::RoundToInt(Left + (Widest - Size.X) * 0.5);
                State->NodePosY = FMath::RoundToInt(Top);

                Top += Size.Y + RowGap;
            }

            Left += Widest + ColumnGap;
        }

        BandTop += Tallest + BandGap;
    }

    for (UEdGraphNode* Node : StateMachineGraph->Nodes) {
        UAnimStateTransitionNode* TransitionNode = Cast<UAnimStateTransitionNode>(Node);
        if (!TransitionNode) { 
            continue; 
        }
        
        const UEdGraphPin* InputPin = TransitionNode->GetInputPin();
        const UEdGraphPin* OutputPin = TransitionNode->GetOutputPin();
    	
        if (InputPin && OutputPin && InputPin->LinkedTo.Num() > 0 && OutputPin->LinkedTo.Num() > 0) {
            UAnimStateNodeBase* FromState = Cast<UAnimStateNodeBase>(InputPin->LinkedTo[0]->GetOwningNode());
            UAnimStateNodeBase* ToState = Cast<UAnimStateNodeBase>(OutputPin->LinkedTo[0]->GetOwningNode());
        	
            if (FromState && ToState) {
                TransitionNode->NodePosX = (FromState->NodePosX + ToState->NodePosX) * 0.5f;
                TransitionNode->NodePosY = (FromState->NodePosY + ToState->NodePosY) * 0.5f;
            }
        }
    }
    
    /* And the way in, above the state it leads to.
     *
     * Nothing ever placed it, so it stayed where a node starts, which is where the first state is
     * laid out as well: the entry sat under the state it points at, and every state machine came
     * back looking like that however tidy the rest of it was. */
    if (StateMachineGraph->EntryNode) {
        StateMachineGraph->EntryNode->NodePosX = InitialState->NodePosX;
        StateMachineGraph->EntryNode->NodePosY = InitialState->NodePosY - 120;
    }

    StateMachineGraph->NotifyGraphChanged();
}

inline void CreateStateMachineGraph(
	UAnimationStateMachineGraph* StateMachineGraph,
	const TSharedPtr<FJsonObject>& StateMachineJsonObject,
	UObjectSerializer* ObjectSerializer,
	FUObjectExportContainer* RootContainer,
	TArray<FString> ReversedNodesKeys,
	IAnimationBlueprintImporter* Importer,
	UAnimBlueprint* AnimBlueprint
) {
	if (!StateMachineGraph || !StateMachineJsonObject.IsValid()) {
		return;
	}

	const UAnimationStateMachineSchema* Schema = Cast<UAnimationStateMachineSchema>(StateMachineGraph->GetSchema());
	StateMachineGraph->Modify();

	/* Creating States ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
	const TArray<TSharedPtr<FJsonValue>>& States = StateMachineJsonObject->GetArrayField(TEXT("States"));
	
	/* Store state nodes in a container */
	FUObjectExportContainer Container;
    
	/* Create each state */
	for (int32 i = 0; i < States.Num(); ++i) {
		const TSharedPtr<FJsonObject> StateObject = States[i]->AsObject();
		const FString StateName = StateObject->GetStringField(TEXT("StateName"));
		
		const bool bAlwaysResetOnEntry = StateObject->GetBoolField(TEXT("bAlwaysResetOnEntry"));

		const bool bIsAConduit = StateObject->GetBoolField(TEXT("bIsAConduit"));
		const int EntryRuleNodeIndex = StateObject->GetIntegerField(TEXT("EntryRuleNodeIndex"));

		UAnimStateNodeBase* Node;
		UEdGraph* BoundGraph = nullptr;

		if (bIsAConduit) {
			UAnimStateConduitNode* ConduitNode = FEdGraphSchemaAction_NewStateNode::SpawnNodeFromTemplate<UAnimStateConduitNode>(
				StateMachineGraph,
				NewObject<UAnimStateConduitNode>(StateMachineGraph, UAnimStateConduitNode::StaticClass(), *StateName, RF_Transactional)
			);

			BoundGraph = ConduitNode->BoundGraph;
					        
			if (!BoundGraph) {
				BoundGraph = NewObject<UAnimationTransitionGraph>(ConduitNode, UAnimationTransitionGraph::StaticClass(), *StateName, RF_Transactional);
				ConduitNode->BoundGraph = BoundGraph;
			}

			Node = ConduitNode;

			if (EntryRuleNodeIndex != -1 && ReversedNodesKeys.IsValidIndex(EntryRuleNodeIndex)) {
				FString DelegateExportName = ReversedNodesKeys[EntryRuleNodeIndex];

				UAnimationTransitionGraph* TransGraph = CastChecked<UAnimationTransitionGraph>(BoundGraph);

				if (UAnimGraphNode_TransitionResult* ResultNode = TransGraph->GetResultNode()) {
					UEdGraphPin* Decides = ResultNode->FindPin(TEXT("bCanEnterTransition"), EGPD_Input);

					/* What says the conduit is worth passing through.
					 *
					 * A conduit is a state nothing rests in: it is entered only to be left again,
					 * and whether it can be entered at all is a rule of its own the same thing a
					 * transition has, named by the state that holds it rather than by a transition.
					 *
					 * Nothing read it, so every conduit came back with the rule it starts life with,
					 * which is false, and the compiler says as much: the conduit will never be
					 * taken. Most of them are a plain yes, and a yes is a value on the node rather
					 * than anything drawn, which is why there was nothing to notice missing. */
					{
						const FUObjectExport* Rule = RootContainer->Find(DelegateExportName);
						if (Rule != nullptr && Rule->IsJsonValid()) {
							{
								bool bEnters;
								if (Rule->JsonObject->TryGetBoolField(TEXT("bCanEnterTransition"), bEnters)) {
									ResultNode->Node.bCanEnterTransition = bEnters;

									if (Decides != nullptr) {
										Decides->DefaultValue = bEnters ? TEXT("true") : TEXT("false");
									}
								}
							}
						}
					}

					/* And where a rule that is more than a value is laid out, the same as a
					 * transition's: worked out in the ubergraph, or handed over from a variable. */
					if (Decides != nullptr) {
						Importer->Answers(DelegateExportName, TEXT("bCanEnterTransition"), Decides);
					}

					Importer->ApplyBindings(DelegateExportName, ResultNode);
				}
			}
		} else {
			UAnimStateNode* StateNode = FEdGraphSchemaAction_NewStateNode::SpawnNodeFromTemplate<UAnimStateNode>(
				StateMachineGraph,
				NewObject<UAnimStateNode>(StateMachineGraph, UAnimStateNode::StaticClass(), *StateName, RF_Transactional)
			);
			
			BoundGraph = StateNode->BoundGraph;
		    
			if (!BoundGraph) {
				BoundGraph = NewObject<UAnimationStateGraph>(StateNode, UAnimationStateGraph::StaticClass(), *StateName, RF_Transactional);
				StateNode->BoundGraph = BoundGraph;
			}

			StateNode->bAlwaysResetOnEntry = bAlwaysResetOnEntry;

			Node = StateNode;
		}

		FEdGraphUtilities::RenameGraphToNameOrCloseToName(BoundGraph, *StateName);

		Container.Exports.Add(
			new FUObjectExport(
				FName(*StateName),
				NAME_None,
				NAME_None,
				StateObject,
				Node,
				nullptr
			)
		);
	}

	/* Creating Transitions ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
	const TArray<TSharedPtr<FJsonValue>>& Transitions = StateMachineJsonObject->GetArrayField(TEXT("Transitions"));

	/* Each transition made, by the index the machine knows it by, for putting them in order after */
	TMap<int32, UAnimStateTransitionNode*> Made;

	for (int32 TransitionIndex = 0; TransitionIndex < Transitions.Num(); ++TransitionIndex) {
	    const TSharedPtr<FJsonObject>& TransitionObject = Transitions[TransitionIndex]->AsObject();

		/* Get State Nodes from Container */
	    const int32 PreviousStateIndex = TransitionObject->GetIntegerField(TEXT("PreviousState"));
	    const int32 NextStateIndex = TransitionObject->GetIntegerField(TEXT("NextState"));

		FUObjectExport* PreviousStateExport = Container.Exports[PreviousStateIndex];
		FUObjectExport* NextStateExport = Container.Exports[NextStateIndex];
		if (!PreviousStateExport->Object || !NextStateExport->Object) continue;

		TSharedPtr<FJsonObject> PreviousStateObject = PreviousStateExport->JsonObject;
		
		UAnimStateNodeBase* const FromNode = Cast<UAnimStateNodeBase>(PreviousStateExport->Object);
		UAnimStateNodeBase* const ToNode = Cast<UAnimStateNodeBase>(NextStateExport->Object);

		/* State Nodes must exist */
		if (!FromNode || !ToNode) continue;

        UAnimStateTransitionNode* const TransitionNode = NewObject<UAnimStateTransitionNode>(StateMachineGraph);
        TransitionNode->SetFlags(RF_Transactional);
        TransitionNode->CreateNewGuid();
		
		/* Automatically creates the Transition Graph */
        TransitionNode->PostPlacedNewNode();

		/* Create default pins and add to state machine */
        TransitionNode->AllocateDefaultPins();
        StateMachineGraph->Nodes.Add(TransitionNode);

		Made.Add(TransitionIndex, TransitionNode);

		/* Find the Transition Graph from the transition node */
        UAnimationTransitionGraph* AnimationTransitionGraph = Cast<UAnimationTransitionGraph>(TransitionNode->BoundGraph);
        if (!AnimationTransitionGraph || !AnimationTransitionGraph->MyResultNode) {
            continue;
        }

		UAnimGraphNode_TransitionResult* TransitionResult = AnimationTransitionGraph->MyResultNode;
        FAnimNode_TransitionResult& ResultStruct = TransitionResult->Node;

		/* Set TransitionNode data */
		TSharedPtr<FJsonObject> TransitionStateObject;

		if (PreviousStateObject->HasField(TEXT("Transitions"))) {
			const TArray<TSharedPtr<FJsonValue>> StateTransitions = PreviousStateObject->GetArrayField(TEXT("Transitions"));

			for (const TSharedPtr<FJsonValue>& StateTransValue : StateTransitions) {
				const TSharedPtr<FJsonObject> StateTransitionObject = StateTransValue->AsObject();
				
				if (StateTransitionObject.IsValid()) {
					const int32 StateTransitionIndex = StateTransitionObject->GetIntegerField(TEXT("TransitionIndex"));
                	
					if (TransitionIndex == StateTransitionIndex) {
						TransitionStateObject = StateTransitionObject;
						break;
					}
				}
			}
		}

		TransitionNode->bAutomaticRuleBasedOnSequencePlayerInState = TransitionStateObject->GetBoolField(TEXT("bAutomaticRemainingTimeRule"));
		/* Said the way the editor's node says it.
		 *
		 * The class keeps a transition baked: its notifies as places in the class's list of them and its
		 * curve under the baked name. The node holds the notify itself, and calls the curve by the name
		 * the editor gives it. Which states it runs between was read above, and is what the machine was
		 * wired from. Read as they stand, none of these land, and a transition that fired a notify
		 * comes back silent. */
		{
			const TSharedPtr<FJsonObject> Said = MakeShared<FJsonObject>(*TransitionObject);

			const TArray<TSharedPtr<FJsonValue>>* Notifies = nullptr;
			Importer->GetAssetData()->TryGetArrayField(TEXT("AnimNotifies"), Notifies);

			for (const TPair<const TCHAR*, const TCHAR*>& Baked : {
				TPair<const TCHAR*, const TCHAR*>(TEXT("StartNotify"), TEXT("TransitionStart")),
				TPair<const TCHAR*, const TCHAR*>(TEXT("EndNotify"), TEXT("TransitionEnd")),
				TPair<const TCHAR*, const TCHAR*>(TEXT("InterruptNotify"), TEXT("TransitionInterrupt"))
			}) {
				int32 Index = INDEX_NONE;
				if (Said->TryGetNumberField(Baked.Key, Index) && Notifies != nullptr && Notifies->IsValidIndex(Index)) {
					const TSharedPtr<FJsonObject> Notify = (*Notifies)[Index]->AsObject();
					if (Notify.IsValid()) Said->SetObjectField(Baked.Value, Notify);
				}
				Said->RemoveField(Baked.Key);
			}

			{
				const TSharedPtr<FJsonValue> Curve = Said->TryGetField(TEXT("CustomCurve"));
				if (Curve.IsValid()) Said->SetField(TEXT("CustomBlendCurve"), Curve);
				Said->RemoveField(TEXT("CustomCurve"));
			}

			for (const TCHAR* Wired : { TEXT("PreviousState"), TEXT("NextState"), TEXT("StateName") }) {
				Said->RemoveField(Wired);
			}

			ObjectSerializer->DeserializeObjectProperties(Said, TransitionNode);
		}

		/* CanTakeDelegateIndex is the index in nodes where the transition result node is */
		const int CanTakeDelegateIndex = TransitionStateObject->GetIntegerField(TEXT("CanTakeDelegateIndex"));
		
		/* Read whether or not it also leaves when the animation runs out.
		 *
		 * Leaving on the time remaining does not take the place of the rule in the class: the
		 * compiler still builds the rule's graph and gives its result what drives it, even though
		 * the machine asks the time instead and never runs it. Passed over for a transition that
		 * does both, the class comes out without that copy and is not the one that shipped. */
		if (CanTakeDelegateIndex != -1) {
			FString DelegateExportName = ReversedNodesKeys[CanTakeDelegateIndex];
			
			/* Use if needed */
			FUObjectExport* DelegateExport = RootContainer->Find(DelegateExportName);

			/* Whether the rule says yes when nothing is drawn into it, the same as a conduit's.
			 *
			 * A rule that is a plain yes is a ticked box on its result, kept on the class as a value
			 * rather than anything compiled. The compiler reads that box off the pin, not off the
			 * node, so it was always read as unticked: the transition is never taken, and a machine
			 * that leaves its first state that way never leaves it at all. What the transition
			 * itself says about it is what the rule is compared against, not what the rule is. */
			if (DelegateExport != nullptr && DelegateExport->IsJsonValid()) {
				{
					bool bEnters;
					if (DelegateExport->JsonObject->TryGetBoolField(TEXT("bCanEnterTransition"), bEnters)) {
						ResultStruct.bCanEnterTransition = bEnters;

						if (UEdGraphPin* Decides = TransitionResult->FindPin(TEXT("bCanEnterTransition"), EGPD_Input)) {
							Decides->DefaultValue = bEnters ? TEXT("true") : TEXT("false");
						}
					}
				}
			}

			HandlePropertyBinding(DelegateExport, Importer->GetContainer()->JsonObjects, TransitionResult, Importer, AnimBlueprint);

			/* And where the rule that decides this transition answers.
			 *
			 * The rule itself was compiled into the ubergraph, and it ends by setting this node's
			 * member. Said here, it is laid out in this transition's own graph and wired to the
			 * pin, rather than left among the events as a run nothing reaches. */
			if (UEdGraphPin* Decides = TransitionResult->FindPin(TEXT("bCanEnterTransition"), EGPD_Input)) {
				Importer->Answers(DelegateExportName, TEXT("bCanEnterTransition"), Decides);
			}

			/* And whatever the class hands it. A transition result is made here rather than with the
			 * rest of the nodes, so nothing else has had the chance to. */
			Importer->ApplyBindings(DelegateExportName, TransitionResult);
		}
		
		/* Connect State Nodes together using the Transition Node */
        if (UEdGraphPin* const FromOutput = FindOutputPin(FromNode)) {
            if (UEdGraphPin* const TransitionIn = TransitionNode->GetInputPin()) {
                FromOutput->MakeLinkTo(TransitionIn);
            }
        }
        if (UEdGraphPin* const TransitionOut = TransitionNode->GetOutputPin()) {
            if (UEdGraphPin* const ToInput = FindInputPin(ToNode)) {
                TransitionOut->MakeLinkTo(ToInput);
            }
	    }
	}

	/* Each state's way out, tried in the order the shipped machine tries them.
	 *
	 * A state lists what leads out of it in the order the compiler sorted them by priority, and
	 * that order is the order they are tried in: when two could both be taken, the earlier wins.
	 * The cook keeps the sorted list and drops the priorities it was sorted by. Linked in that order
	 * and left at the priority every transition starts with, they are sorted again on the way in by
	 * a sort that does not keep equal things where they were, and come out turned round: two swap,
	 * four move along by one. Numbered by where each stands in the shipped list, the sort has
	 * nothing left to decide and puts them back exactly where they were. */
	for (int32 StateIndex = 0; StateIndex < States.Num(); ++StateIndex) {
		const TSharedPtr<FJsonObject> StateObject = States[StateIndex]->AsObject();

		const TArray<TSharedPtr<FJsonValue>>* Leading = nullptr;

		if (!StateObject.IsValid() || !StateObject->TryGetArrayField(TEXT("Transitions"), Leading)) continue;

		int32 Priority = 1;

		for (const TSharedPtr<FJsonValue>& One : *Leading) {
			const TSharedPtr<FJsonObject> Says = One.IsValid() ? One->AsObject() : nullptr;

			if (!Says.IsValid()) continue;

			if (UAnimStateTransitionNode* const* Node = Made.Find(Says->GetIntegerField(TEXT("TransitionIndex")))) {
				(*Node)->PriorityOrder = Priority++;
			}
		}
	}

	/* Connecting Entry Node to Initial State ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~ */
	if (!StateMachineGraph->EntryNode) return;

	/* What state is this state machine plugged into first */
	const int InitialState = StateMachineJsonObject->GetIntegerField(TEXT("InitialState"));
	if (!States.IsValidIndex(InitialState)) return;

	const TSharedPtr<FJsonObject> InitialStateObject = States[InitialState]->AsObject();
	const FString InitialStateName = InitialStateObject->GetStringField(TEXT("StateName"));

	/* Find Initial State using the StateNodesMap */
	UAnimStateNodeBase* InitialStateNode = Cast<UAnimStateNodeBase>(Container.Find(InitialStateName)->Object);
	if (!InitialStateNode) return;

	/* Find the EntryNode's Output Pin */
	UEdGraphPin* EntryOutputPin = StateMachineGraph->EntryNode->FindPin(TEXT("Entry"));

	/* Connect Entry Node to Initial State */
	if (InitialStateNode) {
		InitialStateNode->AllocateDefaultPins();

		/* Find Input Pin of State Node */
		UEdGraphPin* InitialInputPin = nullptr;
		for (UEdGraphPin* Pin : InitialStateNode->Pins) {
			if(Pin && Pin->Direction == EGPD_Input) {
				InitialInputPin = Pin;
				break;
			}
		}

		if (EntryOutputPin && InitialInputPin) {
			if (Schema) {
				Schema->TryCreateConnection(EntryOutputPin, InitialInputPin);
				StateMachineGraph->NotifyGraphChanged();
			}
		}
	}

	AutoLayoutStateMachineGraph(StateMachineGraph);
}
