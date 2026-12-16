
#include "Importers/Types/Blueprint/MacroPattern.h"

using namespace MacroReading;

struct FForEachLoopWithBreakMacro final : FMacroPattern {
	virtual const TCHAR* GetName() const override { return TEXT("ForEachLoopWithBreak"); }

	virtual bool Match(const TArray<FUObjectJsonValueExport>& Statements, const int32 At, FMacroMatch& Out) const override {
		if (!Statements.IsValidIndex(At)) return false;

		TSet<int32> Inside;

		int32 Where = AddressOf(Statements[At]);
		int32 Look = At;

		if (!IsLet(TokenOf(Statements[Look]))) return false;

		const FString Broke = WrittenTo(Statements[Look]);

		if (!Broke.StartsWith(TEXT("Temp_"))) return false;
		if (TokenOf(Statements[Look].GetObject(TEXT("Expression"))) != TEXT("EX_False")) return false;

		Inside.Add(Where);

		auto Carry = [&Statements, &Inside, &Where, &Look]() {
			Where = NextInRun(Statements, Where, Inside);
			Look = Where == INDEX_NONE ? INDEX_NONE : IndexOfAddress(Statements, Where);

			return Look != INDEX_NONE;
		};

		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const FString Counter = WrittenTo(Statements[Look]);

		if (!Counter.StartsWith(TEXT("Temp_")) || Counter == Broke) return false;
		if (TokenOf(Statements[Look].GetObject(TEXT("Expression"))) != TEXT("EX_IntConst")) return false;

		Inside.Add(Where);

		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const FString Index = WrittenTo(Statements[Look]);

		if (!Index.StartsWith(TEXT("Temp_")) || Index == Counter || Index == Broke) return false;
		if (TokenOf(Statements[Look].GetObject(TEXT("Expression"))) != TEXT("EX_IntConst")) return false;

		Inside.Add(Where);

		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const int32 Compare = Where;

		const FUObjectJsonValueExport Asking = Statements[Look].GetObject(TEXT("Expression"));

		if (CallsTo(Asking) != TEXT("Not_PreBool")) return false;

		const TArray<FUObjectJsonValueExport> Asked = Asking.Has(TEXT("Parameters")) ? Asking.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

		if (Asked.Num() < 1 || ReadFrom(Asked[0]) != Broke) return false;

		const FString Carrying = WrittenTo(Statements[Look]);

		Inside.Add(Where);

		auto Writes = [](const FUObjectJsonValueExport& Statement) {
			TArray<FString> Written;

			const FString Token = TokenOf(Statement);

			if (IsLet(Token)) {
				const FString Into = WrittenTo(Statement);

				if (Into.StartsWith(TEXT("CallFunc_"))) Written.Add(Into);

				return Written;
			}

			if (Token == TEXT("EX_SetArray")) {
				const FString Cleared = Statement.Has(TEXT("AssigningProperty")) ? ReadFrom(Statement.GetObject(TEXT("AssigningProperty"))) : FString();
				const bool bEmpty = !Statement.Has(TEXT("Elements")) || Statement.GetArray(TEXT("Elements")).Num() == 0;

				if ((bEmpty && Cleared.StartsWith(TEXT("CallFunc_"))) || Cleared.StartsWith(TEXT("K2Node_MakeArray_"))) Written.Add(Cleared);

				return Written;
			}

			const FUObjectJsonValueExport Called = Statement.Has(TEXT("ContextExpression")) ? Statement.GetObject(TEXT("ContextExpression")) : Statement;

			if (CallsTo(Called).IsEmpty() || !Called.Has(TEXT("Parameters"))) return Written;

			for (const FUObjectJsonValueExport& Parameter : Called.GetArray(TEXT("Parameters"))) {
				const FString Kind = TokenOf(Parameter);

				if (Kind != TEXT("EX_LocalVariable") && Kind != TEXT("EX_LocalOutVariable")) continue;

				const FString Named = ReadFrom(Parameter);

				if (Named.StartsWith(TEXT("CallFunc_"))) Written.Add(Named);
			}

			return Written;
		};

		auto Evaluates = [&Statements, &Look, &Writes, &Index]() {
			const FUObjectJsonValueExport& Statement = Statements[Look];
			const FUObjectJsonValueExport Expression = IsLet(TokenOf(Statement)) ? Statement.GetObject(TEXT("Expression")) : Statement;
			const FUObjectJsonValueExport Called = Expression.Has(TEXT("ContextExpression")) ? Expression.GetObject(TEXT("ContextExpression")) : Expression;

			if (CallsTo(Called) == TEXT("Array_Length")) return false;

			if (CallsTo(Called) == TEXT("Array_Get")) {
				const TArray<FUObjectJsonValueExport> Got = Called.Has(TEXT("Parameters")) ? Called.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

				if (Got.Num() < 2 || ReadFrom(Got[1]) == Index) return false;
			}

			return Writes(Statement).Num() > 0;
		};

		TArray<int32> Passed;

		auto Pass = [&]() {
			Passed.Reset();

			while (Look != INDEX_NONE && Evaluates()) {
				Passed.Add(Look);

				TSet<int32> Ignored = Inside;

				Ignored.Add(Where);

				Where = NextInRun(Statements, Where, Ignored);
				Look = Where == INDEX_NONE ? INDEX_NONE : IndexOfAddress(Statements, Where);
			}

			return Look != INDEX_NONE;
		};

		if (!Carry()) return false;

		if (!Pass() || !IsLet(TokenOf(Statements[Look]))) return false;

		const TArray<int32> Prelude = Passed;

		TSet<FString> Evaluated;

		for (const int32 Ahead : Prelude) {
			Evaluated.Append(Writes(Statements[Ahead]));
		}

		auto Known = [&](const FUObjectJsonValueExport& Statement) {
			const TArray<FString> Written = Writes(Statement);

			return Written.Num() > 0 && !Written.ContainsByPredicate([&](const FString& One) { return !Evaluated.Contains(One); });
		};

		const FString Length = WrittenTo(Statements[Look]);
		const FUObjectJsonValueExport Measuring = Statements[Look].GetObject(TEXT("Expression"));
		const FUObjectJsonValueExport Measures = Measuring.Has(TEXT("ContextExpression")) ? Measuring.GetObject(TEXT("ContextExpression")) : Measuring;

		if (CallsTo(Measures) != TEXT("Array_Length")) return false;

		const TArray<FUObjectJsonValueExport> Measured = Measures.Has(TEXT("Parameters")) ? Measures.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

		if (Measured.Num() < 1) return false;

		Inside.Add(Where);

		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const FUObjectJsonValueExport Condition = Statements[Look].GetObject(TEXT("Expression"));

		if (CallsTo(Condition) != TEXT("Less_IntInt")) return false;

		const TArray<FUObjectJsonValueExport> Operands = Condition.Has(TEXT("Parameters")) ? Condition.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

		if (Operands.Num() < 2 || ReadFrom(Operands[0]) != Counter || ReadFrom(Operands[1]) != Length) return false;

		const FString Within = WrittenTo(Statements[Look]);

		Inside.Add(Where);

		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;

		const FUObjectJsonValueExport Both = Statements[Look].GetObject(TEXT("Expression"));

		if (CallsTo(Both) != TEXT("BooleanAND")) return false;

		const TArray<FUObjectJsonValueExport> Sides = Both.Has(TEXT("Parameters")) ? Both.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

		if (Sides.Num() < 2) return false;

		const FString Left = ReadFrom(Sides[0]);
		const FString Right = ReadFrom(Sides[1]);

		if (!((Left == Carrying && Right == Within) || (Left == Within && Right == Carrying))) return false;

		Inside.Add(Where);

		if (!Carry()) return false;

		const FString Ending = TokenOf(Statements[Look]);

		if (Ending != TEXT("EX_PopExecutionFlowIfNot") && Ending != TEXT("EX_JumpIfNot")) return false;

		Inside.Add(Where);

		if (Ending == TEXT("EX_JumpIfNot")) {
			Out.Leads.Add(TEXT("Completed"), Statements[Look].GetInteger(TEXT("CodeOffset"), INDEX_NONE));
		}

		if (!Carry() || !IsLet(TokenOf(Statements[Look]))) return false;
		if (WrittenTo(Statements[Look]) != Index) return false;
		if (ReadFrom(Statements[Look].GetObject(TEXT("Expression"))) != Counter) return false;

		Inside.Add(Where);

		if (!Carry() || TokenOf(Statements[Look]) != TEXT("EX_PushExecutionFlow")) return false;

		const int32 Raise = Statements[Look].GetInteger(TEXT("PushingAddress"), INDEX_NONE);

		Inside.Add(Where);

		if (!Carry()) return false;

		const int32 Raising = Raise == INDEX_NONE ? INDEX_NONE : IndexOfAddress(Statements, Raise);

		auto ElementOf = [&](const FUObjectJsonValueExport& Statement) {
			const FUObjectJsonValueExport Reading = Statement.Has(TEXT("ContextExpression")) ? Statement.GetObject(TEXT("ContextExpression")) : Statement;

			if (CallsTo(Reading) != TEXT("Array_Get")) return FString();

			const TArray<FUObjectJsonValueExport> Got = Reading.Has(TEXT("Parameters")) ? Reading.GetArray(TEXT("Parameters")) : TArray<FUObjectJsonValueExport>();

			if (Got.Num() < 3 || ReadFrom(Got[1]) != Index) return FString();

			const FString Array = ReadFrom(Got[0]);

			if (!Same(Got[0], Measured[0]) && (Array.IsEmpty() || Array != ReadFrom(Measured[0]))) return FString();

			return ReadFrom(Got[2]);
		};

		TSet<int32> Reevaluated;

		for (int32 Body = 0; Raising != INDEX_NONE && Body < Statements.Num(); ++Body) {
			const FString Element = ElementOf(Statements[Body]);

			if (Element.IsEmpty()) continue;

			Out.Handouts.Add(Element, TEXT("Array Element"));

			if (!Evaluated.Contains(ReadFrom(Measured[0]))) continue;

			for (int32 Before = Body - 1; Before >= 0; --Before) {
				if (!Known(Statements[Before])) break;

				Reevaluated.Add(Before);
			}
		}

		{
			const int32 BodyAt = Where;
			const int32 BodyLook = Look;

			const bool bReached = Pass() && !ElementOf(Statements[Look]).IsEmpty()
				&& !Passed.ContainsByPredicate([&](const int32 Again) { return !Known(Statements[Again]); });

			if (bReached) {
				Out.Handouts.Add(ElementOf(Statements[Look]), TEXT("Array Element"));

				for (const int32 Again : Passed) {
					Inside.Add(AddressOf(Statements[Again]));

					Out.Absorbed.Add(Again);

					for (const FString& One : Writes(Statements[Again])) Out.ByReference.Add(One);
				}

				Inside.Add(Where);

				if (!Carry()) return false;
			} else {
				Where = BodyAt;
				Look = BodyLook;
			}
		}

		Out.Leads.Add(TEXT("LoopBody"), Where);

		if (Raising == INDEX_NONE || !IsLet(TokenOf(Statements[Raising]))) return false;
		if (CallsTo(Statements[Raising].GetObject(TEXT("Expression"))) != TEXT("Add_IntInt")) return false;

		Inside.Add(Raise);

		Where = Raise;

		if (!Carry() || WrittenTo(Statements[Look]) != Counter) return false;

		Inside.Add(Where);

		if (!Carry() || Where != Compare) return false;

		for (int32 Which = 0; Which < Statements.Num(); Which++) {
			if (!IsLet(TokenOf(Statements[Which]))) continue;
			if (WrittenTo(Statements[Which]) != Broke) continue;
			if (TokenOf(Statements[Which].GetObject(TEXT("Expression"))) != TEXT("EX_True")) continue;

			Out.Internal.Add(Which);
			Out.Takes.Add(Which, TEXT("Break"));
		}

		Out.Handouts.Add(Index, TEXT("Array Index"));

		Out.Inputs.Add(TEXT("Array"), Measured[0]);

		Out.Prelude = Prelude;

		Out.First = At;
		Out.Last = At;

		for (const int32 Address : Inside) {
			const int32 Which = IndexOfAddress(Statements, Address);

			if (Which == INDEX_NONE) continue;

			Out.Internal.Add(Which);

			Out.Last = FMath::Max(Out.Last, Which);
		}

		for (const int32 Evaluation : Reevaluated) {
			if (Prelude.Contains(Evaluation)) continue;

			Out.Internal.Add(Evaluation);
			Out.Absorbed.Add(Evaluation);

			for (const FString& One : Writes(Statements[Evaluation])) Out.ByReference.Add(One);
		}

		return true;
	}
};

REGISTER_MACRO(FForEachLoopWithBreakMacro)
