#include "Importers/Types/Blueprint/GraphTidy.h"

#include "Blueprint/WidgetBlueprintLibrary.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CallFunction.h"
#include "K2Node_ConstructObjectFromClass.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Self.h"
#include "K2Node_SpawnActorFromClass.h"
#include "Kismet/BlueprintMapLibrary.h"
#include "Kismet/BlueprintSetLibrary.h"
#include "Kismet/GameplayStatics.h"
#include "Kismet/KismetArrayLibrary.h"
#include "Kismet/KismetSystemLibrary.h"

DECLARE_LOG_CATEGORY_CLASS(LogReflectionTidySpawnNode, All, All);

namespace {

	void MoveLinks(UEdGraphPin* From, UEdGraphPin* To) {
		if (From == nullptr || To == nullptr) return;

		const TArray<UEdGraphPin*> Held = From->LinkedTo;

		for (UEdGraphPin* One : Held) {
			if (One == nullptr) continue;

			From->BreakLinkTo(One);
			To->MakeLinkTo(One);
		}
	}

	void MoveValue(UEdGraphPin* From, UEdGraphPin* To) {
		if (From == nullptr || To == nullptr) return;

		MoveLinks(From, To);

		if (To->LinkedTo.Num() == 0) {
			To->DefaultValue = From->DefaultValue;
			To->DefaultObject = From->DefaultObject;
			To->DefaultTextValue = From->DefaultTextValue;
		}
	}

	bool IsCallTo(const UEdGraphNode* Node, const UClass* Owner, const TCHAR* Named) {
		const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node);

