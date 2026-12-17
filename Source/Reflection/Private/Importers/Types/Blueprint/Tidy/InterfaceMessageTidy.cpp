
#include "Importers/Types/Blueprint/GraphTidy.h"

#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CallFunction.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Message.h"

DECLARE_LOG_CATEGORY_CLASS(LogReflectionTidyInterfaceMessage, All, All);

struct FInterfaceMessageTidy final : FGraphTidy {
	virtual const TCHAR* GetName() const override { return TEXT("Interface Message"); }

	static bool GoesWhereSame(const UEdGraphPin* One, const UEdGraphPin* Other) {
		if (One == nullptr || Other == nullptr) return false;

		if (One->LinkedTo.Num() != Other->LinkedTo.Num()) return false;

		for (const UEdGraphPin* To : One->LinkedTo) {
			if (!Other->LinkedTo.Contains(To)) return false;
		}

		return true;
	}

	static void MoveLinks(UEdGraphPin* From, UEdGraphPin* To) {
		if (From == nullptr || To == nullptr) return;

		To->DefaultValue = From->DefaultValue;
		To->DefaultObject = From->DefaultObject;
		To->DefaultTextValue = From->DefaultTextValue;

		for (UEdGraphPin* Other : TArray<UEdGraphPin*>(From->LinkedTo)) {
			if (Other == nullptr) continue;

			From->BreakLinkTo(Other);
			To->MakeLinkTo(Other);
		}
	}

	virtual int32 Apply(UEdGraph* Graph) const override {
		if (Graph == nullptr) return 0;

		int32 Turned = 0;

		const TArray<UEdGraphNode*> Nodes = Graph->Nodes;

		for (UEdGraphNode* Node : Nodes) {
			UK2Node_DynamicCast* Casting = Cast<UK2Node_DynamicCast>(Node);

			if (Casting == nullptr || Casting->IsNodePure() || !Graph->Nodes.Contains(Casting)) continue;

			const UClass* To = Casting->TargetType;

			if (To == nullptr || !To->HasAnyClassFlags(CLASS_Interface)) continue;

			UEdGraphPin* Valid = Casting->GetValidCastPin();
			UEdGraphPin* Failed = Casting->GetInvalidCastPin();
			UEdGraphPin* As = Casting->GetCastResultPin();
			UEdGraphPin* Source = Casting->GetCastSourcePin();
			UEdGraphPin* Worked = Casting->GetBoolSuccessPin();

			if (Valid == nullptr || Failed == nullptr || As == nullptr || Source == nullptr) continue;
			if (Valid->LinkedTo.Num() != 1 || As->LinkedTo.Num() != 1) continue;
			if (Worked != nullptr && Worked->LinkedTo.Num() > 0) continue;

			UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Valid->LinkedTo[0]->GetOwningNode());

			if (Call == nullptr || Call->IsA<UK2Node_Message>() || Valid->LinkedTo[0] != Call->GetExecPin()) continue;

			UFunction* Function = Call->GetTargetFunction();

			if (Function == nullptr) continue;

			if (To->FindFunctionByName(Function->GetFName()) == nullptr) continue;

			UEdGraphPin* Self = Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);

			if (Self == nullptr || Self->LinkedTo.Num() != 1 || Self->LinkedTo[0] != As) continue;

			UEdGraphPin* Then = Call->GetThenPin();

			if (Then == nullptr || !GoesWhereSame(Failed, Then)) continue;

			UK2Node_Message* Message = NewObject<UK2Node_Message>(Graph, UK2Node_Message::StaticClass(), NAME_None, RF_Transactional);

			Graph->AddNode(Message, false, false);

			Message->CreateNewGuid();
			Message->PostPlacedNewNode();
			Message->FunctionReference = Call->FunctionReference;
			Message->AllocateDefaultPins();

			Message->NodePosX = Call->NodePosX;
			Message->NodePosY = Call->NodePosY;

			MoveLinks(Casting->GetExecPin(), Message->GetExecPin());

			for (UEdGraphPin* Other : TArray<UEdGraphPin*>(Failed->LinkedTo)) Failed->BreakLinkTo(Other);

			MoveLinks(Then, Message->GetThenPin());
			MoveLinks(Source, Message->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input));

			for (UEdGraphPin* Pin : TArray<UEdGraphPin*>(Call->Pins)) {
				if (Pin == nullptr || Pin == Self || Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec) continue;

				MoveLinks(Pin, Message->FindPin(Pin->PinName, Pin->Direction));
			}

			Casting->BreakAllNodeLinks();
			Call->BreakAllNodeLinks();

			Graph->RemoveNode(Casting);
			Graph->RemoveNode(Call);

			Turned++;
		}

		if (Turned > 0) {
			UE_LOG(LogReflectionTidyInterfaceMessage, Display, TEXT("\"%s\" had %d interface call(s) behind a cast that were one message"), *Graph->GetName(), Turned);
		}

		return Turned;
	}
};

REGISTER_TIDY(FInterfaceMessageTidy)
