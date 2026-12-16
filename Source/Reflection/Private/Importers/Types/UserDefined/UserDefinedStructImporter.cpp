/* Copyright Reflection Contributors 2024-2026 */

#include "Importers/Types/UserDefined/UserDefinedStructImporter.h"
#include "Importers/Constructor/ImportIssues.h"
#include "Engine/Compatibility.h"
#include "EdGraphSchema_K2.h"

#include "UserDefinedStructure/UserDefinedStructEditorData.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/StructureEditorUtils.h"
#include "UObject/StructOnScope.h"
#include "Utilities/JsonHelpers.h"
#include "Internationalization/Regex.h"

static const FRegexPattern PropertyNameRegexPattern(TEXT(R"((.*)_(\d+)_([0-9A-Z]+))"));

static const TMap<FString, const FName> PropertyCategoryMap = {
    {TEXT("BoolProperty"), TEXT("bool")},
    {TEXT("ByteProperty"), TEXT("byte")},
    {TEXT("IntProperty"), TEXT("int")},
    {TEXT("Int64Property"), TEXT("int64")},
#if ENGINE_UE5
    {TEXT("FloatProperty"), TEXT("real")},
    {TEXT("DoubleProperty"), TEXT("real")},
#else
    {TEXT("FloatProperty"), TEXT("float")},
    {TEXT("DoubleProperty"), TEXT("float")},
#endif
    {TEXT("StrProperty"), TEXT("string")},
    {TEXT("TextProperty"), TEXT("text")},
    {TEXT("NameProperty"), TEXT("name")},
    {TEXT("ClassProperty"), TEXT("class")},
    {TEXT("SoftClassProperty"), TEXT("softclass")},
    {TEXT("ObjectProperty"), TEXT("object")},
    {TEXT("SoftObjectProperty"), TEXT("softobject")},
    {TEXT("EnumProperty"), TEXT("byte")},
    {TEXT("StructProperty"), TEXT("struct")},
};

static const TMap<FString, EPinContainerType> ContainerTypeMap = {
    {TEXT("ArrayProperty"), EPinContainerType::Array},
    {TEXT("MapProperty"), EPinContainerType::Map},
    {TEXT("SetProperty"), EPinContainerType::Set},
};

UObject* IUserDefinedStructImporter::CreateAsset(UObject* CreatedAsset) {
    if (UUserDefinedStruct* Standing = GetPackage() != nullptr ? FindObject<UUserDefinedStruct>(GetPackage(), *GetAssetName()) : nullptr) {
        if (Standing->EditorData != nullptr) {
            Standing->Modify();

            FStructureEditorUtils::GetVarDesc(Standing).Empty();

            return IImporter::CreateAsset(Standing);
        }
    }

    /* What FStructureEditorUtils::CreateUserDefinedStruct does, minus the placeholder bool it adds
     * on the way out. Adding that member compiles the struct and reinstances everything that
     * depends on it, all to describe a member the import removes again a moment later. */
    UUserDefinedStruct* UserDefinedStruct = NewObject<UUserDefinedStruct>(GetPackage(), *GetAssetName(), RF_Standalone | RF_Public | RF_Transactional);

    UserDefinedStruct->EditorData = NewObject<UUserDefinedStructEditorData>(UserDefinedStruct, NAME_None, RF_Transactional);
    UserDefinedStruct->Guid = FGuid::NewGuid();
    UserDefinedStruct->SetMetaData(TEXT("BlueprintType"), TEXT("true"));
    UserDefinedStruct->Bind();
    UserDefinedStruct->StaticLink(true);
    UserDefinedStruct->Status = UDSS_Error;

    return IImporter::CreateAsset(UserDefinedStruct);
}