		return Call != nullptr && Call->FunctionReference.GetMemberParentClass() == Owner && Call->FunctionReference.GetMemberName() == Named;
	}

	bool IsSetByName(const UK2Node_CallFunction* Call) {
		if (Call == nullptr) return false;

		const UClass* Owner = Call->FunctionReference.GetMemberParentClass();

		if (Owner != UKismetSystemLibrary::StaticClass() && Owner != UKismetArrayLibrary::StaticClass()
			&& Owner != UBlueprintSetLibrary::StaticClass() && Owner != UBlueprintMapLibrary::StaticClass()) return false;

		const FString Called = Call->FunctionReference.GetMemberName().ToString();

		return Called.StartsWith(TEXT("Set")) && Called.EndsWith(TEXT("PropertyByName"));
	}

	UK2Node_CallFunction* FollowedBy(const UEdGraphPin* Then) {
		if (Then == nullptr || Then->LinkedTo.Num() != 1 || Then->LinkedTo[0] == nullptr) return nullptr;

		UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Then->LinkedTo[0]->GetOwningNode());
		const UEdGraphPin* Entered = Call != nullptr ? Call->GetExecPin() : nullptr;

		return Entered != nullptr && Entered->LinkedTo.Num() == 1 ? Call : nullptr;
	}

	bool OnlyReads(const UEdGraphPin* Pin, const UEdGraphPin* Made) {
		return Pin != nullptr && Pin->LinkedTo.Num() == 1 && Pin->LinkedTo[0] == Made;
	}

	UEdGraphPin* SettersAfter(UEdGraphPin* Then, const UEdGraphPin* Made, TArray<UK2Node_CallFunction*>& Setters) {
		UEdGraphPin* Continues = Then;

		while (UK2Node_CallFunction* Setter = FollowedBy(Continues)) {
			if (!IsSetByName(Setter) || !OnlyReads(Setter->FindPin(TEXT("Object"), EGPD_Input), Made)) break;

			const UEdGraphPin* Naming = Setter->FindPin(TEXT("PropertyName"), EGPD_Input);

			if (Naming == nullptr || Naming->LinkedTo.Num() > 0) break;

			Setters.Add(Setter);
			Continues = Setter->GetThenPin();
		}

		return Continues;
	}

	bool TakesAll(const UEdGraphNode* Made, const TArray<UK2Node_CallFunction*>& Setters) {
		for (const UK2Node_CallFunction* Setter : Setters) {
			const UEdGraphPin* Naming = Setter->FindPin(TEXT("PropertyName"), EGPD_Input);

			if (Made->FindPin(FName(*Naming->DefaultValue), EGPD_Input) == nullptr) return false;
		}

		return true;
	}

	void FoldSetters(UEdGraph* Graph, UEdGraphNode* Made, const TArray<UK2Node_CallFunction*>& Setters) {
		for (UK2Node_CallFunction* Setter : Setters) {
			const UEdGraphPin* Naming = Setter->FindPin(TEXT("PropertyName"), EGPD_Input);

			MoveValue(Setter->FindPin(TEXT("Value"), EGPD_Input), Made->FindPin(FName(*Naming->DefaultValue), EGPD_Input));

			Setter->BreakAllNodeLinks();
			Graph->RemoveNode(Setter);
		}
	}

	void DropIfUnread(UEdGraph* Graph, UEdGraphNode* Node) {
		UK2Node* Pure = Cast<UK2Node>(Node);

		if (Pure == nullptr || !Graph->Nodes.Contains(Pure) || !Pure->IsNodePure()) return;

		TArray<UEdGraphNode*> Feeding;

		for (const UEdGraphPin* Pin : Pure->Pins) {
			if (Pin == nullptr) continue;

			if (Pin->Direction == EGPD_Output && Pin->LinkedTo.Num() > 0) return;

			if (Pin->Direction == EGPD_Input) {
				for (const UEdGraphPin* From : Pin->LinkedTo) {
					if (From != nullptr) Feeding.AddUnique(From->GetOwningNode());
				}
			}
		}

		Pure->BreakAllNodeLinks();
		Graph->RemoveNode(Pure);

		for (UEdGraphNode* One : Feeding) DropIfUnread(Graph, One);
	}

	void Unwire(UEdGraph* Graph, UEdGraphPin* Pin) {
		if (Pin == nullptr) return;

		TArray<UEdGraphNode*> Feeding;

		for (const UEdGraphPin* From : Pin->LinkedTo) {
			if (From != nullptr) Feeding.AddUnique(From->GetOwningNode());
		}

		Pin->BreakAllPinLinks();

		for (UEdGraphNode* One : Feeding) DropIfUnread(Graph, One);
	}

	int32 DropNeedlessCasts(UEdGraph* Graph, UEdGraphPin* Result) {
		const UClass* Is = Result != nullptr ? Cast<UClass>(Result->PinType.PinSubCategoryObject.Get()) : nullptr;

		if (Is == nullptr) return 0;

		int32 Dropped = 0;

		const TArray<UEdGraphPin*> Readers = Result->LinkedTo;

		for (UEdGraphPin* Reader : Readers) {
			UK2Node_DynamicCast* Casting = Reader != nullptr ? Cast<UK2Node_DynamicCast>(Reader->GetOwningNode()) : nullptr;

			if (Casting == nullptr || !Casting->IsNodePure() || Casting->TargetType == nullptr || !Is->IsChildOf(Casting->TargetType)) continue;

			UEdGraphPin* Succeeded = Casting->GetBoolSuccessPin();
			UEdGraphPin* Narrowed = Casting->GetCastResultPin();

			if (Narrowed == nullptr || (Succeeded != nullptr && Succeeded->LinkedTo.Num() > 0)) continue;

			const TArray<UEdGraphPin*> Further = Narrowed->LinkedTo;

			for (UEdGraphPin* One : Further) {
				Narrowed->BreakLinkTo(One);
				Result->MakeLinkTo(One);
			}

			Casting->BreakAllNodeLinks();
			Graph->RemoveNode(Casting);

			Dropped++;
		}

		return Dropped;
	}

	UK2Node_ConstructObjectFromClass* Lay(UEdGraph* Graph, UClass* Drawn, const UK2Node* Where, UEdGraphPin* Type) {
		UK2Node_ConstructObjectFromClass* Made = NewObject<UK2Node_ConstructObjectFromClass>(Graph, Drawn, NAME_None, RF_Transactional);

		Graph->AddNode(Made, false, false);

		Made->CreateNewGuid();
		Made->PostPlacedNewNode();
		Made->AllocateDefaultPins();

		Made->NodePosX = Where->NodePosX;
		Made->NodePosY = Where->NodePosY;

		UEdGraphPin* ClassPin = Made->GetClassPin();

		if (ClassPin == nullptr) {
			Graph->RemoveNode(Made);

			return nullptr;
		}

		if (Type->LinkedTo.Num() > 0) {
			for (UEdGraphPin* One : Type->LinkedTo) ClassPin->MakeLinkTo(One);

			Made->PinConnectionListChanged(ClassPin);
		} else {
			ClassPin->DefaultObject = Type->DefaultObject;

			Made->PinDefaultValueChanged(ClassPin);
		}

		return Made;
	}

	void DropLoneSelf(UEdGraph* Graph, UEdGraphPin* Pin) {
		if (Pin == nullptr) return;

		const TArray<UEdGraphPin*> Held = Pin->LinkedTo;

		Pin->BreakAllPinLinks();

		for (UEdGraphPin* One : Held) {
			UK2Node_Self* Itself = One != nullptr ? Cast<UK2Node_Self>(One->GetOwningNode()) : nullptr;

			if (Itself == nullptr) continue;

			bool bUsed = false;

			for (const UEdGraphPin* Out : Itself->Pins) {
				if (Out != nullptr && Out->LinkedTo.Num() > 0) bUsed = true;
			}

			if (!bUsed) Graph->RemoveNode(Itself);
		}
	}
}

struct FSpawnNodeTidy final : FGraphTidy {
	virtual const TCHAR* GetName() const override { return TEXT("SpawnNode"); }

