/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Types/Rig/RigVMGraph.h"
#include "Engine/Compatibility.h" /* LeftInline and friends */

#if REFLECTION_CONTROL_RIG

#include "Engine/ControlRigCompatibility.h"

#include "RigVMCore/RigVMDispatchFactory.h"
#include "RigVMCore/RigVMExternalVariable.h"
#include "RigVMCore/RigVMRegistry.h"
#include "RigVMCore/RigVMTemplate.h"
#include "RigVMModel/RigVMController.h"
#include "RigVMModel/Nodes/RigVMTemplateNode.h"
#include "RigVMModel/Nodes/RigVMVariableNode.h"
#include "RigVMModel/Nodes/RigVMFunctionReferenceNode.h"
#include "RigVMModel/Nodes/RigVMLibraryNode.h"
#include "RigVMModel/RigVMFunctionLibrary.h"
#if UE5_7_BEYOND
#include "RigVMBlueprintLegacy.h"
#else
#include "RigVMBlueprint.h"
#endif
#include "Misc/PackageName.h"
#include "Settings/Redirector.h"

#include "Engine/Log.h"
#include "Importers/Types/Blueprint/BlueprintCompile.h"
#include "Serializers/PropertySerializer.h"

namespace {
	struct FRigVMVariableAccess : URigVMBlueprint {
		static FName Add(URigVMBlueprint* Blueprint, const FRigVMExternalVariable& Variable, const FString& DefaultValue) {
			return (Blueprint->*(&FRigVMVariableAccess::AddHostMemberVariableFromExternal))(Variable, DefaultValue);
		}
	};

	template <typename TPin>
	auto HasFixedSize(const TPin* Pin, int) -> decltype(Pin->IsFixedSizeArray()) {
		return Pin->IsFixedSizeArray();
	}

	template <typename TPin>
	bool HasFixedSize(const TPin*, long) { return false; }

	/* The registry grew a read and a write half in 5.5, but the half it hands out keeps the
	 * locking accessors and deletes the unlocked ones, so the plain registry is what every
	 * version is asked for. */
	FORCEINLINE decltype(auto) GetRigVMRegistry() {
		return FRigVMRegistry::Get();
	}

	/* What a dispatch's arguments are called, and which way each one points.
	 *
	 * 5.4 moved both onto an info struct the factory hands back, and before that the arguments
	 * themselves carry them. 5.7 made the call take the registry handle the caller is reading
	 * under rather than reach for the registry itself. Only the name and the direction are read
	 * here, so one shape is built out of whichever the engine offers. */
	struct FDispatchArgument {
		FName Name;
		ERigVMPinDirection Direction;
	};

	TArray<FDispatchArgument> GetFactoryArgumentInfos(const FRigVMDispatchFactory* Factory) {
		TArray<FDispatchArgument> Built;

#if UE5_7_BEYOND
		FRigVMRegistryReadLock ReadLock(FRigVMRegistry::Get());

		for (const FRigVMTemplateArgumentInfo& Info : Factory->GetArgumentInfos(ReadLock)) {
			Built.Add({ Info.Name, Info.Direction });
		}
#elif UE5_4_API
		for (const FRigVMTemplateArgumentInfo& Info : Factory->GetArgumentInfos()) {
			Built.Add({ Info.Name, Info.Direction });
		}
#else
		for (const FRigVMTemplateArgument& Argument : Factory->GetArguments()) {
			Built.Add({ Argument.GetName(), Argument.GetDirection() });
		}
#endif

		return Built;
	}

	/* 5.4 grew a say over whether a pin linked to this one takes the value too */
	bool RigSetPinDefault(URigVMController* Controller, const FString& PinPath, const FString& Value) {
#if UE5_4_BEYOND
		return Controller->SetPinDefaultValue(PinPath, Value, true, false, false, false, false);
#else
		return Controller->SetPinDefaultValue(PinPath, Value, true, false, false, false);
#endif
	}

	FName GetFunctionArgumentName(const FRigVMFunction* Function, const int32 OperandIndex, const int32 OperandCount) {
#if UE5_7_BEYOND
		FRigVMRegistryReadLock ReadLock(FRigVMRegistry::Get());
		return Function->GetArgumentNameForOperandIndex(OperandIndex, OperandCount, ReadLock);
#else
		return Function->GetArgumentNameForOperandIndex(OperandIndex, OperandCount);
#endif
	}

	/* Opcodes are one enum with every deprecated per-operand execute in front of them, so the ones
	 * that are still written carry numbers well past where they read */
	constexpr int32 OpCodeCopy = 68;
	constexpr int32 OpCodeExecute = 101;
	constexpr int32 OpCodeRunInstructions = 102;
	constexpr int32 OpCodeExecuteCallable = 104;

	/* What a register operand says when it names no sub property */
	constexpr int32 NoRegisterOffset = 65535;

	constexpr int32 MemoryTypeWork = 0;
	constexpr int32 MemoryTypeLiteral = 1;
	constexpr int32 MemoryTypeExternal = 2;

	/* An entry is written out as the struct it is: (Name="Forwards Solve",InstructionIndex=243) */
	int32 ReadEntryInstruction(const FString& Entry) {
		FString Value;

		if (!Entry.Split(TEXT("InstructionIndex="), nullptr, &Value)) {
			return 0;
		}

		Value.Split(TEXT(")"), &Value, nullptr);

		return FCString::Atoi(*Value);
	}

	/* Numbers come back out of json as doubles, and a pin wants the text the type reads back */
	FString ToDefaultValue(const TSharedPtr<FJsonValue>& Value, const URigVMPin* Pin) {
		if (!Value.IsValid()) {
			return FString();
		}

		switch (Value->Type) {
			case EJson::Boolean: {
				return Value->AsBool() ? TEXT("True") : TEXT("False");
			}

			case EJson::Number: {
				const double Number = Value->AsNumber();

				/* An integer pin refuses a decimal point, and a float one is written the way the
				 * editor writes it */
				if (Pin != nullptr && (Pin->GetCPPType() == TEXT("int32") || Pin->GetCPPType() == TEXT("uint8"))) {
					return FString::FromInt(static_cast<int32>(Number));
				}

				return FString::SanitizeFloat(Number);
			}

			case EJson::String: {
				FString String = Value->AsString();

				/* Enums are written as the type and the value, and a pin only wants the value */
				if (String.Contains(TEXT("::"))) {
					FString Right;

					if (String.Split(TEXT("::"), nullptr, &Right) && !Right.IsEmpty()) {
						String = Right;
					}
				}

				/* An exporter writes whichever name the value had first, aliases included:
				 * ERigElementType::First is Bone by another name, and the pin only reads the
				 * canonical one. Resolved through the enum so any alias lands on the real entry. */
				if (Pin != nullptr) {
					if (const UEnum* Enum = Cast<UEnum>(Pin->GetCPPTypeObject())) {
						const int64 EnumValue = Enum->GetValueByNameString(String);

						if (EnumValue != INDEX_NONE) {
							return Enum->GetNameStringByValue(EnumValue);
						}
					}
				}

				return String;
			}

			default: {
				return FString();
			}
		}
	}
}

FRigVMGraphReconstruction::FRigVMGraphReconstruction(UControlRigBlueprint* InBlueprint, UPropertySerializer* InPropertySerializer)
	: Blueprint(InBlueprint)
	, PropertySerializer(InPropertySerializer)
{
}

bool FRigVMGraphReconstruction::Build(const FUObjectJsonValueExport& VirtualMachine) {
	if (Blueprint == nullptr || !VirtualMachine.JsonObject.IsValid()) {
		return false;
	}

	Graph = Blueprint->GetDefaultModel();
	Controller = Blueprint->GetOrCreateController(Graph);

	if (Graph == nullptr || Controller == nullptr) {
		return false;
	}

	const FUObjectJsonValueExport ByteCode = VirtualMachine.GetObject(TEXT("ByteCodeStorage"));

	if (!ByteCode.JsonObject.IsValid() || !ByteCode.Has(TEXT("Instructions"))) {
		return false;
	}

	TArray<FUObjectJsonValueExport> Instructions = ByteCode.GetArray(TEXT("Instructions"));
	TArray<FUObjectJsonValueExport> BranchInfos;
	if (ByteCode.Has(TEXT("BranchInfos"))) BranchInfos = ByteCode.GetArray(TEXT("BranchInfos"));
	TArray<int32> EntryInstructions;
	const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
	if (ByteCode.JsonObject->TryGetArrayField(TEXT("Entries"), Entries)) {
		for (const TSharedPtr<FJsonValue>& Entry : *Entries) {
			EntryInstructions.Add(ReadEntryInstruction(Entry->AsString()));
		}
	}

	TArray<FString> FunctionNames;

	if (VirtualMachine.Has(TEXT("FunctionNamesStorage"))) {
		for (const TSharedPtr<FJsonValue>& FunctionName : VirtualMachine.JsonObject->GetArrayField(TEXT("FunctionNamesStorage"))) {
			FunctionNames.Add(FunctionName->AsString());
		}
	}

	Stats.Instructions = Instructions.Num();

	/* The cooked registry's own entry for each function: the struct behind it and its arguments */
	const TArray<TSharedPtr<FJsonValue>>* CookedFunctions = nullptr;
	{
		const TSharedPtr<FJsonObject>* CookedRegistry = nullptr;
		if (VirtualMachine.JsonObject->TryGetObjectField(TEXT("LocalizedRegistry"), CookedRegistry)
			&& (*CookedRegistry)->TryGetArrayField(TEXT("Functions"), CookedFunctions)) {
			for (const TSharedPtr<FJsonValue>& Entry : *CookedFunctions) {
				const TSharedPtr<FJsonObject> CookedFunction = Entry.IsValid() ? Entry->AsObject() : nullptr;
				if (!CookedFunction.IsValid()) continue;

				const FString Name = CookedFunction->GetStringField(TEXT("Name"));

				/* "Class'RigUnit_X'" in "/Script/Module" is /Script/Module.RigUnit_X */
				{
					const TSharedPtr<FJsonObject>* Struct = nullptr;
					if (CookedFunction->TryGetObjectField(TEXT("Struct"), Struct)) {
						FString StructName;
						if ((*Struct)->GetStringField(TEXT("ObjectName")).Split(TEXT("'"), nullptr, &StructName)) LeftChopInline(StructName, 1);
						if (!StructName.IsEmpty()) {
							CookedStructs.Add(Name, (*Struct)->GetStringField(TEXT("ObjectPath")) + TEXT(".") + StructName);
						}
					}
				}

				TArray<FString>& CookedArgumentNames = CookedArguments.Add(Name);
				const TArray<TSharedPtr<FJsonValue>>* Listed = nullptr;
				if (CookedFunction->TryGetArrayField(TEXT("Arguments"), Listed)) {
					for (const TSharedPtr<FJsonValue>& Argument : *Listed) {
						CookedArgumentNames.Add(Argument->AsObject()->GetStringField(TEXT("LocalNameString")));
					}
				}
			}
		}
	}

	ReadMemory(VirtualMachine);
	ExpandCallables(ByteCode, Instructions, BranchInfos, EntryInstructions);
	CollectNodes(Instructions, FunctionNames);
	if (IsEmptyOf(Nodes)) return false;

	/* The graph a new rig comes with holds the event it was created around, and a rig reflected
	 * over an earlier run holds that run's nodes. Both are cleared before this one puts the rig's
	 * own back.
	 *
	 * Handed to RemoveNodes rather than removed one at a time: the graph's node array is the one
	 * being emptied, so walking it while removing from it steps over every second node and leaves
	 * half of the previous run's graph behind, unlinked, on top of the new one. */
	/* Auto recompilation is what would make this slow: a rig of any size is a few hundred nodes,
	 * and every one of them would otherwise recompile the VM on its way in */
	const bool bAutoRecompile = Blueprint->GetAutoVMRecompile();
	Blueprint->SetAutoVMRecompile(false);
	Controller->RemoveNodes(Graph->GetNodes(), false, false);

	CreateNodes();
	ApplyDefaults();
	CreateLinks(Instructions);
	CreateExecution(Instructions, BranchInfos, EntryInstructions);

	/* A getter is made for one reader, and one whose reader refused the link, a pin this engine
	 * build doesn't declare being how that happens, is left holding nothing */
	for (const TPair<FString, URigVMNode*>& Getter : VariableGetters) {
		if (Getter.Value == nullptr) continue;

		int32 GetterLinks = 0;

		for (const URigVMPin* Pin : Getter.Value->GetPins()) {
			GetterLinks += Pin->GetTargetLinks(true).Num() + Pin->GetSourceLinks(true).Num();
		}

		if (GetterLinks == 0) {
			Controller->RemoveNode(Getter.Value, false, false);

			Stats.VariableNodes--;
		}
	}

	ConsolidateDefaults();
	UpdateLayout();
	PromoteLocalVariables();

	Blueprint->SetAutoVMRecompile(bAutoRecompile);

	return Stats.Nodes > 0;
}