bool IUserDefinedStructImporter::Import() {
    TArray<TSharedPtr<FJsonObject>> Members;

    for (const TSharedPtr<FJsonObject>& Held : { GetAssetExport(), GetAssetData() }) {
        if (!Held.IsValid() || !Held->HasTypedField<EJson::Array>(TEXT("ChildProperties"))) continue;

        for (const TSharedPtr<FJsonValue>& Property : Held->GetArrayField(TEXT("ChildProperties"))) {
            {
            	const TSharedPtr<FJsonObject> Described = Property->AsObject();
            	if (Described.IsValid()) {
	                Members.Add(Described);
	            }
            }
        }

        break;
    }

    if (Members.Num() == 0 && GetAssetExport().IsValid() && GetAssetExport()->HasTypedField<EJson::Array>(TEXT("Children"))) {
        for (const TSharedPtr<FJsonValue>& Named : GetAssetExport()->GetArrayField(TEXT("Children"))) {
            const FUObjectExport* Held = GetContainer()->GetExportByObjectPath(Named->AsObject());

            if (Held == nullptr || !Held->IsJsonValid()) continue;

            Members.Add(Held->JsonObject);
        }
    }

    if (UUserDefinedStruct* Standing = GetPackage() != nullptr ? FindObject<UUserDefinedStruct>(GetPackage(), *GetAssetName()) : nullptr) {
        const TArray<FStructVariableDescription>& Held = FStructureEditorUtils::GetVarDesc(Standing);

        bool bSame = Standing->Status == UDSS_UpToDate && Held.Num() == Members.Num();

        for (int32 At = 0; bSame && At < Members.Num(); ++At) {
            const FEdGraphPinType Wanted = ResolvePropertyPinType(Members[At]);

            bSame = Held[At].VarName.ToString() == Members[At]->GetStringField(TEXT("Name")) && Held[At].ToPinType() == Wanted;
        }

        if (bSame) {
            UE_LOG(LogReflection, Display, TEXT("\"%s\" already holds the same members, so it is kept as it is and nothing that uses it is rebuilt"), *GetAssetName());

            IImporter::CreateAsset(Standing);

            return OnAssetCreation(Standing);
        }
    }

    UUserDefinedStruct* UserDefinedStruct = Create<UUserDefinedStruct>();

    if (UserDefinedStruct == nullptr) {
        return false;
    }

    if (GetAssetData()->HasTypedField<EJson::Object>(TEXT("DefaultProperties"))) {
        DefaultProperties = GetAssetData()->GetObjectField(TEXT("DefaultProperties"));
    } else {
        DefaultProperties = MakeShared<FJsonObject>();
    }

    GetObjectSerializer()->DeserializeObjectProperties(KeepPropertiesShared(GetAssetData(),
    {
        "Guid"
    }), UserDefinedStruct);

    /* Struct Metadata [Editor Only Data] */
    TMap<FName, FString> StructMetaData;
    TMap<FString, FMemberMetaData> MemberMetaData;

    ReadCookedMetaData(StructMetaData, MemberMetaData);

    for (const TPair<FName, FString>& Entry : StructMetaData) {
        UserDefinedStruct->SetMetaData(Entry.Key, *Entry.Value);

        /* Tooltip is a part of EditorData, and every compile writes it back over the metadata */
        if (Entry.Key == TEXT("Tooltip")) {
            FStructureEditorUtils::ChangeTooltip(UserDefinedStruct, Entry.Value);
        }
    }

    FStructureEditorUtils::ModifyStructData(UserDefinedStruct);

    /* The members, however the export happens to say them.
     *
     * Written into the struct as a list of descriptions, or named beside it as exports of their
     * own. Looked for only the first way, a struct said the second comes out with nothing in it:
     * the editor marks it errored and says it is empty, and every graph that reads a member off it
     * reads off nothing. */




    /* Named rather than written out, in the order the struct declares them */



    for (const TSharedPtr<FJsonObject>& Described : Members) {
        AddMemberToStruct(UserDefinedStruct, Described, MemberMetaData);
    }

    /* A member whose type is a struct or class nothing could be found for is kept as a plain object.
     *
     * The compiler skips a member it cannot make a property for and then goes looking for the
     * property it skipped, which it treats as the struct having been taken apart under it: it stops
     * the editor on the spot, or in a commandlet hangs it for good. Left out instead, a struct whose
     * members all name what this build has not got comes out empty, an empty struct is not a type,
     * and every blueprint holding one fails to compile over it. Kept under its own name as the one
     * kind that always exists, the struct and everything holding it compile, and whatever read the
     * member is left to say it wanted something else. */
    {
        const auto NeedsObject = [](const FName Category) {
            return Category == UEdGraphSchema_K2::PC_Struct || Category == UEdGraphSchema_K2::PC_Object || Category == UEdGraphSchema_K2::PC_Class
                || Category == UEdGraphSchema_K2::PC_SoftObject || Category == UEdGraphSchema_K2::PC_SoftClass || Category == UEdGraphSchema_K2::PC_Interface;
        };

        /* The kind a lost type is kept as: a class stays a class, everything else is an object */
        const auto Keep = [](const FName Category) {
            if (Category == UEdGraphSchema_K2::PC_Class || Category == UEdGraphSchema_K2::PC_SoftClass) return Category;
            if (Category == UEdGraphSchema_K2::PC_SoftObject) return Category;

            return UEdGraphSchema_K2::PC_Object;
        };

        TArray<FString> Kept;

        for (FStructVariableDescription& One : FStructureEditorUtils::GetVarDesc(UserDefinedStruct)) {
            bool bLost = false;

            if (NeedsObject(One.Category) && One.SubCategoryObject.LoadSynchronous() == nullptr) {
                One.Category = Keep(One.Category);
                One.SubCategory = NAME_None;
                One.SubCategoryObject = UObject::StaticClass();
                One.DefaultValue.Empty();
                One.CurrentDefaultValue.Empty();

                bLost = true;
            }

            if (One.ContainerType == EPinContainerType::Map && NeedsObject(One.PinValueType.TerminalCategory) && One.PinValueType.TerminalSubCategoryObject.Get() == nullptr) {
                One.PinValueType.TerminalCategory = Keep(One.PinValueType.TerminalCategory);
                One.PinValueType.TerminalSubCategory = NAME_None;
                One.PinValueType.TerminalSubCategoryObject = UObject::StaticClass();

                bLost = true;
            }

            if (bLost) Kept.Add(One.FriendlyName.IsEmpty() ? One.VarName.ToString() : One.FriendlyName);
        }

        if (Kept.Num() > 0) {
            UE_LOG(LogReflection, Warning, TEXT("\"%s\": %d member(s) of a type this build could not find were kept as plain objects: %s"),
                *UserDefinedStruct->GetName(), Kept.Num(), *FString::Join(Kept, TEXT(", ")));

            FImportIssues::Report(
                EImportIssue::Data,
                FString::Printf(TEXT("Members of \"%s\" were kept as plain objects"), *UserDefinedStruct->GetName()),
                FString::Printf(TEXT("Their type is a struct or class that could not be found or imported, so they hold an object instead: %s"), *FString::Join(Kept, TEXT(", ")))
            );
        }
    }

    /* One compile for the whole layout. Compiling per member reinstances every struct and
     * blueprint downstream of this one once per member, which for a folder of structs that
     * reference each other runs into the hundreds of reinstanced copies. */
    FStructureEditorUtils::OnStructureChanged(UserDefinedStruct, FStructureEditorUtils::EStructureEditorChangeInfo::AddedVariable);

    ApplyDefaultValues(UserDefinedStruct);

    /* Defaults only reach the struct's default instance through a compile, and this one reuses the
     * properties the last compile built rather than rebuilding them */
    FStructureEditorUtils::OnStructureChanged(UserDefinedStruct, FStructureEditorUtils::EStructureEditorChangeInfo::DefaultValueChanged);

    /* Handle edit changes, and add it to the content browser */
    return OnAssetCreation(UserDefinedStruct);
}