	virtual int32 Apply(UEdGraph* Graph) const override {
		if (Graph == nullptr) return 0;

		UClass* Widget = FindObject<UClass>(nullptr, TEXT("/Script/UMGEditor.K2Node_CreateWidget"));

		if (Widget != nullptr && !Widget->IsChildOf(UK2Node_ConstructObjectFromClass::StaticClass())) Widget = nullptr;

		int32 Widgets = 0;
		int32 Actors = 0;
		int32 Folded = 0;
		int32 Uncast = 0;

		const TArray<UEdGraphNode*> Nodes = Graph->Nodes;

		for (UEdGraphNode* Node : Nodes) {
			if (!Graph->Nodes.Contains(Node)) continue;

			const bool bWidget = Widget != nullptr && IsCallTo(Node, UWidgetBlueprintLibrary::StaticClass(), TEXT("Create"));
			const bool bActor = IsCallTo(Node, UGameplayStatics::StaticClass(), TEXT("BeginDeferredActorSpawnFromClass"));

			if (!bWidget && !bActor) continue;

			UK2Node_CallFunction* Asking = CastChecked<UK2Node_CallFunction>(Node);

			UEdGraphPin* Entered = Asking->GetExecPin();
			UEdGraphPin* Then = Asking->GetThenPin();
			UEdGraphPin* Type = Asking->FindPin(bWidget ? TEXT("WidgetType") : TEXT("ActorClass"), EGPD_Input);
			UEdGraphPin* Returned = Asking->GetReturnValuePin();

			if (Entered == nullptr || Then == nullptr || Type == nullptr || Returned == nullptr) continue;

			TArray<UK2Node_CallFunction*> Setters;
			UEdGraphPin* Continues = SettersAfter(Then, Returned, Setters);

			UK2Node_CallFunction* Finish = nullptr;

			if (bActor) {
				Finish = FollowedBy(Continues);

				if (!IsCallTo(Finish, UGameplayStatics::StaticClass(), TEXT("FinishSpawningActor")) || !OnlyReads(Finish->FindPin(TEXT("Actor"), EGPD_Input), Returned)) continue;

				Continues = Finish->GetThenPin();
			}

			UK2Node_ConstructObjectFromClass* Made = Lay(Graph, bWidget ? Widget : UK2Node_SpawnActorFromClass::StaticClass(), Asking, Type);

			if (Made == nullptr) continue;

			if (!TakesAll(Made, Setters)) {
				Made->BreakAllNodeLinks();
				Graph->RemoveNode(Made);

				UE_LOG(LogReflectionTidySpawnNode, Warning, TEXT("\"%s\" %s and was left as it was read: it sets something the node has no pin for"),
					*Graph->GetName(), bWidget ? TEXT("creates a widget") : TEXT("spawns an actor"));

				continue;
			}

			Type->BreakAllPinLinks();

			MoveLinks(Entered, Made->GetExecPin());
			MoveLinks(Continues, Made->GetThenPin());

			FoldSetters(Graph, Made, Setters);

			UEdGraphPin* Result = Made->GetResultPin();

			if (bWidget) {
				MoveValue(Asking->FindPin(TEXT("OwningPlayer"), EGPD_Input), Made->FindPin(TEXT("OwningPlayer"), EGPD_Input));
			} else {
				for (const TCHAR* Named : { TEXT("SpawnTransform"), TEXT("CollisionHandlingOverride"), TEXT("Owner") }) {
					MoveValue(Asking->FindPin(Named, EGPD_Input), Made->FindPin(Named, EGPD_Input));
				}

				Unwire(Graph, Finish->FindPin(TEXT("SpawnTransform"), EGPD_Input));

				Finish->FindPin(TEXT("Actor"), EGPD_Input)->BreakAllPinLinks();

				MoveLinks(Finish->GetReturnValuePin(), Result);

				Finish->BreakAllNodeLinks();
				Graph->RemoveNode(Finish);
			}

			MoveLinks(Returned, Result);

			DropLoneSelf(Graph, Asking->FindPin(TEXT("WorldContextObject"), EGPD_Input));

			Asking->BreakAllNodeLinks();
			Graph->RemoveNode(Asking);

			Uncast += DropNeedlessCasts(Graph, Result);
			Folded += Setters.Num();

			(bWidget ? Widgets : Actors)++;
		}

		if (Widgets + Actors > 0) {
			UE_LOG(LogReflectionTidySpawnNode, Display, TEXT("\"%s\" had %d widget(s) and %d actor(s) made through the calls underneath, now drawn as the nodes that make them, taking %d value(s) on spawn and %d cast(s) they no longer need"),
				*Graph->GetName(), Widgets, Actors, Folded, Uncast);
		}

		return Widgets + Actors;
	}
};

REGISTER_TIDY(FSpawnNodeTidy)