void FRigVMGraphReconstruction::ReadMemory(const FUObjectJsonValueExport& VirtualMachine) {
	auto ReadStorage = [](const FUObjectJsonValueExport& Storage, TArray<FRegister>& OutRegisters, TArray<FString>& OutPropertyPaths) {
		if (!Storage.JsonObject.IsValid()) {
			return;
		}

		if (Storage.Has(TEXT("PropertyPathDescriptions"))) {
			for (const FUObjectJsonValueExport& PropertyPath : Storage.GetArray(TEXT("PropertyPathDescriptions"))) {
				OutPropertyPaths.Add(PropertyPath.Has(TEXT("SegmentPath")) ? PropertyPath.GetString(TEXT("SegmentPath")) : FString());
			}
		}

		const bool bHasProperties = Storage.Has(TEXT("Properties"));
		const TCHAR* RegisterField = bHasProperties ? TEXT("Properties") : TEXT("PropertyDescs");
		if (!Storage.Has(RegisterField)) return;

		const FUObjectJsonValueExport Values = Storage.GetObject(TEXT("Values"));
		for (const FUObjectJsonValueExport& Property : Storage.GetArray(RegisterField)) {
			FRegister Register;

			if (Property.Has(TEXT("Name"))) {
				Register.Name = Property.GetString(TEXT("Name"));
			}

			if (Property.Has(TEXT("Tag"))) {
				Register.Value = Property.JsonObject->TryGetField(TEXT("Tag"));
			} else if (Values.JsonObject.IsValid() && !Register.Name.IsEmpty()) {
				Register.Value = Values.JsonObject->TryGetField(Register.Name);
			}

			OutRegisters.Add(Register);
		}
	};

	ReadStorage(VirtualMachine.GetObject(TEXT("DefaultWorkMemoryStorage")), Work, WorkPropertyPaths);
	ReadStorage(VirtualMachine.GetObject(TEXT("LiteralMemoryStorage")), Literals, LiteralPropertyPaths);
}

void FRigVMGraphReconstruction::ExpandCallables(const FUObjectJsonValueExport& ByteCode, TArray<FUObjectJsonValueExport>& Instructions,
	TArray<FUObjectJsonValueExport>& BranchInfos, TArray<int32>& EntryInstructions) {
	if (!ByteCode.Has(TEXT("CallableInfos"))) return;
	const TArray<FUObjectJsonValueExport> Callables = ByteCode.GetArray(TEXT("CallableInfos"));
	if (IsEmptyOf(Callables) || IsEmptyOf(Instructions)) return;

	TMap<int32, FUObjectJsonValueExport> ByIndex;
	TBitArray<> CallableBody(false, Instructions.Num());
	for (const FUObjectJsonValueExport& Callable : Callables) {
		const int32 Index = Callable.GetInteger(TEXT("Index"), INDEX_NONE);
		const int32 First = Callable.GetInteger(TEXT("FirstInstruction"), INDEX_NONE);
		const int32 Last = Callable.GetInteger(TEXT("LastInstruction"), INDEX_NONE);
		if (Index < 0 || First > Last || !Instructions.IsValidIndex(First) || !Instructions.IsValidIndex(Last)) continue;
		ByIndex.Add(Index, Callable);
		CallableBody.SetRange(First, Last - First + 1, true);
	}
	if (IsEmptyOf(ByIndex)) return;

	TArray<FUObjectJsonValueExport> Expanded;
	TArray<FUObjectJsonValueExport> ExpandedBranches;
	TSet<int32> ActiveCalls;
	const int32 OriginalWorkCount = Work.Num();
	Expanded.Reserve(Instructions.Num());

	// Each call gets its own work registers. Literals and external variables are shared with the caller.
	using FRegisterMap = TMap<int32, int32>;
	auto RemapOperand = [&](const FUObjectJsonValueExport& Operand, FRegisterMap* Registers) {
		const int32 Index = Operand.GetInteger(TEXT("RegisterIndex"), INDEX_NONE);
		if (Registers == nullptr || Operand.GetInteger(TEXT("MemoryType"), INDEX_NONE) != MemoryTypeWork ||
			Index < 0 || Index >= OriginalWorkCount) return Operand.JsonObject;
		int32* Remapped = Registers->Find(Index);
		if (Remapped == nullptr) {
			const FRegister Original = Work[Index];
			Remapped = &Registers->Add(Index, Work.Add(Original));
		}
		const TSharedPtr<FJsonObject> Copy = MakeShared<FJsonObject>(*Operand.JsonObject);
		Copy->SetNumberField(TEXT("RegisterIndex"), *Remapped);
		return Copy;
	};
	auto AddCopy = [&Expanded](const TSharedPtr<FJsonObject>& Source, const TSharedPtr<FJsonObject>& Target) {
		if (!Source.IsValid() || !Target.IsValid()) return;
		const TSharedPtr<FJsonObject> Copy = MakeShared<FJsonObject>();
		Copy->SetNumberField(TEXT("OpCode"), OpCodeCopy);
		Copy->SetObjectField(TEXT("Source"), Source);
		Copy->SetObjectField(TEXT("Target"), Target);
		Expanded.Emplace(Copy);
	};

	// Splice each body in at the call site so the existing execution and data-link passes see the
	// instruction order of the executed graph. Retarget branch ranges after nested calls are expanded.
	TFunction<void(int32, int32, FRegisterMap*)> ExpandRange;
	ExpandRange = [&](int32 First, int32 Last, FRegisterMap* Registers) {
		TArray<int32> Offsets;
		Offsets.Reserve(Last - First + 2);
		TArray<int32> LazyInstructions;
		for (int32 Index = First; Index <= Last; ++Index) {
			Offsets.Add(Expanded.Num());
			if (Registers == nullptr && CallableBody[Index]) continue;
			const FUObjectJsonValueExport& Instruction = Instructions[Index];
			const int32 OpCode = Instruction.GetInteger(TEXT("OpCode"), INDEX_NONE);
			if (OpCode == OpCodeExecuteCallable) {
				const int32 CallableIndex = Instruction.GetInteger(TEXT("CallableIndex"), INDEX_NONE);
				const FUObjectJsonValueExport* Callable = ByIndex.Find(CallableIndex);
				if (Callable == nullptr || ActiveCalls.Contains(CallableIndex) || ActiveCalls.Num() >= 128 || Expanded.Num() >= 1000000) {
					Stats.SkippedCalls++;
					continue;
				}
				const TArray<FUObjectJsonValueExport> Operands = Instruction.GetArray(TEXT("Arguments"));
				const TArray<FUObjectJsonValueExport> Arguments = Callable->GetArray(TEXT("Arguments"));
				if (Operands.Num() != Arguments.Num()) {
					Stats.SkippedCalls++;
					continue;
				}
				FRegisterMap CalleeRegisters;
				for (int32 Arg = 0; Arg < Arguments.Num(); ++Arg) {
					const int32 Direction = Arguments[Arg].GetInteger(TEXT("Direction"), INDEX_NONE);
					if (Direction == static_cast<int32>(ERigVMPinDirection::Input) || Direction == static_cast<int32>(ERigVMPinDirection::IO)) {
						AddCopy(RemapOperand(Operands[Arg], Registers), RemapOperand(Arguments[Arg].GetObject(TEXT("ForwardedOperand")), &CalleeRegisters));
					}
				}
				ActiveCalls.Add(CallableIndex);
				ExpandRange(Callable->GetInteger(TEXT("FirstInstruction")), Callable->GetInteger(TEXT("LastInstruction")), &CalleeRegisters);
				ActiveCalls.Remove(CallableIndex);
				for (int32 Arg = 0; Arg < Arguments.Num(); ++Arg) {
					const int32 Direction = Arguments[Arg].GetInteger(TEXT("Direction"), INDEX_NONE);
					if (Direction == static_cast<int32>(ERigVMPinDirection::Output) || Direction == static_cast<int32>(ERigVMPinDirection::IO)) {
						AddCopy(RemapOperand(Arguments[Arg].GetObject(TEXT("ForwardedOperand")), &CalleeRegisters), RemapOperand(Operands[Arg], Registers));
					}
				}
			} else if (OpCode == OpCodeRunInstructions) {
				LazyInstructions.Add(Expanded.Add(Instruction));
			} else if (Registers != nullptr && OpCode == OpCodeCopy) {
				AddCopy(RemapOperand(Instruction.GetObject(TEXT("Source")), Registers), RemapOperand(Instruction.GetObject(TEXT("Target")), Registers));
			} else if (Registers != nullptr && OpCode == OpCodeExecute && Instruction.Has(TEXT("Arguments"))) {
				const TSharedPtr<FJsonObject> Copy = MakeShared<FJsonObject>(*Instruction.JsonObject);
				TArray<TSharedPtr<FJsonValue>> Operands;
				for (const FUObjectJsonValueExport& Operand : Instruction.GetArray(TEXT("Arguments"))) {
					Operands.Add(MakeShared<FJsonValueObject>(RemapOperand(Operand, Registers)));
				}
				Copy->SetArrayField(TEXT("Arguments"), MoveTemp(Operands));
				Expanded.Emplace(Copy);
			} else {
				Expanded.Add(Instruction);
			}
		}
		Offsets.Add(Expanded.Num());
		auto RemapRange = [&](const FUObjectJsonValueExport& Original, const TCHAR* StartField, const TCHAR* EndField) -> TSharedPtr<FJsonObject> {
			const int32 Start = Original.GetInteger(StartField, INDEX_NONE);
			const int32 End = Original.GetInteger(EndField, INDEX_NONE);
			if (Start < First || Start > End || End > Last || Offsets[Start - First] == Offsets[End - First + 1]) return nullptr;
			const TSharedPtr<FJsonObject> Copy = MakeShared<FJsonObject>(*Original.JsonObject);
			Copy->SetNumberField(StartField, Offsets[Start - First]);
			Copy->SetNumberField(EndField, Offsets[End - First + 1] - 1);
			return Copy;
		};
		for (const int32 Lazy : LazyInstructions) {
			if (const TSharedPtr<FJsonObject> Copy = RemapRange(Expanded[Lazy], TEXT("StartInstruction"), TEXT("EndInstruction"))) {
				Expanded[Lazy] = FUObjectJsonValueExport(Copy);
			} else {
				Expanded[Lazy] = FUObjectJsonValueExport(MakeShared<FJsonObject>());
			}
		}
		for (const FUObjectJsonValueExport& Branch : BranchInfos) {
			const int32 Owner = Branch.GetInteger(TEXT("InstructionIndex"), INDEX_NONE);
			if (Owner < First || Owner > Last || (Registers == nullptr && CallableBody[Owner])) continue;
			if (const TSharedPtr<FJsonObject> Copy = RemapRange(Branch, TEXT("FirstInstruction"), TEXT("LastInstruction"))) {
				Copy->SetNumberField(TEXT("InstructionIndex"), Offsets[Owner - First]);
				ExpandedBranches.Emplace(Copy);
			}
		}
		if (Registers == nullptr) {
			for (int32& Entry : EntryInstructions) {
				Entry = Entry >= First && Entry <= Last ? Offsets[Entry - First] : INDEX_NONE;
			}
		}
	};
	ExpandRange(0, Instructions.Num() - 1, nullptr);
	Instructions = MoveTemp(Expanded);
	BranchInfos = MoveTemp(ExpandedBranches);
}

/* One field out of a value, named the way a register offset names it: dot separated, an object's
 * field or an array's index per part */
