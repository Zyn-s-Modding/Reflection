/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Types/Blueprint/MacroPattern.h"

using namespace MacroReading;

/* ForLoopWithBreak, as StandardMacros defines it:
 *
 *     Tunnel(in)  execute -> Clear,  FirstIndex -> Assign,  LastIndex -> LessEqual.B,
 *                 Break -> Raise the flag
 *     Clear       Broke = false                          -> Assign
 *     Assign      Counter = FirstIndex                   -> Branch
 *     Branch      Condition <- And(Not(Broke), LessEqual(Counter, LastIndex))
 *                 then -> Sequence,  else -> Completed
 *     Sequence    then_0 -> LoopBody,  then_1 -> Next
 *     Next        Counter = Add_IntInt(Counter, 1)       -> Branch
 *     Tunnel(out) LoopBody,  Index <- Counter,  Completed
 *
 * which is the plain ForLoop with a flag in front of it. The loop comes back not to the comparison
 * but to the reading of the flag, and what the comparison decides is decided together with it, so
 * the run leaves by Completed the first time round after the body puts the flag up.
 *
 * Written in the order it runs in a function, and stitched together by jumps in an event graph, so
 * this is read by following the run rather than by walking the list. */
struct FForLoopWithBreakMacro final : FMacroPattern {
	virtual const TCHAR* GetName() const override { return TEXT("ForLoopWithBreak"); }