void IUserDefinedStructImporter::ReadCookedMetaData(TMap<FName, FString>& OutStructMetaData, TMap<FString, FMemberMetaData>& OutMemberMetaData) const {
    const FUObjectExport* CookedStructMetaData = GetContainer()->FindByType(FString("StructCookedMetaData"));

    /* Metadata sits under Properties like any other export's, so it is not reachable off the root */
    if (CookedStructMetaData->IsJsonInvalid() || !CookedStructMetaData->Has(TEXT("Properties")) || !CookedStructMetaData->HasProperty("StructMetaData")) {
        return;
    }

    const FUObjectJsonValueExport StructMetaData = CookedStructMetaData->GetPropertiesAsValue().GetObject("StructMetaData");

    if (StructMetaData.Has("ObjectMetaData")) {
        const FUObjectJsonValueExport ObjectMetaData = StructMetaData.GetObject("ObjectMetaData");

        if (ObjectMetaData.Has("ObjectMetaData")) {
            for (const FUObjectJsonValueExport& Entry : ObjectMetaData.GetArray("ObjectMetaData")) {
                OutStructMetaData.Add(FName(*Entry.GetString("Key")), Entry.GetString("Value"));
            }
        }
    }

    if (!StructMetaData.Has("PropertiesMetaData")) {
        return;
    }

    for (const FUObjectJsonValueExport& Entry : StructMetaData.GetArray("PropertiesMetaData")) {
        FMemberMetaData& Member = OutMemberMetaData.Add(Entry.GetString("Key"));

        const FUObjectJsonValueExport Value = Entry.GetObject("Value");

        if (!Value.Has("FieldMetaData")) continue;

        for (const FUObjectJsonValueExport& Field : Value.GetArray("FieldMetaData")) {
            const FString Key = Field.GetString("Key");

            if (Key == TEXT("DisplayName")) {
                Member.DisplayName = Field.GetString("Value");
            } else if (Key == TEXT("Tooltip")) {
                Member.ToolTip = Field.GetString("Value");
            } else if (Key != TEXT("MakeStructureDefaultValue")) {
                /* The compiler writes MakeStructureDefaultValue back out of the default value */
                Member.MetaData.Add(FName(*Key), Field.GetString("Value"));
            }
        }
    }
}