static TSharedPtr<FJsonValue> ResolveJsonSegment(const TSharedPtr<FJsonValue>& Value, const FString& SegmentPath) {
	TSharedPtr<FJsonValue> Current = Value;

	TArray<FString> Parts;
	SegmentPath.ParseIntoArray(Parts, TEXT("."), true);

	for (const FString& Part : Parts) {
		if (!Current.IsValid()) {
			return nullptr;
		}

		if (Current->Type == EJson::Object) {
			Current = Current->AsObject()->TryGetField(Part);
		} else if (Current->Type == EJson::Array && Part.IsNumeric()) {
			const TArray<TSharedPtr<FJsonValue>>& Elements = Current->AsArray();
			const int32 Index = FCString::Atoi(*Part);

			Current = Elements.IsValidIndex(Index) ? Elements[Index] : nullptr;
		} else {
			return nullptr;
		}
	}

	return Current;
}

FString FRigVMGraphReconstruction::GetSegmentPath(const int32 MemoryType, const int32 RegisterOffset) const {
	if (RegisterOffset == NoRegisterOffset) {
		return FString();
	}

	const TArray<FString>& PropertyPaths = MemoryType == MemoryTypeLiteral ? LiteralPropertyPaths : WorkPropertyPaths;

	return PropertyPaths.IsValidIndex(RegisterOffset) ? PropertyPaths[RegisterOffset] : FString();
}

FRigVMGraphReconstruction::FRegister* FRigVMGraphReconstruction::FindRegister(const int32 MemoryType, const int32 RegisterIndex) {
	if (MemoryType == MemoryTypeWork) {
		return Work.IsValidIndex(RegisterIndex) ? &Work[RegisterIndex] : nullptr;
	}

	if (MemoryType == MemoryTypeLiteral) {
		return Literals.IsValidIndex(RegisterIndex) ? &Literals[RegisterIndex] : nullptr;
	}

	return nullptr;
}

/* Everything in front of the node is the graph it was compiled from, spelled as the callstack that
 * reached it. Both are separated from the node by the run of underscores the pin path's own
 * separators were turned into. */
static FString StripGraphPrefix(const FString& InBody) {
	FString Body = InBody;

	int32 Separator = INDEX_NONE;

	for (int32 Index = Body.Len() - 3; Index >= 0; --Index) {
		if (Body[Index] == TEXT('_') && Body[Index + 1] == TEXT('_') && Body[Index + 2] == TEXT('_')) {
			Separator = Index;

			break;
		}
	}

	if (Separator != INDEX_NONE) {
		Body = Body.RightChop(Separator + 3);

		/* A deeper callstack leaves more of them than the three a single separator makes */
		while (Body.StartsWith(TEXT("_"))) {
			Body = Body.RightChop(1);
		}
	}

	return Body;
}

/* A register's name is the pin path it was made for with everything that isn't a letter or a digit
 * turned into an underscore, which is what an array element's index arrives as */
static FString SanitizePinName(const FString& PinName) {
	FString Sanitized = PinName;

	for (int32 Index = 0; Index < Sanitized.Len(); ++Index) {
		const TCHAR Character = Sanitized[Index];

		if (!FChar::IsAlpha(Character) && !(Index > 0 && FChar::IsDigit(Character)) && Character != TEXT('_')) {
			Sanitized[Index] = TEXT('_');
		}
	}

	return Sanitized;
}

static FString StripRegisterSuffix(const FString& RegisterName) {
	FString Body = RegisterName;

	/* A literal, and an input nothing is linked into, are marked as what they are */
	if (Body.EndsWith(TEXT("__Const"))) {
		LeftInline(Body, Body.Len() - 7);
	} else if (Body.EndsWith(TEXT("__IO"))) {
		LeftInline(Body, Body.Len() - 4);
	}

	return Body;
}

bool FRigVMGraphReconstruction::SplitRegisterName(const FString& RegisterName, const FString& PinName, FString& OutNodeName) {
	if (PinName.IsEmpty()) {
		return false;
	}

	FString Body = StripRegisterSuffix(RegisterName);

	const FString Suffix = TEXT("_") + SanitizePinName(PinName);

	if (!Body.EndsWith(Suffix, ESearchCase::CaseSensitive)) {
		return false;
	}

	LeftInline(Body, Body.Len() - Suffix.Len());

	Body = StripGraphPrefix(Body);

	if (Body.IsEmpty()) {
		return false;
	}

	OutNodeName = Body;

	return true;
}

bool FRigVMGraphReconstruction::SplitRegisterTail(const FString& RegisterName, FString& OutNodeName, FString& OutPinName) {
	const FString Body = StripGraphPrefix(StripRegisterSuffix(RegisterName));

	FString NodeName;
	FString PinName;

	if (!Body.Split(TEXT("_"), &NodeName, &PinName, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) {
		return false;
	}

	if (NodeName.IsEmpty() || PinName.IsEmpty()) {
		return false;
	}

	OutNodeName = NodeName;
	OutPinName = PinName;

	return true;
}

bool FRigVMGraphReconstruction::RedirectMissingUnit(const FString& FunctionName, FNode& Node) {
	const FString* StructPath = CookedStructs.Find(FunctionName);
	const TArray<FString>* CookedArgumentNames = CookedArguments.Find(FunctionName);

	if (StructPath == nullptr || CookedArgumentNames == nullptr || CookedArgumentNames->Num() != Node.Operands.Num()) {
		return false;
	}

	/* The redirect names the function as the rig that holds it and the function's own name:
	 * /Struct/Module.RigUnit_X -> /Mount/Folder/Rig.FunctionName */
	const FRRedirectPreview Redirected = FRRedirects::Preview(*StructPath);
	if (!Redirected.Moved()) return false;

	FString Host;
	FString FunctionPart;
	if (!Redirected.Path.Split(TEXT("."), &Host, &FunctionPart, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) return false;

	const URigVMBlueprint* Library = LoadObject<URigVMBlueprint>(nullptr, *(Host + TEXT(".") + FPackageName::GetShortName(Host)));
	URigVMLibraryNode* Definition = Library != nullptr && Library->GetLocalFunctionLibrary() != nullptr
		? Library->GetLocalFunctionLibrary()->FindFunction(*FunctionPart)
		: nullptr;

	if (Definition == nullptr) {
		UE_LOG(LogReflection, Warning, TEXT("%s is redirected to %s, which is not a rig function"), **StructPath, *Redirected.Path);

		return false;
	}

	/* The unit's arguments as the cooked rig lists them. What the function writes is what the
	 * unit wrote; everything else is read, and a struct argument the function takes member by
	 * member is found through FindNodePin. */
	for (const FString& Argument : *CookedArgumentNames) {
		const URigVMPin* Pin = Definition->FindPin(Argument);

		Node.Arguments.Add(Argument);
		Node.ArgumentIsOutput.Add(Pin != nullptr && Pin->GetDirection() == ERigVMPinDirection::Output);
	}

	Node.Redirected = Definition;
	Stats.RedirectedFunctions.AddUnique(FString::Printf(TEXT("%s -> %s"), *FunctionName, *Redirected.Path));

	return true;
}

URigVMPin* FRigVMGraphReconstruction::FindNodePin(URigVMNode* Node, const FString& PinPath) {
	if (Node == nullptr) return nullptr;

	if (URigVMPin* Pin = Node->FindPin(PinPath)) return Pin;

	if (!Node->IsA<URigVMFunctionReferenceNode>()) return nullptr;

	/* Drop leading segments until what is left names a pin */
	FString Rest = PinPath;
	while (Rest.Split(TEXT("."), nullptr, &Rest)) {
		if (URigVMPin* Pin = Node->FindPin(Rest)) return Pin;
	}

	return nullptr;
}

void FRigVMGraphReconstruction::CollectNodes(const TArray<FUObjectJsonValueExport>& Instructions, const TArray<FString>& FunctionNames) {
	const auto& Registry = GetRigVMRegistry();

	/* How many execute instructions touch each work register. A register several of them share
	 * carries a value between nodes, and reading a node's own name off one would call the node
	 * after its neighbour. */
	TMap<int32, int32> WorkRegisterUses;

	for (const FUObjectJsonValueExport& Instruction : Instructions) {
		if (Instruction.GetInteger(TEXT("OpCode"), -1) != OpCodeExecute) continue;
		if (!Instruction.Has(TEXT("Arguments"))) continue;

		for (const FUObjectJsonValueExport& Argument : Instruction.GetArray(TEXT("Arguments"))) {
			if (Argument.GetInteger(TEXT("MemoryType"), INDEX_NONE) != MemoryTypeWork) continue;

			WorkRegisterUses.FindOrAdd(Argument.GetInteger(TEXT("RegisterIndex"), INDEX_NONE))++;
		}
	}

	for (int32 Index = 0; Index < Instructions.Num(); ++Index) {
		const FUObjectJsonValueExport& Instruction = Instructions[Index];

		if (Instruction.GetInteger(TEXT("OpCode"), -1) != OpCodeExecute) {
			continue;
		}

		const int32 FunctionIndex = Instruction.GetInteger(TEXT("FunctionIndex"), INDEX_NONE);

		if (!FunctionNames.IsValidIndex(FunctionIndex)) {
			continue;
		}

		const FString& FunctionName = FunctionNames[FunctionIndex];

		/* A sequence compiles into nothing: its branches are flattened into one run and the branch
		 * table keeps no record of where one ended and the next began. The node the editor shows
		 * for it would sit in the chain with every pin but the first unused, so execution chains
		 * straight through instead. */
		if (FunctionName.StartsWith(TEXT("FRigVMFunction_Sequence::"))) {
			continue;
		}

		const FRigVMFunction* Function = Registry.FindFunction(*FunctionName);

		FNode Node;
		Node.Instruction = Index;
		Node.Function = Function;

		const TArray<FUObjectJsonValueExport> Arguments = Instruction.Has(TEXT("Arguments"))
			? Instruction.GetArray(TEXT("Arguments"))
			: TArray<FUObjectJsonValueExport>();

		for (const FUObjectJsonValueExport& Argument : Arguments) {
			Node.Operands.Add(TPair<int32, int32>(
				Argument.GetInteger(TEXT("MemoryType"), INDEX_NONE),
				Argument.GetInteger(TEXT("RegisterIndex"), INDEX_NONE)
			));
		}

		/* A rig built against a plugin this project doesn't have, or a unit an engine this old
		 * never had, is a node that cannot be made rather than one to guess at, unless a redirect
		 * names a rig function to call in its place */
		if (Function == nullptr && !RedirectMissingUnit(FunctionName, Node)) {
			Stats.MissingFunctions.AddUnique(FunctionName);

			continue;
		}

		if (Function != nullptr) {
			/* The operands are the function's arguments in its own order, which is what turns a
			 * register back into the pin it was made for */
			const TArray<FRigVMFunctionArgument>& FunctionArguments = Function->GetArguments();

			/* The registry's argument list doesn't say which way an argument goes, so the direction
			 * comes from where it is actually declared: the unit struct's own property markup, or the
			 * dispatch's argument infos. An IO pin writes its register the same way an output does. */
			auto IsOutputArgument = [Function](const FString& ArgumentName) -> bool {
				if (Function->Struct != nullptr) {
					if (const FProperty* Property = Function->Struct->FindPropertyByName(*ArgumentName)) {
						return Property->HasMetaData(TEXT("Output"));
					}

					return false;
				}

				if (Function->Factory != nullptr) {
					for (const FDispatchArgument& Info : GetFactoryArgumentInfos(Function->Factory)) {
						if (Info.Name.ToString() == ArgumentName) {
							return Info.Direction == ERigVMPinDirection::Output || Info.Direction == ERigVMPinDirection::IO;
						}
					}
				}

				return false;
			};

			if (FunctionArguments.Num() == Node.Operands.Num()) {
				for (const FRigVMFunctionArgument& Argument : FunctionArguments) {
					Node.Arguments.Add(Argument.Name);
					Node.ArgumentIsOutput.Add(IsOutputArgument(Argument.Name));
				}
			} else if (Function->Factory != nullptr) {
				/* A dispatch that takes as many operands as it was given values. The registry's own
				 * labelling of these is written for the runtime's handle layout, which carries one
				 * entry the serialized operands don't, and spells element pins with an underscore
				 * where the pin path takes a dot: both together put every value on a pin that doesn't
				 * exist. The shapes are the dispatch's own, so they are spelled out here instead. */
				const int32 OperandCount = Node.Operands.Num();

				if (FunctionName.Contains(TEXT("RigVMDispatch_ArrayMake"))) {
					/* Every element in authoring order, then the array they make */
					for (int32 OperandIndex = 0; OperandIndex < OperandCount - 1; ++OperandIndex) {
						Node.Arguments.Add(FString::Printf(TEXT("Values.%d"), OperandIndex));
						Node.ArgumentIsOutput.Add(false);
					}

					Node.Arguments.Add(TEXT("Array"));
					Node.ArgumentIsOutput.Add(true);
				} else if (FunctionName.Contains(TEXT("RigVMDispatch_Select"))) {
					/* The index, one value per case, and the value picked out */
					Node.Arguments.Add(TEXT("Index"));
					Node.ArgumentIsOutput.Add(false);

					for (int32 OperandIndex = 1; OperandIndex < OperandCount - 1; ++OperandIndex) {
						Node.Arguments.Add(FString::Printf(TEXT("Values.%d"), OperandIndex - 1));
						Node.ArgumentIsOutput.Add(false);
					}

					Node.Arguments.Add(TEXT("Result"));
					Node.ArgumentIsOutput.Add(true);
				} else {
					for (int32 OperandIndex = 0; OperandIndex < OperandCount; ++OperandIndex) {
						const FString ArgumentName = GetFunctionArgumentName(Function, OperandIndex, OperandCount).ToString();

						Node.Arguments.Add(ArgumentName);
						Node.ArgumentIsOutput.Add(IsOutputArgument(ArgumentName));
					}
				}
			} else {
				/* The same node, with pins the game's engine gave it and this one didn't.
				 *
				 * The operands are still in the order the node declares them, so all that is missing is
				 * where the extra ones sit. Reading a register's own name back tells whether an operand
				 * lines up with the argument it was handed, which is enough to look for the alignment
				 * that agrees with the most of them: everything before and after the extra pin then
				 * lands on the pin it belongs to, links included. */
				Stats.MismatchedFunctions.AddUnique(FunctionName);

				const int32 Extra = Node.Operands.Num() - FunctionArguments.Num();

				TArray<int32> Alignment;
				int32 BestScore = -1;

				auto ScoreAlignment = [this, &Node, &FunctionArguments](const int32 SkipAt) -> TPair<int32, TArray<int32>> {
					TArray<int32> Mapping;
					Mapping.Reserve(Node.Operands.Num());

					int32 Score = 0;
					int32 ArgumentIndex = 0;

					for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
						if (OperandIndex == SkipAt || !FunctionArguments.IsValidIndex(ArgumentIndex)) {
							Mapping.Add(INDEX_NONE);

							continue;
						}

						Mapping.Add(ArgumentIndex);

						const FRegister* Register = FindRegister(Node.Operands[OperandIndex].Key, Node.Operands[OperandIndex].Value);

						FString OwnerName;

						if (Register != nullptr && SplitRegisterName(Register->Name, FunctionArguments[ArgumentIndex].Name, OwnerName)) {
							Score++;
						}

						ArgumentIndex++;
					}

					return TPair<int32, TArray<int32>>(Score, Mapping);
				};

				/* Only one pin's worth of difference can be placed this way. More than that and the
				 * operands are read off their own registers instead, which leaves the linked ones out. */
				if (Extra == 1) {
					for (int32 SkipAt = 0; SkipAt < Node.Operands.Num(); ++SkipAt) {
						TPair<int32, TArray<int32>> Scored = ScoreAlignment(SkipAt);

						if (Scored.Key > BestScore) {
							BestScore = Scored.Key;
							Alignment = Scored.Value;
						}
					}
				}

				for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
					int32 ArgumentIndex = INDEX_NONE;

					if (BestScore > 0 && Alignment.IsValidIndex(OperandIndex)) {
						ArgumentIndex = Alignment[OperandIndex];
					} else {
						/* No alignment to go on: the operand is whatever pin its own register is named
						 * after, and one this version doesn't declare has nowhere to land */
						const FRegister* Register = FindRegister(Node.Operands[OperandIndex].Key, Node.Operands[OperandIndex].Value);

						FString RegisterNode;
						FString RegisterPin;

						if (Register != nullptr && SplitRegisterTail(Register->Name, RegisterNode, RegisterPin)) {
							ArgumentIndex = FunctionArguments.IndexOfByPredicate([&RegisterPin](const FRigVMFunctionArgument& Candidate) {
								return RegisterPin.Equals(Candidate.Name, ESearchCase::CaseSensitive);
							});
						}
					}

					if (ArgumentIndex == INDEX_NONE) {
						Stats.DroppedPins++;

						Node.Arguments.Add(FString());
						Node.ArgumentIsOutput.Add(false);

						continue;
					}

					Node.Arguments.Add(FunctionArguments[ArgumentIndex].Name);
					Node.ArgumentIsOutput.Add(IsOutputArgument(FunctionArguments[ArgumentIndex].Name));
				}
			}

		}

		/* The node is whichever one the registers are named after. An output is only ever named
		 * after the pin that writes it, so it is asked first; an input that nothing is linked into
		 * has a register of its own too, and a literal is the last word because the compiler shares
		 * one between every pin that was authored with the same value. */
		FString NodeName;

		for (int32 Pass = 0; Pass < 3 && NodeName.IsEmpty(); ++Pass) {
			for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
				const int32 MemoryType = Node.Operands[OperandIndex].Key;
				const bool bIsLiteral = MemoryType == MemoryTypeLiteral;

				/* Inputs only name the node when nothing else shares the register */
				if (Pass == 1 && MemoryType == MemoryTypeWork && !Node.ArgumentIsOutput[OperandIndex]) {
					if (const int32* Uses = WorkRegisterUses.Find(Node.Operands[OperandIndex].Value)) {
						if (*Uses > 1) continue;
					}
				}

				/* An argument is only ever const or mutable here: what the graph calls an IO pin
				 * is a mutable one, and is written the same way an output is */
				const bool bIsOutput = Node.ArgumentIsOutput[OperandIndex];

				if (Pass == 0 && (bIsLiteral || !bIsOutput)) continue;
				if (Pass == 1 && bIsLiteral) continue;
				if (Pass == 2 && !bIsLiteral) continue;

				const FRegister* Register = FindRegister(MemoryType, Node.Operands[OperandIndex].Value);
				if (Register == nullptr) continue;

				if (SplitRegisterName(Register->Name, Node.Arguments[OperandIndex], NodeName)) {
					break;
				}
			}
		}

		if (NodeName.IsEmpty()) {
			FString StructName = FunctionName;
			StructName.Split(TEXT("::"), &StructName, nullptr);

			NodeName = FString::Printf(TEXT("%s_%d"), *StructName, Index);
		}

		/* Two graphs compiled into the same VM can each hold a node of the same name */
		FString UniqueName = NodeName;

		for (int32 Suffix = 1; NodeNames.Contains(UniqueName); ++Suffix) {
			UniqueName = FString::Printf(TEXT("%s_%d"), *NodeName, Suffix);
		}

		NodeNames.Add(UniqueName);

		Node.Name = UniqueName;
		Node.DerivedName = NodeName;

		const int32 NodeIndex = Nodes.Add(Node);
		InstructionToNode.Add(Index, NodeIndex);
	}

	ClaimRegisters();
}