	virtual bool Match(const TArray<FUObjectJsonValueExport>& Statements, const int32 At, FMacroMatch& Out) const override {
		if (!Statements.IsValidIndex(At)) return false;

		TSet<int32> Inside;

		int32 Where = AddressOf(Statements[At]);
		int32 Look = At;

		/* Putting the flag down, which is the first thing the loop does and the one thing the plain
		 * ForLoop never does */
		if (!IsLet(TokenOf(Statements[Look]))) return false;

		const FString Broke = WrittenTo(Statements[Look]);

		if (!Broke.StartsWith(TEXT("Temp_"))) return false;
		if (TokenOf(Statements[Look].GetObject(TEXT("Expression"))) != TEXT("EX_False")) return false;

		Inside.Add(Where);

		/* Everything after this is reached by following the run rather than by reading on */
		auto Carry = [&Statements, &Inside, &Where, &Look]() {
			Where = NextInRun(Statements, Where, Inside);
			Look = Where == INDEX_NONE ? INDEX_NONE : IndexOfAddress(Statements, Where);

			return Look != INDEX_NONE;
		};

		/* The counter, started wherever the caller said */
		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const FString Counter = WrittenTo(Statements[Look]);

		if (!Counter.StartsWith(TEXT("Temp_")) || Counter == Broke) return false;

		const FUObjectJsonValueExport From = Statements[Look].GetObject(TEXT("Expression"));

		Inside.Add(Where);

		/* Where the run comes back to every time round, which is the flag being read rather than
		 * the counter being compared */
		if (!Carry()) return false;

		const int32 Measure = Where;

		TArray<int32> Prelude;

		while (IsLet(TokenOf(Statements[Look])) && WrittenTo(Statements[Look]).StartsWith(TEXT("CallFunc_"))) {
			const FString Calls = CallsTo(Statements[Look].GetObject(TEXT("Expression")));

			if (Calls == TEXT("Not_PreBool") || Calls == TEXT("LessEqual_IntInt")) break;

			Prelude.Add(Look);

			TSet<int32> Ignored = Inside;

			Ignored.Add(Where);

		/* Whether there is another one, which is the counter against the last index */
			Where = NextInRun(Statements, Where, Ignored);
			Look = Where == INDEX_NONE ? INDEX_NONE : IndexOfAddress(Statements, Where);

			if (Look == INDEX_NONE) return false;
		}

		const int32 Compare = Where;

		FString Carrying;
		FString Within;
		TArray<FUObjectJsonValueExport> Operands;

		for (int32 Step = 0; Step < 2; ++Step) {
			if (Step > 0 && !Carry()) return false;
			if (!IsLet(TokenOf(Statements[Look]))) return false;

			const FUObjectJsonValueExport Asking = Statements[Look].GetObject(TEXT("Expression"));
			const TArray<FUObjectJsonValueExport> Given = Asking.Has(TEXT("Parameters")) ? Asking.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

			if (CallsTo(Asking) == TEXT("Not_PreBool") && Carrying.IsEmpty()) {
				if (Given.Num() < 1 || ReadFrom(Given[0]) != Broke) return false;

				Carrying = WrittenTo(Statements[Look]);
			} else if (CallsTo(Asking) == TEXT("LessEqual_IntInt") && Within.IsEmpty()) {
				if (Given.Num() < 2 || ReadFrom(Given[0]) != Counter) return false;

				Within = WrittenTo(Statements[Look]);
				Operands = Given;
			} else {
				return false;
			}

			Inside.Add(Where);
		}

		/* Both of them at once, which is what the break costs. Which side is which is the macro's
		 * own wiring and not worth insisting on. */
		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const FUObjectJsonValueExport Both = Statements[Look].GetObject(TEXT("Expression"));

		if (CallsTo(Both) != TEXT("BooleanAND")) return false;

		const TArray<FUObjectJsonValueExport> Sides = Both.Has(TEXT("Parameters")) ? Both.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

		if (Sides.Num() < 2) return false;

		const FString Left = ReadFrom(Sides[0]);
		const FString Right = ReadFrom(Sides[1]);

		if (!((Left == Carrying && Right == Within) || (Left == Within && Right == Carrying))) return false;

		Inside.Add(Where);

		/* The run ends where either of them says so */
		if (!Carry()) return false;

		const FString Ending = TokenOf(Statements[Look]);

		if (Ending != TEXT("EX_PopExecutionFlowIfNot") && Ending != TEXT("EX_JumpIfNot")) return false;

		Inside.Add(Where);

		/* A conditional jump says where it goes when it fails. A conditional pop carries on wherever
		 * it was pushed to, which is not this macro's to say. */
		if (Ending == TEXT("EX_JumpIfNot")) {
			Out.Leads.Add(TEXT("Completed"), Statements[Look].GetInteger(TEXT("CodeOffset"), INDEX_NONE));
		}

		/* The body and the raising of the counter, one after the other */
		if (!Carry() || TokenOf(Statements[Look]) != TEXT("EX_PushExecutionFlow")) return false;

		const int32 Raise = Statements[Look].GetInteger(TEXT("PushingAddress"), INDEX_NONE);

		Inside.Add(Where);

		if (!Carry()) return false;

		Out.Leads.Add(TEXT("LoopBody"), Where);

		/* Raising the counter, which is where the body was pushed to */
		int32 Raising = Raise == INDEX_NONE ? INDEX_NONE : IndexOfAddress(Statements, Raise);

		if (Raising == INDEX_NONE || !IsLet(TokenOf(Statements[Raising]))) return false;

		int32 Rises = Raise;

		{
			const FUObjectJsonValueExport Asking = Statements[Raising].GetObject(TEXT("Expression"));
			const TArray<FUObjectJsonValueExport> Given = Asking.Has(TEXT("Parameters")) ? Asking.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

			if (CallsTo(Asking) == TEXT("Not_PreBool") && Given.Num() > 0 && ReadFrom(Given[0]) == Broke && Statements.IsValidIndex(Raising + 2)) {
				const FUObjectJsonValueExport& Checks = Statements[Raising + 1];

				if (TokenOf(Checks) != TEXT("EX_JumpIfNot") && TokenOf(Checks) != TEXT("EX_PopExecutionFlowIfNot")) return false;
				if (ReadFrom(Checks.GetObject(TEXT("BooleanExpression"))) != WrittenTo(Statements[Raising])) return false;

				Inside.Add(AddressOf(Statements[Raising]));
				Inside.Add(AddressOf(Checks));

				Raising += 2;
				Rises = AddressOf(Statements[Raising]);
			}
		}

		if (!IsLet(TokenOf(Statements[Raising]))) return false;
		if (CallsTo(Statements[Raising].GetObject(TEXT("Expression"))) != TEXT("Add_IntInt")) return false;

		Inside.Add(Rises);

		Where = Rises;

		if (!Carry() || WrittenTo(Statements[Look]) != Counter) return false;

		Inside.Add(Where);

		/* And back round to the flag, or this is some other loop entirely */
		if (!Carry() || (Where != Compare && Where != Measure)) return false;

		/* Where the body says to stop, which is the flag being put up. Whatever run reached it is
		 * the run somebody wired into Break, so that is where it goes. */
		for (int32 Which = 0; Which < Statements.Num(); Which++) {
			if (!IsLet(TokenOf(Statements[Which]))) continue;
			if (WrittenTo(Statements[Which]) != Broke) continue;
			if (TokenOf(Statements[Which].GetObject(TEXT("Expression"))) != TEXT("EX_True")) continue;

			Out.Internal.Add(Which);
			Out.Takes.Add(Which, TEXT("Break"));
		}

		/* Every read of the counter in the body is a read of what the macro hands out */
		Out.Handouts.Add(Counter, TEXT("Index"));

		Out.Inputs.Add(TEXT("FirstIndex"), From);
		Out.Deferred.Add(TEXT("LastIndex"), Operands[1]);

		Out.Prelude = Prelude;

		/* Placed where the run reaches it, which is where it began rather than where it is written */
		Out.First = At;
		Out.Last = At;

		for (const int32 Address : Inside) {
			const int32 Which = IndexOfAddress(Statements, Address);

			if (Which == INDEX_NONE) continue;

			Out.Internal.Add(Which);

			Out.Last = FMath::Max(Out.Last, Which);
		}

		return true;
	}
};

REGISTER_MACRO(FForLoopWithBreakMacro)