void IUserDefinedStructImporter::AddMemberToStruct(UUserDefinedStruct* UserDefinedStruct, const TSharedPtr<FJsonObject>& PropertyJsonObject, const TMap<FString, FMemberMetaData>& MemberMetaData) {
    const FString Name = PropertyJsonObject->GetStringField(TEXT("Name"));

    FString FriendlyName = Name;
    FGuid VarGuid;

    FRegexMatcher RegexMatcher(PropertyNameRegexPattern, Name);

    if (RegexMatcher.FindNext()) {
        /* Import properties keeping GUID if present */
        FriendlyName = RegexMatcher.GetCaptureGroup(1);
        VarGuid = StringToGuid(RegexMatcher.GetCaptureGroup(3));
    }

    /* The counter only decides what the editor calls the next member added by hand, so it just has
     * to stay ahead of the ones coming in */
    CastChecked<UUserDefinedStructEditorData>(UserDefinedStruct->EditorData)->GenerateUniqueNameIdForMemberVariable();

    if (!VarGuid.IsValid()) {
        VarGuid = FGuid::NewGuid();
    }

    FStructVariableDescription Variable; {
        Variable.VarName = *Name;
        Variable.FriendlyName = FriendlyName;
        Variable.VarGuid = VarGuid;

        Variable.SetPinType(ResolvePropertyPinType(PropertyJsonObject));
    }

    /* Metadata belongs on the description: the compiler rebuilds every FProperty from it, so
     * anything written straight onto a property is gone by the next compile */
    if (const FMemberMetaData* Metadata = MemberMetaData.Find(Name)) {
        if (!Metadata->DisplayName.IsEmpty()) {
            Variable.FriendlyName = Metadata->DisplayName;
        }

        Variable.ToolTip = Metadata->ToolTip;

#if ENGINE_UE5 && false
        Variable.MetaData = Metadata->MetaData;
#endif
    }

    FStructureEditorUtils::GetVarDesc(UserDefinedStruct).Add(Variable);
}