void FRigVMGraphReconstruction::ClaimRegisters() {
	/* How many nodes read or write each work register: a register named after an unlinked input
	 * only its own node touches, and one several instructions share is a value travelling between
	 * them whatever its name says */
	TMap<int32, TSet<int32>> RegisterUsers;

	for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
		for (const TPair<int32, int32>& Operand : Nodes[NodeIndex].Operands) {
			if (Operand.Key != MemoryTypeWork) continue;

			RegisterUsers.FindOrAdd(Operand.Value).Add(NodeIndex);
		}
	}

	/* Every register is named after one pin, and every other pin reading it is linked to that one.
	 *
	 * Written pins go first. Two nodes either side of a link often name the pin the same way, a
	 * spline reaching a node that reads one being the case that shows up, and letting whichever of
	 * them was compiled first take the register names it after the pin that reads it: the link is
	 * then built from the reader to the writer, which the graph refuses. The pin that writes a
	 * register is the one it belongs to, so it is asked before anything that only reads. */
	for (int32 Pass = 0; Pass < 2; ++Pass) {
		for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
			FNode& Node = Nodes[NodeIndex];

			for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
				if (!Node.Arguments.IsValidIndex(OperandIndex)) continue;

				const bool bIsOutput = Node.ArgumentIsOutput[OperandIndex];

				if (Pass == 0 && !bIsOutput) continue;
				if (Pass == 1 && bIsOutput) continue;

				/* An input pin only owns a register nothing else touches. A shared one is another
				 * node's value on its way in, however this node's pin happens to be named. */
				if (Pass == 1 && Node.Operands[OperandIndex].Key == MemoryTypeWork) {
					if (const TSet<int32>* Users = RegisterUsers.Find(Node.Operands[OperandIndex].Value)) {
						if (Users->Num() > 1) continue;
					}
				}

				FRegister* Register = FindRegister(Node.Operands[OperandIndex].Key, Node.Operands[OperandIndex].Value);

				if (Register == nullptr || Register->Owner != INDEX_NONE) continue;

				FString OwnerName;

				if (SplitRegisterName(Register->Name, Node.Arguments[OperandIndex], OwnerName) && OwnerName == Node.DerivedName) {
					Register->Owner = NodeIndex;
					Register->OwnerPin = Node.Arguments[OperandIndex];
				}
			}
		}
	}

	/* What is left over is a value whose register is named after something that no longer exists:
	 * a local variable of a collapsed graph, or a pin of a node whose name came out differently.
	 * The name cannot say whose it is, but the direction still can: the node that writes it is
	 * where the value comes from, and every reader belongs linked to that pin. */
	for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
		FNode& Node = Nodes[NodeIndex];

		for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
			if (!Node.Arguments.IsValidIndex(OperandIndex)) continue;
			if (!Node.ArgumentIsOutput[OperandIndex]) continue;
			if (IsEmptyOf(Node.Arguments[OperandIndex])) continue;
			if (Node.Operands[OperandIndex].Key != MemoryTypeWork) continue;

			FRegister* Register = FindRegister(MemoryTypeWork, Node.Operands[OperandIndex].Value);

			if (Register == nullptr || Register->Owner != INDEX_NONE) continue;

			Register->Owner = NodeIndex;
			Register->OwnerPin = Node.Arguments[OperandIndex];
		}
	}
}

