/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Constructor/Graph/MaterialNodeSubstitute.h"

#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionTransform.h"

#include "Engine/Compatibility.h"

/* MaterialExpressionVertexTangentWS is the vertex tangent in world space, a node later engines put
 * around what older ones wrote by hand: the tangent axis, X in tangent space, carried into world
 * space. So on an engine without the node it goes back to being that. */
class FVertexTangentSubstitute final : public FMaterialNodeSubstitute {
public:
	virtual bool Handles(const FName Type) const override {
		return Type == FName(TEXT("MaterialExpressionVertexTangentWS"));
	}

	virtual UMaterialExpression* Create(FMaterialSubstituteContext& Context) override {
		UObject* Parent = Context.GetParent();

		UMaterialExpressionConstant3Vector* Axis = NewObject<UMaterialExpressionConstant3Vector>(
			Parent,
			UMaterialExpressionConstant3Vector::StaticClass(),
			MakeUniqueObjectName(Parent, UMaterialExpressionConstant3Vector::StaticClass(), *(Context.GetBaseName() + TEXT("_Axis"))),
			RF_Transactional
		);

		Axis->Constant = FLinearColor(1.0f, 0.0f, 0.0f);
		Axis->MaterialExpressionEditorX = Context.GetEditorX() - 200;
		Axis->MaterialExpressionEditorY = Context.GetEditorY();

		/* The extra node is parented on the way past; the transform handed back is parented by the
		 * caller like any other expression an export resolves to */
		Context.AddExpression(Axis);

		UMaterialExpressionTransform* Transform = NewObject<UMaterialExpressionTransform>(
			Parent,
			UMaterialExpressionTransform::StaticClass(),
			Context.GetName(),
			RF_Transactional
		);

		Transform->Input.Expression = Axis;
		Transform->TransformSourceType = TRANSFORMSOURCE_Tangent;
		Transform->TransformType = TRANSFORM_World;
		Transform->Desc = TEXT("Vertex Tangent (World Space)");

		return Transform;
	}
};

REGISTER_MATERIAL_NODE_SUBSTITUTE(FVertexTangentSubstitute);