void IUserDefinedStructImporter::ApplyDefaultValues(UUserDefinedStruct* UserDefinedStruct) {
    if (!DefaultProperties.IsValid() || DefaultProperties->Values.Num() == 0) {
        return;
    }

    /* One instance for the whole struct: each member writes into its own offset in it */
    FStructOnScope DefaultInstance(UserDefinedStruct);

    if (!DefaultInstance.IsValid()) {
        return;
    }

    for (FStructVariableDescription& Variable : FStructureEditorUtils::GetVarDesc(UserDefinedStruct)) {
        const TSharedPtr<FJsonValue>* DefaultValue = DefaultProperties->Values.Find(StringToJsonKey(Variable.VarName.ToString()));

        if (DefaultValue == nullptr || !DefaultValue->IsValid()) {
            continue;
        }

        FProperty* Property = FindFProperty<FProperty>(UserDefinedStruct, Variable.VarName);

        if (Property == nullptr) {
            continue;
        }

        /* Get Property Value and deserialize the values */
        void* PropertyValue = Property->ContainerPtrToValuePtr<void>(DefaultInstance.GetStructMemory());
        GetPropertySerializer()->DeserializePropertyValue(Property, DefaultValue->ToSharedRef(), PropertyValue);

        /* Get the default value as a string */
        FString ExportedValue;
#if UE4_21_BELOW
        if (FBlueprintEditorUtils::PropertyValueToString(Property, DefaultInstance.GetStructMemory(), ExportedValue)) {
#else
        if (FBlueprintEditorUtils::PropertyValueToString(Property, DefaultInstance.GetStructMemory(), ExportedValue, UserDefinedStruct)) {
#endif
            Variable.DefaultValue = MoveTemp(ExportedValue);
        }
    }
}

FEdGraphPinType IUserDefinedStructImporter::ResolvePropertyPinType(const TSharedPtr<FJsonObject> &PropertyJsonObject) {
    FEdGraphPinType ResolvedType = FEdGraphPinType(NAME_None, NAME_None, nullptr, EPinContainerType::None,false, FEdGraphTerminalType());

    if (!PropertyJsonObject.IsValid()) {
        UE_LOG(LogReflection, Error, TEXT("Property has no type to resolve, defaulting to 'Byte'"));
        ResolvedType.PinCategory = TEXT("byte");

        return ResolvedType;
    }

    const FString Type = PropertyJsonObject->GetStringField(TEXT("Type"));

    /* Special handling for containers */
    if (const EPinContainerType* ContainerType = ContainerTypeMap.Find(Type)) {
        if (*ContainerType == EPinContainerType::Map) {
            TSharedPtr<FJsonObject> KeyPropObject = PropertyJsonObject->GetObjectField(TEXT("KeyProp"));

            ResolvedType = ResolvePropertyPinType(KeyPropObject);
            ResolvedType.ContainerType = *ContainerType;

            TSharedPtr<FJsonObject> ValuePropObject = PropertyJsonObject->GetObjectField(TEXT("ValueProp"));
            FEdGraphPinType ResolvedTerminalType = ResolvePropertyPinType(ValuePropObject);

            ResolvedType.PinValueType.TerminalCategory = ResolvedTerminalType.PinCategory;
            ResolvedType.PinValueType.TerminalSubCategory = ResolvedTerminalType.PinSubCategory;
            ResolvedType.PinValueType.TerminalSubCategoryObject = ResolvedTerminalType.PinSubCategoryObject;

            return ResolvedType;
        }

        if (*ContainerType == EPinContainerType::Set) {
            TSharedPtr<FJsonObject> ElementPropObject = PropertyJsonObject->GetObjectField(TEXT("ElementProp"));
            ResolvedType = ResolvePropertyPinType(ElementPropObject);

            ResolvedType.ContainerType = *ContainerType;

            return ResolvedType;
        }

        if (*ContainerType == EPinContainerType::Array) {
            TSharedPtr<FJsonObject> InnerTypeObject = PropertyJsonObject->GetObjectField(TEXT("Inner"));
            ResolvedType = ResolvePropertyPinType(InnerTypeObject);

            ResolvedType.ContainerType = *ContainerType;

            return ResolvedType;
        }
    }

    /* Find main type from our PropertyCategoryMap */

    if (const FName* TypeCategory = PropertyCategoryMap.Find(Type)) {
        ResolvedType.PinCategory = *TypeCategory;
    } else {
        UE_LOG(LogReflection, Warning, TEXT("Type '%s' not found in PropertyCategoryMap, defaulting to 'Byte'"), *Type);
        ResolvedType.PinCategory = TEXT("byte");
    }

    /* Special handling for some types */
    if (ENGINE_UE5 && Type == "DoubleProperty") {
        ResolvedType.PinSubCategory = TEXT("double");
    } else if (ENGINE_UE5 && Type == "FloatProperty") {
        ResolvedType.PinSubCategory = TEXT("float");
    } else if (Type == "EnumProperty" || Type == "ByteProperty") {
        ResolvedType.PinSubCategoryObject = LoadObjectFromJsonReference(PropertyJsonObject, TEXT("Enum"));
    } else if (Type == "StructProperty") {
        ResolvedType.PinSubCategoryObject = LoadObjectFromJsonReference(PropertyJsonObject, TEXT("Struct"));
    } else if (Type == "ClassProperty" || Type == "SoftClassProperty") {
        ResolvedType.PinSubCategoryObject = LoadObjectFromJsonReference(PropertyJsonObject, TEXT("MetaClass"));
    } else if (Type == "ObjectProperty" || Type == "SoftObjectProperty") {
        ResolvedType.PinSubCategoryObject = LoadObjectFromJsonReference(PropertyJsonObject, TEXT("PropertyClass"));
    }

    return ResolvedType;
}

UObject* IUserDefinedStructImporter::LoadObjectFromJsonReference(const TSharedPtr<FJsonObject> &ParentJsonObject, const FString &ReferenceKey) {
    if (!ParentJsonObject->HasTypedField<EJson::Object>(ReferenceKey)) {
        UE_LOG(LogReflection, Error, TEXT("Failed to load Object from property %s: property not found"), *ReferenceKey);

        return nullptr;
    }

    const TSharedPtr<FJsonObject> ReferenceObject = ParentJsonObject->GetObjectField(ReferenceKey);

    TObjectPtr<UObject> LoadedObject;
    LoadExport<UObject>(&ReferenceObject, LoadedObject);

    return LoadedObject;
}