void FRigVMGraphReconstruction::CreateNodes() {
	const auto& Registry = GetRigVMRegistry();

	for (int32 Index = 0; Index < Nodes.Num(); ++Index) {
		FNode& Node = Nodes[Index];

		/* Laid out in the order the VM runs them, which is the only order a cooked rig still has */
		const FVector2D Position(400.0f * static_cast<float>(Index / 12), 260.0f * static_cast<float>(Index % 12));

		if (Node.Redirected != nullptr) {
			/* The definition names its own host, the generated class of the rig that holds it, so
			 * one in another rig is placed the same way as one in this rig's own library (the rig
			 * blueprint itself is not a function host). A function another rig keeps private is
			 * refused here: it has to be public to be called from outside. */
			Node.Node = Controller->AddFunctionReferenceNode(Node.Redirected, Position, Node.Name, false, false);

			if (Node.Node == nullptr) {
				UE_LOG(LogReflection, Warning, TEXT("couldn't place %s from %s in place of \"%s\"; a function called from another rig has to be public"),
					*Node.Redirected->GetName(), *Node.Redirected->GetPackage()->GetName(), *Node.Name);
			}
		} else if (Node.Function->Struct != nullptr) {
			FString MethodName = Node.Function->Name;
			MethodName.Split(TEXT("::"), nullptr, &MethodName);

			Node.Node = Controller->AddUnitNode(
				Node.Function->Struct,
				MethodName.IsEmpty() ? FName(TEXT("Execute")) : FName(*MethodName),
				Position,
				Node.Name,
				false,
				false
			);
		} else if (Node.Function->Factory != nullptr) {
			Node.Node = Controller->AddTemplateNode(
				Node.Function->Factory->GetTemplateNotation(),
				Position,
				Node.Name,
				false,
				false
			);
		}

		if (Node.Node == nullptr) {
			Stats.FailedNodes++;

			continue;
		}

		Stats.Nodes++;

		/* A dispatch node comes in as the template it is, with its pins still wildcards. The
		 * function the instruction named is one resolution of that template, and its argument
		 * types are what the pins were resolved to when the rig was compiled. */
		if (Node.Function != nullptr && Node.Function->Factory != nullptr) {
			const TArray<FRigVMFunctionArgument>& Arguments = Node.Function->GetArguments();
			const TArray<TRigVMTypeIndex>& TypeIndices = Node.Function->GetArgumentTypeIndices();

			for (int32 ArgumentIndex = 0; ArgumentIndex < Arguments.Num(); ++ArgumentIndex) {
				if (!TypeIndices.IsValidIndex(ArgumentIndex)) continue;

				URigVMPin* Pin = Node.Node->FindPin(Arguments[ArgumentIndex].Name);

				if (Pin == nullptr || !Pin->IsWildCard()) continue;

				Controller->ResolveWildCardPin(Pin, Registry.GetType(TypeIndices[ArgumentIndex]), false, false);
			}
		}

		/* A node that takes as many values as it was given, an array made out of its elements being
		 * the one this reaches, names each operand for an element of an array pin. Those elements
		 * only exist once the pin has been grown to hold them, and until it has there is nothing
		 * for all but the first of them to link to. */
		TMap<FString, int32> ArraySizes;

		for (const FString& Argument : Node.Arguments) {
			FString ArrayPinName;
			FString ElementIndex;

			if (!Argument.Split(TEXT("."), &ArrayPinName, &ElementIndex, ESearchCase::CaseSensitive, ESearchDir::FromEnd)) continue;
			if (!ElementIndex.IsNumeric()) continue;

			int32& Size = ArraySizes.FindOrAdd(ArrayPinName);
			Size = FMath::Max(Size, FCString::Atoi(*ElementIndex) + 1);
		}

		for (const TPair<FString, int32>& ArraySize : ArraySizes) {
			{
				const URigVMPin* ArrayPin = Node.Node->FindPin(ArraySize.Key);
				if (ArrayPin != nullptr && ArrayPin->IsArray()
					&& (ArrayPin->GetDirection() != ERigVMPinDirection::Output || HasFixedSize(ArrayPin, 0))) {
					Controller->SetArrayPinSize(ArrayPin->GetPinPath(), ArraySize.Value, FString(), false, false);
				}
			}
		}
	}
}

bool FRigVMGraphReconstruction::SetPinDefault(URigVMPin* Pin, const TSharedPtr<FJsonValue>& Value) {
	if (Pin == nullptr || !Value.IsValid() || Value->IsNull()) {
		return false;
	}

	if (Value->Type == EJson::Array) {
		if (!Pin->IsArray() || (Pin->GetDirection() == ERigVMPinDirection::Output && !HasFixedSize(Pin, 0))) return false;

		const TArray<TSharedPtr<FJsonValue>>& Elements = Value->AsArray();

		/* SetArrayPinSize says whether it added or removed anything, so an array already the right
		 * size, a one element list on a pin that starts with one being the usual case, reads as a
		 * failure: only an array still the wrong size afterwards is one */
		if (!Controller->SetArrayPinSize(Pin->GetPinPath(), Elements.Num(), FString(), false, false) && Pin->GetSubPins().Num() != Elements.Num()) {
			return false;
		}

		bool bAny = false;

		for (int32 Index = 0; Index < Elements.Num(); ++Index) {
			if (URigVMPin* ElementPin = Pin->FindSubPin(FString::FromInt(Index))) {
				bAny |= SetPinDefault(ElementPin, Elements[Index]);
			}
		}

		return bAny;
	}

	if (Value->Type == EJson::Object) {
		const TSharedPtr<FJsonObject> Object = Value->AsObject();

		/* The maths types draw as one widget rather than a tree: a quaternion or a vector pin has
		 * no sub pins to walk, and the whole value has to arrive as one string. The struct itself
		 * knows how to read the json and how to write that string, so it does both. */
		if (Pin->GetSubPins().Num() == 0) {
			UScriptStruct* Struct = Cast<UScriptStruct>(Pin->GetCPPTypeObject());

			if (Struct == nullptr) {
				return false;
			}

			TArray<uint8> Memory;
			Memory.SetNumZeroed(Struct->GetStructureSize());

			Struct->InitializeStruct(Memory.GetData());

			PropertySerializer->DeserializeStruct(Struct, Object.ToSharedRef(), Memory.GetData());

			FString Exported;
			Struct->ExportText(Exported, Memory.GetData(), nullptr, nullptr, PPF_None, nullptr);

			Struct->DestroyStruct(Memory.GetData());

			if (Exported.IsEmpty() || Exported == TEXT("()")) {
				return false;
			}

			return RigSetPinDefault(Controller, Pin->GetPinPath(), Exported);
		}

		/* Walked pin first rather than field first: an exporter writes what it read off the struct,
		 * including the members that are cached rather than stored, and a pin that has no such
		 * field would refuse the value as a whole */
		bool bAny = false;

		for (URigVMPin* SubPin : Pin->GetSubPins()) {
			const TSharedPtr<FJsonValue> Field = Object->TryGetField(SubPin->GetName());

			if (Field.IsValid()) {
				bAny |= SetPinDefault(SubPin, Field);
			}
		}

		return bAny;
	}

	const FString DefaultValue = ToDefaultValue(Value, Pin);

	if (DefaultValue.IsEmpty()) {
		return false;
	}

	return RigSetPinDefault(Controller, Pin->GetPinPath(), DefaultValue);
}

void FRigVMGraphReconstruction::UpdateLayout() {
	const TArray<URigVMNode*> GraphNodes = Graph->GetNodes();

	/* Left to right: a node sits one column right of everything feeding it, so values flow the way
	 * the editor reads and the execution spine runs across the page */
	TMap<URigVMNode*, TArray<URigVMNode*>> Sources;
	TMap<URigVMNode*, int32> PendingSources;

	for (URigVMNode* Node : GraphNodes) {
		PendingSources.Add(Node, 0);
	}

	for (const URigVMLink* GraphLink : Graph->GetLinks()) {
		if (GraphLink->GetSourcePin() == nullptr || GraphLink->GetTargetPin() == nullptr) continue;

		URigVMNode* Source = GraphLink->GetSourcePin()->GetNode();
		URigVMNode* Target = GraphLink->GetTargetPin()->GetNode();

		if (Source == nullptr || Target == nullptr || Source == Target) continue;

		Sources.FindOrAdd(Target).AddUnique(Source);
	}

	for (const TPair<URigVMNode*, TArray<URigVMNode*>>& Pair : Sources) {
		PendingSources.FindOrAdd(Pair.Key) = Pair.Value.Num();
	}

	/* Longest path from the nodes nothing feeds, walked topologically */
	TMap<URigVMNode*, int32> Columns;

	TArray<URigVMNode*> Ready;

	for (URigVMNode* Node : GraphNodes) {
		if (PendingSources.FindChecked(Node) == 0) {
			Ready.Add(Node);
			Columns.Add(Node, 0);
		}
	}

	TMap<URigVMNode*, TArray<URigVMNode*>> Targets;

	for (const TPair<URigVMNode*, TArray<URigVMNode*>>& Pair : Sources) {
		for (URigVMNode* Source : Pair.Value) {
			Targets.FindOrAdd(Source).Add(Pair.Key);
		}
	}

	for (int32 Index = 0; Index < Ready.Num(); ++Index) {
		URigVMNode* Node = Ready[Index];

		if (const TArray<URigVMNode*>* NodeTargets = Targets.Find(Node)) {
			for (URigVMNode* Target : *NodeTargets) {
				Columns.FindOrAdd(Target) = FMath::Max(Columns.FindOrAdd(Target), Columns.FindChecked(Node) + 1);

				if (--PendingSources.FindChecked(Target) == 0) {
					Ready.Add(Target);
				}
			}
		}
	}

	/* Feeding forward puts every value node as far left as it can go, which for one with no inputs
	 * of its own is the far edge of the graph however deep its reader sits. The execution spine
	 * keeps the columns the walk gave it, and everything pure is pulled right instead until it
	 * meets its first reader, so a value sits beside the node that uses it. Walked in reverse
	 * order so a feeder of a feeder follows the node it was pulled toward. */
	for (int32 Index = Ready.Num() - 1; Index >= 0; --Index) {
		URigVMNode* Node = Ready[Index];

		if (Node->IsMutable()) continue;

		const TArray<URigVMNode*>* NodeTargets = Targets.Find(Node);

		if (NodeTargets == nullptr || NodeTargets->Num() == 0) continue;

		int32 Earliest = MAX_int32;

		for (URigVMNode* Target : *NodeTargets) {
			Earliest = FMath::Min(Earliest, Columns.FindOrAdd(Target));
		}

		if (Earliest != MAX_int32) {
			int32& Column = Columns.FindChecked(Node);
			Column = FMath::Max(Column, Earliest - 1);
		}
	}

	/* The graph refuses cyclic links, so anything not reached would only be a node with no links
	 * at all, which the loop above already seeded at column zero */

	/* Stack each column top down, in the order the sources sit so links cross less, leaving each
	 * node the room its pins take up */
	TMap<int32, TArray<URigVMNode*>> ByColumn;
	int32 LastColumn = 0;

	for (URigVMNode* Node : GraphNodes) {
		const int32 Column = Columns.Contains(Node) ? Columns.FindChecked(Node) : 0;

		ByColumn.FindOrAdd(Column).Add(Node);
		LastColumn = FMath::Max(LastColumn, Column);
	}

	TMap<URigVMNode*, float> Rows;

	for (int32 Column = 0; Column <= LastColumn; ++Column) {
		TArray<URigVMNode*>* ColumnNodes = ByColumn.Find(Column);
		if (ColumnNodes == nullptr) continue;

		/* Where a node's sources sit decides where it wants to be */
		ColumnNodes->StableSort([&Sources, &Rows](URigVMNode& A, URigVMNode& B) {
			auto Average = [&Sources, &Rows](URigVMNode& Node) -> float {
				const TArray<URigVMNode*>* NodeSources = Sources.Find(&Node);

				if (NodeSources == nullptr || NodeSources->Num() == 0) return 0.0f;

				float Sum = 0.0f;
				int32 Count = 0;

				for (URigVMNode* Source : *NodeSources) {
					if (const float* Row = Rows.Find(Source)) {
						Sum += *Row;
						Count++;
					}
				}

				return Count > 0 ? Sum / static_cast<float>(Count) : 0.0f;
			};

			return Average(A) < Average(B);
		});

		float Row = 0.0f;

		for (URigVMNode* Node : *ColumnNodes) {
			Controller->SetNodePosition(Node, FVector2D(480.0f * static_cast<float>(Column), Row), false, false, false);

			Rows.Add(Node, Row);

			/* The next node goes below everything this one draws */
			Row += 120.0f + 24.0f * static_cast<float>(Node->GetPins().Num());
		}
	}
}

