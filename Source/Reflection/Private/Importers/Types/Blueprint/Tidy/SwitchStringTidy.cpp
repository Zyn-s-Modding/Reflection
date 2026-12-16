
#include "Importers/Types/Blueprint/GraphTidy.h"

#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CallFunction.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_SwitchString.h"

DECLARE_LOG_CATEGORY_CLASS(LogReflectionTidySwitchString, All, All);

namespace {
	
	struct FStringRung {
		UK2Node_IfThenElse* Asks = nullptr;
		UK2Node* Compares = nullptr;
		FName Case;
		TArray<UEdGraphPin*> Matches;
	};

	bool StringSidesOf(UK2Node* Node, UEdGraphPin*& OutFirst, UEdGraphPin*& OutSecond, bool& bOutSensitive) {
		UK2Node_CallFunction* Calling = Cast<UK2Node_CallFunction>(Node);

		if (Calling == nullptr || !Calling->IsNodePure()) return false;

		const FName Called = Calling->FunctionReference.GetMemberName();

		if (Called != TEXT("NotEqual_StriStri") && Called != TEXT("NotEqual_StrStr")) return false;

		bOutSensitive = Called == TEXT("NotEqual_StrStr");

		OutFirst = Calling->FindPin(TEXT("A"), EGPD_Input);
		OutSecond = Calling->FindPin(TEXT("B"), EGPD_Input);

		return OutFirst != nullptr && OutSecond != nullptr;
	}

	UEdGraphPin* StringFedBy(const UEdGraphPin* Pin) {
		return Pin != nullptr && Pin->LinkedTo.Num() == 1 ? Pin->LinkedTo[0] : nullptr;
	}

	UK2Node_IfThenElse* NextStringRung(const UK2Node_IfThenElse* Asks) {
		UEdGraphPin* Carries = Asks != nullptr ? Asks->GetThenPin() : nullptr;

		if (Carries == nullptr || Carries->LinkedTo.Num() != 1) return nullptr;

		return Cast<UK2Node_IfThenElse>(Carries->LinkedTo[0]->GetOwningNode());
	}
}

struct FSwitchStringTidy final : FGraphTidy {
	virtual const TCHAR* GetName() const override { return TEXT("SwitchString"); }

	virtual int32 Apply(UEdGraph* Graph) const override {
		if (Graph == nullptr) return 0;

		int32 Put = 0;

		TArray<UEdGraphNode*> Nodes = Graph->Nodes;

		TSet<UK2Node_IfThenElse*> Spent;

		for (UEdGraphNode* Node : Nodes) {
			UK2Node_IfThenElse* Head = Cast<UK2Node_IfThenElse>(Node);

			if (Head == nullptr || Spent.Contains(Head)) continue;

			UEdGraphPin* Asked = nullptr;

			TOptional<bool> Sensitive;

			TArray<FStringRung> Ladder;
			TSet<FName> Already;

			for (UK2Node_IfThenElse* Asks = Head; Asks != nullptr; Asks = NextStringRung(Asks)) {
				if (Spent.Contains(Asks)) break;

				UEdGraphPin* Says = StringFedBy(Asks->GetConditionPin());
				UK2Node* Compares = Says != nullptr ? Cast<UK2Node>(Says->GetOwningNode()) : nullptr;

				UEdGraphPin* First = nullptr;
				UEdGraphPin* Second = nullptr;

				bool bSensitive = false;

				if (!StringSidesOf(Compares, First, Second, bSensitive)) break;
				if (Sensitive.IsSet() && Sensitive.GetValue() != bSensitive) break;

				Sensitive = bSensitive;

				UEdGraphPin* Over = StringFedBy(First);

				if (Over == nullptr) break;
				if (Asked != nullptr && Over != Asked) break;

				if (Second->LinkedTo.Num() > 0) break;

				const FName Case(*Second->DefaultValue);

				if (Already.Contains(Case)) break;

				UEdGraphPin* Matches = Asks->GetElsePin();

				if (Matches == nullptr) break;

				Asked = Over;

				FStringRung Rung;

				Rung.Asks = Asks;
				Rung.Compares = Compares;
				Rung.Case = Case;
				Rung.Matches = Matches->LinkedTo;

				Ladder.Add(Rung);
				Already.Add(Case);
			}

			if ((Ladder.Num() < 2 && !(Ladder.Num() == 1 && SwitchComparisons().Contains(Ladder[0].Compares))) || Asked == nullptr) continue;

			UEdGraphPin* Falls = Ladder.Last().Asks->GetThenPin();

			UK2Node_SwitchString* Switch = NewObject<UK2Node_SwitchString>(Graph, UK2Node_SwitchString::StaticClass(), NAME_None, RF_Transactional);

			Switch->bHasDefaultPin = true;
			Switch->bIsCaseSensitive = Sensitive.Get(false);

			for (const FStringRung& Rung : Ladder) {
				Switch->PinNames.Add(Rung.Case);
			}

			Graph->AddNode(Switch, false, false);

			Switch->CreateNewGuid();
			Switch->PostPlacedNewNode();

			if (Switch->Pins.Num() == 0) Switch->AllocateDefaultPins();

			Switch->NodePosX = Head->NodePosX;
			Switch->NodePosY = Head->NodePosY;

			UEdGraphPin* Over = Switch->GetSelectionPin();
			UEdGraphPin* In = Switch->GetExecPin();

			if (Over == nullptr || In == nullptr) {
				Graph->RemoveNode(Switch);

				continue;
			}

			Over->MakeLinkTo(Asked);

			if (UEdGraphPin* Entered = Head->GetExecPin()) {
				for (UEdGraphPin* From : Entered->LinkedTo) In->MakeLinkTo(From);
			}

			int32 Wired = 0;

			for (const FStringRung& Rung : Ladder) {
				UEdGraphPin* Way = Switch->FindPin(Rung.Case, EGPD_Output);

				if (Way == nullptr || Way->LinkedTo.Num() > 0) continue;

				for (UEdGraphPin* To : Rung.Matches) Way->MakeLinkTo(To);

				Wired++;
			}

			if (UEdGraphPin* Otherwise = Switch->GetDefaultPin()) {
				for (UEdGraphPin* To : Falls->LinkedTo) {
					if (To->GetOwningNode() != Ladder.Last().Asks) Otherwise->MakeLinkTo(To);
				}
			}

			if (Wired != Ladder.Num()) {
				Graph->RemoveNode(Switch);

				continue;
			}

			const int32 HeadAt = Graph->Nodes.IndexOfByKey(Head);

			if (HeadAt != INDEX_NONE && Graph->Nodes.Remove(Switch) > 0) {
				Graph->Nodes.Insert(Switch, HeadAt);
			}

			for (const FStringRung& Rung : Ladder) {
				Spent.Add(Rung.Asks);

				Graph->RemoveNode(Rung.Asks);

				if (Rung.Compares != nullptr) Graph->RemoveNode(Rung.Compares);
			}

			Put++;
		}

		if (Put > 0) {
			UE_LOG(LogReflectionTidySwitchString, Display, TEXT("\"%s\" had %d string switch(es) written as a ladder of comparisons"), *Graph->GetName(), Put);
		}

		return Put;
	}
};

REGISTER_TIDY(FSwitchStringTidy)