void FRigVMGraphReconstruction::PromoteLocalVariables() {
	/* A register named after a local variable of a collapsed graph has one loose end left: the
	 * first node writing it reads whatever the local held, and the local no longer exists to be
	 * read. It comes back as a variable on the rig itself, so the pin gets its getter and the
	 * value has somewhere to live.
	 *
	 * Last of all because making the variable compiles the blueprint, and a compile is licensed
	 * to collect garbage: everything the reconstruction still wanted, the import's serializers
	 * included, has to be done needing it first. */
	struct FLoose {
		FString VariableName;
		URigVMPin* Pin = nullptr;
	};

	TArray<FLoose> LooseEnds;

	TMap<int32, int32> FirstToucher;

	for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
		FNode& Node = Nodes[NodeIndex];

		if (Node.Node == nullptr) continue;

		for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
			if (!Node.Arguments.IsValidIndex(OperandIndex)) continue;
			if (IsEmptyOf(Node.Arguments[OperandIndex])) continue;
			if (Node.Operands[OperandIndex].Key != MemoryTypeWork) continue;

			const int32 RegisterIndex = Node.Operands[OperandIndex].Value;

			const FRegister* Register = FindRegister(MemoryTypeWork, RegisterIndex);

			if (Register == nullptr || !Register->Name.StartsWith(TEXT("LocalVariable"))) continue;

			const int32* Existing = FirstToucher.Find(RegisterIndex);

			if (Existing != nullptr && Nodes[*Existing].Instruction <= Node.Instruction) continue;

			URigVMPin* Pin = Node.Node->FindPin(Node.Arguments[OperandIndex]);

			if (Pin == nullptr || Pin->GetDirection() != ERigVMPinDirection::IO) continue;
			if (Pin->GetSourceLinks(true).Num() > 0) continue;

			/* LocalVariable__SplineIK_offset_positions -> SplineIK_offset_positions */
			FString VariableName = Register->Name.RightChop(13);

			while (VariableName.StartsWith(TEXT("_"))) {
				VariableName = VariableName.RightChop(1);
			}

			if (VariableName.IsEmpty()) continue;

			FirstToucher.Add(RegisterIndex, NodeIndex);

			LooseEnds.Add({ VariableName, Pin });
		}
	}

	for (const FLoose& Loose : LooseEnds) {
		if (Loose.Pin->GetSourceLinks(true).Num() > 0) continue;

		const TArray<FRigVMGraphVariableDescription> Existing = Blueprint->GetMemberVariables();
		FName VariableName(*Loose.VariableName);

		const bool bExists = Existing.ContainsByPredicate([&Loose](const FRigVMGraphVariableDescription& Description) {
			return Description.Name.ToString() == Loose.VariableName;
		});

		if (!bExists) {
			/* The variable API wants the type spelled as an object path rather than as the CPP
			 * type the pin holds, and asserts on anything else it can't name */
			FString TypePath = Loose.Pin->GetCPPType();

			if (const UObject* TypeObject = Loose.Pin->GetCPPTypeObject()) {
				TypePath = TypeObject->GetPathName();

				if (Loose.Pin->IsArray()) {
					TypePath = FString::Printf(TEXT("TArray<%s>"), *TypePath);
				}
			}

			const FRigVMExternalVariable Variable = RigVMTypeUtils::ExternalVariableFromCPPTypePath(VariableName, TypePath, false, false);
			VariableName = FRigVMVariableAccess::Add(Blueprint, Variable, Loose.Pin->GetDefaultValue());
			if (VariableName.IsNone()) {
				continue;
			}
			// This rig can be a dependency of another asset whose deserialization is still in progress.
			CompileBlueprintGuarded(Blueprint, EBlueprintCompileOptions::SkipGarbageCollection);
		}

		const FVector2D Position = Loose.Pin->GetNode()->GetPosition() + FVector2D(-480.0f, 40.0f);

		URigVMNode* Getter = Controller->AddVariableNode(
			VariableName,
			Loose.Pin->GetCPPType(),
			Loose.Pin->GetCPPTypeObject(),
			true,
			FString(),
			Position,
			FString(),
			false,
			false
		);

		if (Getter == nullptr) continue;

		URigVMPin* ValuePin = Getter->FindPin(TEXT("Value"));

		if (ValuePin != nullptr && Controller->AddLink(ValuePin->GetPinPath(), Loose.Pin->GetPinPath(), false, false)) {
			Stats.Links++;
			Stats.VariableNodes++;
		} else {
			/* No variable node without its wire */
			Controller->RemoveNode(Getter, false, false);
		}
	}
}

void FRigVMGraphReconstruction::ConsolidateDefaults() {
	/* Defaults land on the leaf pin they were read for, but only what a pin stores on itself is
	 * saved: on load the editor rebuilds a pin's children from the parent's own string, and a
	 * parent that was never written empties every leaf under it. GetDefaultValue composes the
	 * whole value from the leaves, so writing that back onto the root is what makes it real. */
	for (const FNode& Node : Nodes) {
		if (Node.Node == nullptr) continue;

		for (URigVMPin* Pin : Node.Node->GetPins()) {
			if (Pin->GetDirection() == ERigVMPinDirection::Output || Pin->IsExecuteContext()) continue;
			if (Pin->GetSubPins().Num() == 0) continue;

			const FString Composed = Pin->GetDefaultValue();

			if (Composed.IsEmpty() || Composed == TEXT("()")) continue;

			RigSetPinDefault(Controller, Pin->GetPinPath(), Composed);
		}
	}
}

void FRigVMGraphReconstruction::ApplyDefaults() {
	for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
		FNode& Node = Nodes[NodeIndex];

		if (Node.Node == nullptr || (Node.Function == nullptr && Node.Redirected == nullptr)) continue;

		for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
			if (!Node.Arguments.IsValidIndex(OperandIndex)) continue;

			const int32 MemoryType = Node.Operands[OperandIndex].Key;

			/* A literal is the value the pin was authored with. A work register the node owns is
			 * one of its own inputs, and carries whatever the pin was left at. */
			if (MemoryType != MemoryTypeLiteral && MemoryType != MemoryTypeWork) continue;

			const FRegister* Register = FindRegister(MemoryType, Node.Operands[OperandIndex].Value);

			if (Register == nullptr || !Register->Value.IsValid()) continue;
			if (MemoryType == MemoryTypeWork && Register->Owner != NodeIndex) continue;

			URigVMPin* Pin = Node.Node->FindPin(Node.Arguments[OperandIndex]);

			/* A struct a rig function standing in for a unit takes member by member */
			if (Pin == nullptr && Node.Redirected != nullptr && Register->Value->Type == EJson::Object) {
				for (const TPair<FString, TSharedPtr<FJsonValue>>& Member : Register->Value->AsObject()->Values) {
					URigVMPin* MemberPin = Node.Node->FindPin(Member.Key);

					if (MemberPin != nullptr && MemberPin->GetDirection() != ERigVMPinDirection::Output && SetPinDefault(MemberPin, Member.Value)) {
						Stats.Defaults++;
					}
				}

				continue;
			}

			if (Pin == nullptr || Pin->GetDirection() == ERigVMPinDirection::Output) continue;

			if (SetPinDefault(Pin, Register->Value)) {
				Stats.Defaults++;
			}
		}
	}
}

URigVMPin* FRigVMGraphReconstruction::FindExecuteOutput(URigVMNode* Node, const FString& Label) {
	if (Node == nullptr) {
		return nullptr;
	}

	if (!Label.IsEmpty()) {
		if (URigVMPin* Pin = Node->FindPin(Label)) {
			if (Pin->IsExecuteContext()) {
				return Pin;
			}
		}
	}

	/* A node that runs a block of its own carries on through Completed rather than through the pin
	 * execution came in on */
	if (URigVMPin* Completed = Node->FindPin(TEXT("Completed"))) {
		if (Completed->IsExecuteContext()) {
			return Completed;
		}
	}

	URigVMPin* Fallback = nullptr;

	for (URigVMPin* Pin : Node->GetPins()) {
		if (!Pin->IsExecuteContext()) continue;

		if (Pin->GetDirection() == ERigVMPinDirection::Output) {
			return Pin;
		}

		if (Pin->GetDirection() == ERigVMPinDirection::IO && Fallback == nullptr) {
			Fallback = Pin;
		}
	}

	return Fallback;
}

URigVMPin* FRigVMGraphReconstruction::FindExecuteInput(URigVMNode* Node) {
	if (Node == nullptr) {
		return nullptr;
	}

	for (URigVMPin* Pin : Node->GetPins()) {
		if (!Pin->IsExecuteContext()) continue;

		if (Pin->GetDirection() == ERigVMPinDirection::Input || Pin->GetDirection() == ERigVMPinDirection::IO) {
			return Pin;
		}
	}

	return nullptr;
}

bool FRigVMGraphReconstruction::Link(const int32 SourceNode, const FString& SourcePin, const int32 TargetNode, const FString& TargetPin) {
	if (!Nodes.IsValidIndex(SourceNode) || !Nodes.IsValidIndex(TargetNode)) {
		return false;
	}

	URigVMNode* Source = Nodes[SourceNode].Node;
	URigVMNode* Target = Nodes[TargetNode].Node;

	if (Source == nullptr || Target == nullptr || Source == Target) {
		return false;
	}

	URigVMPin* OutputPin = FindNodePin(Source, SourcePin);
	URigVMPin* InputPin = FindNodePin(Target, TargetPin);

	if (OutputPin == nullptr || InputPin == nullptr) {
		return false;
	}

	/* Already linked, which happens when the same value reaches a pin twice: once as the register
	 * the instruction reads and once as the copy the compiler wrote to fill it */
	for (const URigVMLink* ExistingLink : InputPin->GetSourceLinks()) {
		if (ExistingLink->GetSourcePin() == OutputPin) {
			return false;
		}
	}

	if (Controller->AddLink(OutputPin->GetPinPath(), InputPin->GetPinPath(), false, false)) {
		Stats.Links++;

		return true;
	}

	/* Both ends can name a pin the same way, and a register only says which pins share a value
	 * rather than which way it flows. Refused one way round, the graph is asked the other. */
	if (Controller->AddLink(InputPin->GetPinPath(), OutputPin->GetPinPath(), false, false)) {
		Stats.Links++;

		return true;
	}

	/* A dispatch was resolved to the types the bytecode's function name declared, and that name is
	 * not always the truth: an export can carry one entry for every instantiation of the dispatch,
	 * bool arrays standing in for transform ones. The registers know better, so a template whose
	 * types refuse the link goes back to wildcards and takes its types from the link instead. */
	auto RetryUnresolved = [this, OutputPin, InputPin](URigVMNode* TemplateNode, const URigVMPin* TemplatePin, const URigVMPin* OtherPin) -> bool {
		if (Cast<URigVMTemplateNode>(TemplateNode) == nullptr) return false;
		if (TemplatePin->GetCPPType() == OtherPin->GetCPPType()) return false;

		if (!Controller->UnresolveTemplateNodes(TArray<URigVMNode*>{ TemplateNode }, false)) return false;

		if (Controller->AddLink(OutputPin->GetPinPath(), InputPin->GetPinPath(), false, false)) {
			Stats.Links++;

			return true;
		}

		return false;
	};

	if (RetryUnresolved(InputPin->GetNode(), InputPin, OutputPin)) return true;
	if (RetryUnresolved(OutputPin->GetNode(), OutputPin, InputPin)) return true;

	UE_LOG(LogReflection, Verbose, TEXT("\"%s\" wouldn't link to \"%s\""), *OutputPin->GetPinPath(), *InputPin->GetPinPath());

	Stats.FailedLinks++;

	return false;
}

FString FRigVMGraphReconstruction::GetExternalVariable(const int32 RegisterIndex) const {
	const TArray<FRigVMGraphVariableDescription> Variables = Blueprint->GetMemberVariables();

	if (!Variables.IsValidIndex(RegisterIndex)) {
		return FString();
	}

	return Variables[RegisterIndex].Name.ToString();
}

URigVMNode* FRigVMGraphReconstruction::FindOrAddVariableGetter(const FString& VariableName, const int32 ConsumerNode) {
	if (VariableName.IsEmpty()) {
		return nullptr;
	}

	/* One getter per node reading the variable rather than one shared by the whole graph: a shared
	 * getter feeding readers all over the page is that many links crossing everything between
	 * them, and a Get node costs nothing to repeat. Keyed per consumer so a node reading the same
	 * variable on two pins still only gets one. */
	const FString CacheKey = FString::Printf(TEXT("%s|%d"), *VariableName, ConsumerNode);

	if (URigVMNode** Existing = VariableGetters.Find(CacheKey)) {
		return *Existing;
	}

	const TArray<FRigVMGraphVariableDescription> Variables = Blueprint->GetMemberVariables();
	const FRigVMGraphVariableDescription* Variable = Variables.FindByPredicate([&VariableName](const FRigVMGraphVariableDescription& Description) {
		return Description.Name.ToString() == VariableName;
	});

	if (Variable == nullptr) {
		return nullptr;
	}

	URigVMNode* Getter = Controller->AddVariableNode(
		Variable->Name,
		Variable->CPPType,
		Variable->CPPTypeObject,
		true,
		FString(),
		FVector2D(-400.0f, 260.0f * static_cast<float>(VariableGetters.Num())),
		FString(),
		false,
		false
	);

	if (Getter != nullptr) {
		Stats.VariableNodes++;

		VariableGetters.Add(CacheKey, Getter);
	}

	return Getter;
}

void FRigVMGraphReconstruction::CreateLinks(const TArray<FUObjectJsonValueExport>& Instructions) {
	/* Whether the pin a register is named after puts a value into it, rather than only reading it */
	auto IsWrittenByOwner = [this](const FRegister* Register) {
		if (Register == nullptr || !Nodes.IsValidIndex(Register->Owner)) return false;

		const URigVMPin* Pin = FindNodePin(Nodes[Register->Owner].Node, Register->OwnerPin);

		return Pin != nullptr && (Pin->GetDirection() == ERigVMPinDirection::Output || Pin->GetDirection() == ERigVMPinDirection::IO);
	};

	/* A copy between two work registers says they hold the same value. When one side belongs to a
	 * pin and the other belongs to nothing, a local variable of a collapsed graph being what does
	 * that, the unowned side takes the owned side's pin: every reader then links to the value's
	 * real producer. Repeated until nothing changes, since copies chain through one another. */
	for (bool bChanged = true; bChanged;) {
		bChanged = false;

		for (const FUObjectJsonValueExport& Instruction : Instructions) {
			if (Instruction.GetInteger(TEXT("OpCode"), -1) != OpCodeCopy) continue;

			const FUObjectJsonValueExport Source = Instruction.GetObject(TEXT("Source"));
			const FUObjectJsonValueExport Target = Instruction.GetObject(TEXT("Target"));

			if (!Source.JsonObject.IsValid() || !Target.JsonObject.IsValid()) continue;

			/* Only whole values alias: a copy into part of a register is a link, made below */
			if (Source.GetInteger(TEXT("RegisterOffset"), NoRegisterOffset) != NoRegisterOffset) continue;
			if (Target.GetInteger(TEXT("RegisterOffset"), NoRegisterOffset) != NoRegisterOffset) continue;

			if (Source.GetInteger(TEXT("MemoryType"), INDEX_NONE) != MemoryTypeWork) continue;
			if (Target.GetInteger(TEXT("MemoryType"), INDEX_NONE) != MemoryTypeWork) continue;

			FRegister* SourceRegister = FindRegister(MemoryTypeWork, Source.GetInteger(TEXT("RegisterIndex"), INDEX_NONE));
			FRegister* TargetRegister = FindRegister(MemoryTypeWork, Target.GetInteger(TEXT("RegisterIndex"), INDEX_NONE));

			if (SourceRegister == nullptr || TargetRegister == nullptr) continue;

			if (SourceRegister->Owner != INDEX_NONE && TargetRegister->Owner == INDEX_NONE) {
				TargetRegister->Owner = SourceRegister->Owner;
				TargetRegister->OwnerPin = SourceRegister->OwnerPin;

				bChanged = true;
			} else if (TargetRegister->Owner != INDEX_NONE && SourceRegister->Owner == INDEX_NONE) {
				SourceRegister->Owner = TargetRegister->Owner;
				SourceRegister->OwnerPin = TargetRegister->OwnerPin;

				bChanged = true;
			}
		}
	}

	/* Outputs the compiler pointed straight at one of the rig's variables, the set node that took
	 * them having been folded away; made once the walk below is done, since each adds a node */
	TArray<TTuple<int32, FString, FString>> WrittenVariables;

	/* Data links: an operand naming a register some other node's pin owns is that pin reaching
	 * this one */
	for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
		FNode& Node = Nodes[NodeIndex];

		if (Node.Node == nullptr) continue;

		for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
			if (!Node.Arguments.IsValidIndex(OperandIndex)) continue;

			const int32 MemoryType = Node.Operands[OperandIndex].Key;
			const int32 RegisterIndex = Node.Operands[OperandIndex].Value;

			const FString PinName = Node.Arguments[OperandIndex];

			/* One of the rig's own variables, written straight from an output */
			if (MemoryType == MemoryTypeExternal) {
				{
					const URigVMPin* Written = FindNodePin(Node.Node, PinName);
					if (Written != nullptr && Written->GetDirection() == ERigVMPinDirection::Output) {
						WrittenVariables.Emplace(NodeIndex, PinName, GetExternalVariable(RegisterIndex));

						continue;
					}
				}
			}

			/* One of the rig's own variables, read straight into a pin */
			if (MemoryType == MemoryTypeExternal) {
				URigVMNode* Getter = FindOrAddVariableGetter(GetExternalVariable(RegisterIndex), NodeIndex);

				if (Getter == nullptr) continue;

				URigVMPin* ValuePin = Getter->FindPin(TEXT("Value"));
				URigVMPin* TargetPin = FindNodePin(Node.Node, PinName);

				if (ValuePin != nullptr && TargetPin != nullptr) {
					if (Controller->AddLink(ValuePin->GetPinPath(), TargetPin->GetPinPath(), false, false)) {
						Stats.Links++;
					} else {
						UE_LOG(LogReflection, Verbose, TEXT("\"%s\" wouldn't link to \"%s\""), *ValuePin->GetPinPath(), *TargetPin->GetPinPath());

						Stats.FailedLinks++;
					}
				}

				continue;
			}

			/* Work registers are wired below, in the order the VM touches them */
		}
	}

	for (const TTuple<int32, FString, FString>& Written : WrittenVariables) {
		const int32 WriterIndex = Written.Get<0>();
		const FString& VariableName = Written.Get<2>();

		const TArray<FRigVMGraphVariableDescription> Variables = Blueprint->GetMemberVariables();
		const FRigVMGraphVariableDescription* Variable = Variables.FindByPredicate([&VariableName](const FRigVMGraphVariableDescription& Description) {
			return Description.Name.ToString() == VariableName;
		});

		if (Variable == nullptr) continue;

		const int32 Instruction = Nodes[WriterIndex].Instruction;
		const FVector2D Position = Nodes[WriterIndex].Node->GetPosition() + FVector2D(200.0f, 0.0f);

		URigVMNode* Setter = Controller->AddVariableNode(Variable->Name, Variable->CPPType, Variable->CPPTypeObject, false, FString(), Position, FString(), false, false);
		if (Setter == nullptr) continue;

		Stats.VariableNodes++;

		FNode SetterNode;
		SetterNode.Instruction = Instruction;
		SetterNode.Name = Setter->GetName();
		SetterNode.Node = Setter;

		const int32 SetterIndex = Nodes.Add(SetterNode);
		SettersAfterInstruction.Add(Instruction, SetterIndex);

		Link(WriterIndex, Written.Get<1>(), SetterIndex, TEXT("Value"));
	}

	/* One register, several nodes: the value flows through them in the order the VM runs, each
	 * writer handing to whatever touches the register next. Wiring everything to a single owner
	 * instead loses that order: an array a SetNum sizes, a SetAtIndex fills and a reader consumes
	 * would show all three hanging off the first node. */
	struct FToucher {
		int32 Instruction = INDEX_NONE;
		int32 Node = INDEX_NONE;

		FString Pin;
	};

	TMap<int32, TArray<FToucher>> Touchers;

	for (int32 NodeIndex = 0; NodeIndex < Nodes.Num(); ++NodeIndex) {
		FNode& Node = Nodes[NodeIndex];

		if (Node.Node == nullptr) continue;

		for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
			if (!Node.Arguments.IsValidIndex(OperandIndex)) continue;
			if (IsEmptyOf(Node.Arguments[OperandIndex])) continue;
			if (Node.Operands[OperandIndex].Key != MemoryTypeWork) continue;

			Touchers.FindOrAdd(Node.Operands[OperandIndex].Value).Add({ Node.Instruction, NodeIndex, Node.Arguments[OperandIndex] });
		}
	}

	for (TPair<int32, TArray<FToucher>>& Pair : Touchers) {
		Pair.Value.Sort([](const FToucher& A, const FToucher& B) {
			return A.Instruction < B.Instruction;
		});

		const FRegister* Register = FindRegister(MemoryTypeWork, Pair.Key);

		int32 LastWriterNode = INDEX_NONE;
		FString LastWriterPin;

		for (const FToucher& Toucher : Pair.Value) {
			URigVMNode* TouchingNode = Nodes[Toucher.Node].Node;
			if (TouchingNode == nullptr) continue;

			const URigVMPin* Pin = FindNodePin(TouchingNode, Toucher.Pin);
			if (Pin == nullptr) continue;

			const ERigVMPinDirection Direction = Pin->GetDirection();
			const bool bReads = Direction == ERigVMPinDirection::Input || Direction == ERigVMPinDirection::IO;
			const bool bWrites = Direction == ERigVMPinDirection::Output || Direction == ERigVMPinDirection::IO;

			if (bReads) {
				if (LastWriterNode != INDEX_NONE && LastWriterNode != Toucher.Node) {
					Link(LastWriterNode, LastWriterPin, Toucher.Node, Toucher.Pin);
				} else if (LastWriterNode == INDEX_NONE && IsWrittenByOwner(Register) && Register->Owner != Toucher.Node) {
					/* Read before any writer has run, a loop carrying a value back being what does
					 * that: the register's owner is the best that can be said about the source */
					Link(Register->Owner, Register->OwnerPin, Toucher.Node, Toucher.Pin);
				}
			}

			if (bWrites) {
				LastWriterNode = Toucher.Node;
				LastWriterPin = Toucher.Pin;
			}
		}
	}

	/* A constant copied whole into a register no pin owns, the argument a function call hands its
	 * body being what does that, is carried by that register: the body's copies out of it, one
	 * member at a time when the argument is a struct, read that constant rather than nothing */
	TMap<int32, TSharedPtr<FJsonValue>> CarriedValues;


	/* Copies are what the compiler writes where a register cannot be shared: between two pins of
	 * types that don't match, and in and out of the rig's variables */
	for (int32 Index = 0; Index < Instructions.Num(); ++Index) {
		const FUObjectJsonValueExport& Instruction = Instructions[Index];

		if (Instruction.GetInteger(TEXT("OpCode"), -1) != OpCodeCopy) continue;

		const FUObjectJsonValueExport Source = Instruction.GetObject(TEXT("Source"));
		const FUObjectJsonValueExport Target = Instruction.GetObject(TEXT("Target"));

		if (!Source.JsonObject.IsValid() || !Target.JsonObject.IsValid()) continue;

		const int32 SourceMemory = Source.GetInteger(TEXT("MemoryType"), INDEX_NONE);
		const int32 TargetMemory = Target.GetInteger(TEXT("MemoryType"), INDEX_NONE);

		const int32 SourceIndex = Source.GetInteger(TEXT("RegisterIndex"), INDEX_NONE);
		const int32 TargetIndex = Target.GetInteger(TEXT("RegisterIndex"), INDEX_NONE);

		const FRegister* SourceRegister = FindRegister(SourceMemory, SourceIndex);
		const FRegister* TargetRegister = FindRegister(TargetMemory, TargetIndex);

		/* A copy in or out of part of a register is one field of a struct being filled in rather
		 * than the whole of it: the pin it reaches is the sub pin that field belongs to, which the
		 * memory's own list of property paths names. */
		const FString SourceSegment = GetSegmentPath(SourceMemory, Source.GetInteger(TEXT("RegisterOffset"), NoRegisterOffset));
		const FString TargetSegment = GetSegmentPath(TargetMemory, Target.GetInteger(TEXT("RegisterOffset"), NoRegisterOffset));

		auto WithSegment = [](const FString& PinName, const FString& Segment) {
			return Segment.IsEmpty() ? PinName : PinName + TEXT(".") + Segment;
		};

		/* Written into one of the rig's variables: a set node, which the execution below picks up
		 * along with everything else at this instruction */
		if (TargetMemory == MemoryTypeExternal) {
			if (SourceRegister == nullptr || SourceRegister->Owner == INDEX_NONE) continue;

			const FString VariableName = GetExternalVariable(TargetIndex);
			const TArray<FRigVMGraphVariableDescription> Variables = Blueprint->GetMemberVariables();

			const FRigVMGraphVariableDescription* Variable = Variables.FindByPredicate([&VariableName](const FRigVMGraphVariableDescription& Description) {
				return Description.Name.ToString() == VariableName;
			});

			if (Variable == nullptr) continue;

			URigVMNode* Setter = Controller->AddVariableNode(
				Variable->Name,
				Variable->CPPType,
				Variable->CPPTypeObject,
				false,
				FString(),
				FVector2D(400.0f * static_cast<float>(Index / 12), 260.0f * static_cast<float>(Index % 12)),
				FString(),
				false,
				false
			);

			if (Setter == nullptr) continue;

			Stats.VariableNodes++;

			FNode SetterNode;
			SetterNode.Instruction = Index;
			SetterNode.Name = Setter->GetName();
			SetterNode.Node = Setter;

			const int32 SetterIndex = Nodes.Add(SetterNode);
			InstructionToNode.Add(Index, SetterIndex);

			Link(SourceRegister->Owner, WithSegment(SourceRegister->OwnerPin, SourceSegment), SetterIndex, TEXT("Value"));

			continue;
		}

		/* Read out of one of the rig's variables into a pin */
		if (SourceMemory == MemoryTypeExternal) {
			if (TargetRegister == nullptr || TargetRegister->Owner == INDEX_NONE) continue;

			URigVMNode* Getter = FindOrAddVariableGetter(GetExternalVariable(SourceIndex), TargetRegister->Owner);

			if (Getter == nullptr) continue;

			URigVMPin* ValuePin = Getter->FindPin(TEXT("Value"));
			URigVMPin* TargetPin = Nodes[TargetRegister->Owner].Node != nullptr
				? FindNodePin(Nodes[TargetRegister->Owner].Node, WithSegment(TargetRegister->OwnerPin, TargetSegment))
				: nullptr;

			if (ValuePin != nullptr && TargetPin != nullptr) {
				if (Controller->AddLink(ValuePin->GetPinPath(), TargetPin->GetPinPath(), false, false)) {
					Stats.Links++;
				} else {
					UE_LOG(LogReflection, Verbose, TEXT("\"%s\" wouldn't link to \"%s\""), *ValuePin->GetPinPath(), *TargetPin->GetPinPath());

					Stats.FailedLinks++;
				}
			}

			continue;
		}

		/* A literal copied into a pin is that pin's own value rather than anything linked. A copy
		 * out of part of the literal carries one field, the source segment naming which: a rig's
		 * own struct copied member by member into a node's pins is what these look like, and the
		 * segment is what maps the struct's field names onto the pin's. */
		const TSharedPtr<FJsonValue>* Carried = SourceMemory == MemoryTypeWork && !IsWrittenByOwner(SourceRegister)
			? CarriedValues.Find(SourceIndex)
			: nullptr;

		if (SourceMemory == MemoryTypeLiteral || Carried != nullptr) {
			TSharedPtr<FJsonValue> SourceValue = Carried != nullptr ? *Carried : SourceRegister != nullptr ? SourceRegister->Value : nullptr;

			if (!SourceValue.IsValid()) continue;

			if (!SourceSegment.IsEmpty()) {
				SourceValue = ResolveJsonSegment(SourceValue, SourceSegment);
			}

			if (!SourceValue.IsValid()) continue;

			/* Kept for the register's other readers too when the pin it is named after only reads
			 * it: an argument several of a function's nodes take is claimed by one of them */
			if (TargetMemory == MemoryTypeWork && TargetSegment.IsEmpty() && !IsWrittenByOwner(TargetRegister)) {
				CarriedValues.Add(TargetIndex, SourceValue);
			}

			if (TargetRegister == nullptr || TargetRegister->Owner == INDEX_NONE) continue;

			URigVMNode* TargetNode = Nodes[TargetRegister->Owner].Node;

			if (TargetNode == nullptr) continue;

			if (SetPinDefault(FindNodePin(TargetNode, WithSegment(TargetRegister->OwnerPin, TargetSegment)), SourceValue)) {
				Stats.Defaults++;
			}

			continue;
		}

		if (SourceRegister == nullptr || TargetRegister == nullptr) continue;
		if (SourceRegister->Owner == INDEX_NONE || TargetRegister->Owner == INDEX_NONE) continue;

		Link(
			SourceRegister->Owner, WithSegment(SourceRegister->OwnerPin, SourceSegment),
			TargetRegister->Owner, WithSegment(TargetRegister->OwnerPin, TargetSegment)
		);
	}

	/* And a carried argument the body hands straight to its nodes, without a copy in between, is
	 * the value of every pin that reads it: nothing in the graph writes that register, so nothing
	 * links to those pins either. A function called once per bone, with the bone, its offset and a
	 * radius as arguments, is how this looks. */
	for (FNode& Node : Nodes) {
		if (Node.Node == nullptr) continue;

		for (int32 OperandIndex = 0; OperandIndex < Node.Operands.Num(); ++OperandIndex) {
			if (!Node.Arguments.IsValidIndex(OperandIndex) || IsEmptyOf(Node.Arguments[OperandIndex])) continue;
			if (Node.Operands[OperandIndex].Key != MemoryTypeWork) continue;

			const FRegister* Register = FindRegister(MemoryTypeWork, Node.Operands[OperandIndex].Value);
			if (Register == nullptr || IsWrittenByOwner(Register)) continue;

			const TSharedPtr<FJsonValue>* Carried = CarriedValues.Find(Node.Operands[OperandIndex].Value);
			if (Carried == nullptr) continue;

			URigVMPin* Pin = FindNodePin(Node.Node, Node.Arguments[OperandIndex]);
			if (Pin == nullptr || Pin->GetDirection() == ERigVMPinDirection::Output || Pin->GetSourceLinks(true).Num() > 0) continue;

			if (SetPinDefault(Pin, *Carried)) {
				Stats.Defaults++;
			}
		}
	}
}

void FRigVMGraphReconstruction::CreateExecution(const TArray<FUObjectJsonValueExport>& Instructions, const TArray<FUObjectJsonValueExport>& BranchInfos,
	const TArray<int32>& EntryInstructions) {
	TArray<FBlock> Blocks;

	/* The branch table says which instructions run from which pin of a control flow node. The
	 * instruction it names is the jump the compiler wrote, and the node it belongs to is the one
	 * that ran just before it. */
	for (const FUObjectJsonValueExport& BranchInfo : BranchInfos) {
		FBlock Block;
		Block.First = BranchInfo.GetInteger(TEXT("FirstInstruction"), INDEX_NONE);
		Block.Last = BranchInfo.GetInteger(TEXT("LastInstruction"), INDEX_NONE);
		Block.Label = BranchInfo.Has(TEXT("Label")) ? BranchInfo.GetString(TEXT("Label")) : FString();

		/* An argument index means the block is a value the node asks for when it needs it,
		 * rather than a run of execution hanging off one of its pins */
		Block.bLazy = BranchInfo.GetInteger(TEXT("ArgumentIndex"), INDEX_NONE) >= 0;

		const int32 Instruction = BranchInfo.GetInteger(TEXT("InstructionIndex"), INDEX_NONE);

		for (int32 Index = Instruction; Index >= 0; --Index) {
			if (InstructionToNode.Contains(Index)) {
				Block.Owner = Index;

				break;
			}
		}

		if (Block.First <= Block.Last && Block.First != INDEX_NONE) {
			Blocks.Add(Block);
		}
	}

	/* Everything a lazily run block holds is a value computed on demand, so it is left out of the
	 * execution rather than chained into whatever ran around it */
	for (const FUObjectJsonValueExport& Instruction : Instructions) {
		if (Instruction.GetInteger(TEXT("OpCode"), -1) != OpCodeRunInstructions) continue;

		FBlock Block;
		Block.First = Instruction.GetInteger(TEXT("StartInstruction"), INDEX_NONE);
		Block.Last = Instruction.GetInteger(TEXT("EndInstruction"), INDEX_NONE);
		Block.bLazy = true;

		if (Block.First <= Block.Last && Block.First != INDEX_NONE) {
			Blocks.Add(Block);
		}
	}

	/* The innermost block an instruction sits in is the one that runs it */
	auto FindBlock = [&Blocks](const int32 Instruction) -> const FBlock* {
		const FBlock* Innermost = nullptr;

		for (const FBlock& Block : Blocks) {
			if (Instruction < Block.First || Instruction > Block.Last) continue;

			if (Innermost == nullptr || (Block.Last - Block.First) < (Innermost->Last - Innermost->First)) {
				Innermost = &Block;
			}
		}

		return Innermost;
	};

	/* Chained per block, in the order the VM runs them: the first node of a block hangs off the pin
	 * the block belongs to, and everything after it off the node before it */
	TMap<const FBlock*, int32> Previous;
	TMap<FString, int32> RootPrevious;

	TArray<int32> SortedInstructions;
	InstructionToNode.GetKeys(SortedInstructions);
	for (const TPair<int32, int32>& Setter : SettersAfterInstruction) SortedInstructions.AddUnique(Setter.Key);
	SortedInstructions.Sort();

	/* Each instruction's own node, then any setter that stands in for its writing a variable */
	TArray<TPair<int32, int32>> Order;
	for (const int32 Instruction : SortedInstructions) {
		if (const int32* Own = InstructionToNode.Find(Instruction)) Order.Emplace(Instruction, *Own);

		TArray<int32> Setters;
		SettersAfterInstruction.MultiFind(Instruction, Setters, true);
		for (const int32 Setter : Setters) Order.Emplace(Instruction, Setter);
	}

	for (const TPair<int32, int32>& Step : Order) {
		const int32 Instruction = Step.Key;
		const int32 NodeIndex = Step.Value;

		URigVMNode* Node = Nodes[NodeIndex].Node;

		if (Node == nullptr) continue;

		/* An event is only ever a source: execution starts at it rather than reaching it. A node
		 * with neither end is a value the graph reads on its way past, and is left out. */
		const bool bTakesExecution = FindExecuteInput(Node) != nullptr;
		const bool bPassesExecution = FindExecuteOutput(Node, FString()) != nullptr;

		if (!bTakesExecution && !bPassesExecution) continue;

		const FBlock* Block = FindBlock(Instruction);

		if (Block != nullptr && Block->bLazy) continue;

		int32 PreviousNode = INDEX_NONE;

		if (Block != nullptr) {
			if (const int32* Found = Previous.Find(Block)) {
				PreviousNode = *Found;
			}
		} else {
			/* An entry starts its own chain rather than carrying on from the run before it. A setter
			 * sharing the entry's instruction carries on from the entry's own node. */
			const bool bInstructionsOwnNode = InstructionToNode.Contains(Instruction) && InstructionToNode[Instruction] == NodeIndex;

			if (EntryInstructions.Contains(Instruction) && bInstructionsOwnNode) {
				RootPrevious.Remove(TEXT("Root"));
			} else if (const int32* Found = RootPrevious.Find(TEXT("Root"))) {
				PreviousNode = *Found;
			}
		}

		if (!bTakesExecution) {
			/* Nothing to link into, but execution carries on out of it */
		} else if (PreviousNode == INDEX_NONE && Block != nullptr && Block->Owner != INDEX_NONE) {
			/* The first node of a block runs from the pin the block was compiled from */
			if (const int32* OwnerNode = InstructionToNode.Find(Block->Owner)) {
				URigVMPin* OutputPin = FindExecuteOutput(Nodes[*OwnerNode].Node, Block->Label);
				URigVMPin* InputPin = FindExecuteInput(Node);

				if (OutputPin != nullptr && InputPin != nullptr) {
					if (Controller->AddLink(OutputPin->GetPinPath(), InputPin->GetPinPath(), false, false)) {
						Stats.Links++;
					} else {
						UE_LOG(LogReflection, Verbose, TEXT("\"%s\" wouldn't link to \"%s\""), *OutputPin->GetPinPath(), *InputPin->GetPinPath());

						Stats.FailedLinks++;
					}
				}
			}
		} else if (PreviousNode != INDEX_NONE) {
			URigVMPin* OutputPin = FindExecuteOutput(Nodes[PreviousNode].Node, FString());
			URigVMPin* InputPin = FindExecuteInput(Node);

			if (OutputPin != nullptr && InputPin != nullptr) {
				if (Controller->AddLink(OutputPin->GetPinPath(), InputPin->GetPinPath(), false, false)) {
					Stats.Links++;
				} else {
					UE_LOG(LogReflection, Verbose, TEXT("\"%s\" wouldn't link to \"%s\""), *OutputPin->GetPinPath(), *InputPin->GetPinPath());

					Stats.FailedLinks++;
				}
			}
		}

		if (!bPassesExecution) continue;

		if (Block != nullptr) {
			Previous.Add(Block, NodeIndex);
		} else {
			RootPrevious.Add(TEXT("Root"), NodeIndex);
		}
	}
}

#endif
