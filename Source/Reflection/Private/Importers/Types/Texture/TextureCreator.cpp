
#include "Importers/Types/Texture/TextureCreator.h"

#include "Importers/Constructor/ImportIssues.h"

#include "Engine/TextureCube.h"
#include "Engine/TextureLightProfile.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/CanvasRenderTarget2D.h"
#include "Engine/VolumeTexture.h"
#include "MediaTexture.h"
#include "Factories/TextureFactory.h"
#include "Factories/TextureRenderTargetFactoryNew.h"
#include "Math/Float16.h"
#include "Settings/Runtime.h"
#include "Engine/EngineUtilities.h"
#include "Utilities/JsonHelpers.h"

bool FTextureCreator::Create(const FString& Type, const TSharedPtr<FJsonObject>& Export, TArray<uint8>& Data, UTexture*& OutTexture, const bool bVolumeSource) {
	if (Type == TEXT("Texture2D")) {
		return CreateTexture2D<UTexture2D>(OutTexture, Data, Export);
	}

	if (Type == TEXT("TextureLightProfile")) {
		return CreateTexture2D<UTextureLightProfile>(OutTexture, Data, Export);
	}

#if !UE4_23_BELOW
	if (Type == TEXT("Texture2DArray")) {
		return CreateTexture2DArray(OutTexture, Data, Export);
	}
#endif

	if (Type == TEXT("TextureCube")) {
		return CreateTextureCube(OutTexture, Data, Export);
	}

	if (Type == TEXT("VolumeTexture")) {
		return CreateVolumeTexture(OutTexture, Data, Export, bVolumeSource);
	}

	if (Type == TEXT("TextureRenderTarget2D") || Type == TEXT("CanvasRenderTarget2D")) {
		return CreateRenderTarget2D(OutTexture, Export);
	}

	if (Type == TEXT("MediaTexture")) {
		return CreateMediaTexture(OutTexture, Export);
	}

	UE_LOG(LogReflection, Error, TEXT("\"%s\" is a %s, which has no texture creator"), *AssetName, *Type);

	return false;
}

bool FTextureCreator::IsRawMipData() const {

#if !PLATFORM_WINDOWS
	return false;
#else
	return UseRawMipData;
#endif
}

bool FTextureCreator::RequireRawMipData(const TCHAR* What) const {
	if (IsRawMipData()) {
		return true;
	}

	UE_LOG(LogReflection, Error, TEXT("%s can only be rebuilt from raw mip data, which \"%s\" didn't come down as"), What, *AssetName);

	return false;
}

template <typename T>
bool FTextureCreator::CreateTexture2D(UTexture*& OutTexture, TArray<uint8>& Data, const TSharedPtr<FJsonObject>& Export) {
	UTexture2D* Texture2D;

	if (IsRawMipData()) {
		Texture2D = NewObject<T>(Package, T::StaticClass(), *AssetName, RF_Standalone | RF_Public);
	} else {
		UTextureFactory* TextureFactory = NewObject<UTextureFactory>();
		TextureFactory->AddToRoot();
		TextureFactory->SuppressImportOverwriteDialog();

		const uint8* ImageData = Data.GetData();
		Texture2D = Cast<T>(TextureFactory->FactoryCreateBinary(T::StaticClass(), Package, *AssetName, RF_Standalone | RF_Public, nullptr,
			*FPaths::GetExtension(AssetName + ".png").ToLower(), ImageData, ImageData + Data.Num(), GWarn));
	}

	if (Texture2D == nullptr) {
		return false;
	}

	DeserializeTexture2D(Texture2D, Export);

	if (!IsRawMipData()
		&& GReflectionRuntime.IsOlderUE4Target()
		&&
		(
			Texture2D->LODGroup == TEXTUREGROUP_CharacterNormalMap
			|| Texture2D->LODGroup == TEXTUREGROUP_VehicleNormalMap
			|| Texture2D->LODGroup == TEXTUREGROUP_WorldNormalMap
			|| Texture2D->CompressionSettings == TC_Normalmap
		)) {

		const int32 Width = Texture2D->Source.GetSizeX();
		const int32 Height = Texture2D->Source.GetSizeY();

		uint8* Src = Texture2D->Source.LockMip(0);
		for (int32 i = 0, n = Width * Height; i < n; i++)
		{
			uint8* p = Src + i * 4;
			const uint8 R = p[2], G = p[1], A = p[3];
			p[0] = R; p[1] = G; p[2] = A; p[3] = 255;
		}

		Texture2D->Source.UnlockMip(0);
	}

	else {
		SetPlatformData(Texture2D, new FTexturePlatformData());
	}

	if (HasSingleMip(Export)) {
		Texture2D->MipGenSettings = TMGS_NoMipmaps;
	}

	if (IsRawMipData()) {
		FTextureCookedLayout Cooked;
		if (!GetCookedLayout(Export, 1, Cooked)) {
			return false;
		}

		if (FTexturePlatformData* PlatformData = GetPlatformData(Texture2D)) {
			PlatformData->PixelFormat = Cooked.PixelFormat;
		}

		if (!BuildSourceFromRawMip(Texture2D, Data, Cooked)) {
			return false;
		}
	}

	OutTexture = Texture2D;

	return true;
}

#if !UE4_23_BELOW
bool FTextureCreator::CreateTexture2DArray(UTexture*& OutTexture2DArray, TArray<uint8>& Data, const TSharedPtr<FJsonObject>& Export) {
	if (!RequireRawMipData(TEXT("An array"))) {
		return false;
	}

	UTexture2DArray* Texture2DArray = NewObject<UTexture2DArray>(Package, UTexture2DArray::StaticClass(), *AssetName, RF_Public | RF_Standalone);

	DeserializeTexture(Texture2DArray, Export);
	SetPlatformData(Texture2DArray, new FTexturePlatformData());

	FTextureCookedLayout Cooked;
	if (!GetCookedArrayLayout(Export, Cooked)) {
		return false;
	}

	if (FTexturePlatformData* PlatformData = GetPlatformData(Texture2DArray)) {
		PlatformData->PixelFormat = Cooked.PixelFormat;
	}

	if (HasSingleMip(Export)) {
		Texture2DArray->MipGenSettings = TMGS_NoMipmaps;
	}

	if (!BuildSourceFromRawMip(Texture2DArray, Data, Cooked)) {
		return false;
	}

	OutTexture2DArray = Texture2DArray;

	return true;
}
#endif

bool FTextureCreator::CreateTextureCube(UTexture*& OutTextureCube, TArray<uint8>& Data, const TSharedPtr<FJsonObject>& Export) {
	if (!RequireRawMipData(TEXT("A cube"))) {
		return false;
	}

	UTextureCube* TextureCube = NewObject<UTextureCube>(Package, UTextureCube::StaticClass(), *AssetName, RF_Public | RF_Standalone);

	DeserializeTexture(TextureCube, Export);
	SetPlatformData(TextureCube, new FTexturePlatformData());

	FTextureCookedLayout Cooked;
	if (!GetCookedLayout(Export, 6, Cooked)) {
		return false;
	}

	if (FTexturePlatformData* PlatformData = GetPlatformData(TextureCube)) {
		PlatformData->PixelFormat = Cooked.PixelFormat;
	}

	if (HasSingleMip(Export)) {
		TextureCube->MipGenSettings = TMGS_NoMipmaps;
	}

	if (!BuildSourceFromRawMip(TextureCube, Data, Cooked)) {
		return false;
	}

	OutTextureCube = TextureCube;

	return true;
}

namespace ReflectionVolumeSource {
	constexpr int32 HeaderSize = 20;

	bool ReadHeader(const TArray<uint8>& Data, FTextureCookedLayout& OutMip) {
		if (Data.Num() < HeaderSize || FMemory::Memcmp(Data.GetData(), "RVT\1", 4) != 0) {
			return false;
		}

		const auto ReadUInt = [&Data](const int32 Offset) {
			return uint32(Data[Offset]) | (uint32(Data[Offset + 1]) << 8)
				| (uint32(Data[Offset + 2]) << 16) | (uint32(Data[Offset + 3]) << 24);
		};

		switch (ReadUInt(16)) {
			case 1: OutMip.Source.SourceFormat = TSF_BGRA8; OutMip.Source.BytesPerVoxel = 4; break;
			case 2: OutMip.Source.SourceFormat = TSF_G8; OutMip.Source.BytesPerVoxel = 1; break;
			case 3: OutMip.Source.SourceFormat = TSF_RGBA16; OutMip.Source.BytesPerVoxel = 8; break;
			case 4: OutMip.Source.SourceFormat = TSF_RGBA16F; OutMip.Source.BytesPerVoxel = 8; break;
			case 5:
#if UE5_4_BEYOND
				OutMip.Source.SourceFormat = TSF_RGBA32F;
#else
				OutMip.Source.SourceFormat = TSF_RGBA16F;
#endif
				OutMip.Source.BytesPerVoxel = 16;
				break;
			default:
				return false;
		}

		const uint32 SizeX = ReadUInt(4);
		const uint32 SizeY = ReadUInt(8);
		const uint32 SizeZ = ReadUInt(12);
		const uint64 SliceVoxels = uint64(SizeX) * SizeY;
		const int32 PayloadSize = Data.Num() - HeaderSize;
		const uint64 Voxels = PayloadSize / OutMip.Source.BytesPerVoxel;
		if (SliceVoxels == 0 || SizeZ == 0 || PayloadSize % OutMip.Source.BytesPerVoxel != 0
			|| Voxels % SliceVoxels != 0 || Voxels / SliceVoxels != SizeZ) {
			return false;
		}

		OutMip.SizeX = SizeX;
		OutMip.SizeY = SizeY;
		OutMip.SizeZ = SizeZ;
		return true;
	}
}

bool FTextureCreator::CreateVolumeTexture(UTexture*& OutVolumeTexture, const TArray<uint8>& Data, const TSharedPtr<FJsonObject>& Export, const bool bVolumeSource) {
	FTextureCookedLayout Cooked;
	FTextureCookedLayout Mip;

	if (bVolumeSource) {
		if (!ReflectionVolumeSource::ReadHeader(Data, Mip)) {
			UE_LOG(LogReflection, Error, TEXT("Invalid volume texture payload for \"%s\""), *AssetName);
			return false;
		}

		Export->TryGetNumberField(TEXT("SizeX"), Cooked.SizeX);
		Export->TryGetNumberField(TEXT("SizeY"), Cooked.SizeY);
		int64 MipPayload;
		GetFirstMipDescription(Export, Cooked.SizeZ, MipPayload);
	} else {
		if (!IsRawMipData()) {
			UE_LOG(LogReflection, Error, TEXT("Update Mirror to import volume texture \"%s\" on this platform"), *AssetName);
			return false;
		}

		if (!GetCookedLayout(Export, 0, Cooked)) {
			return false;
		}
		Cooked.SlicesHalvePerMip = true;
	}

	UVolumeTexture* VolumeTexture = NewObject<UVolumeTexture>(Package, UVolumeTexture::StaticClass(), *AssetName, RF_Public | RF_Standalone);
	DeserializeTexture(VolumeTexture, Export);

	if (HasSingleMip(Export)) {
		VolumeTexture->MipGenSettings = TMGS_NoMipmaps;
	}

	if (bVolumeSource) {
		const uint8* Voxels = Data.GetData() + ReflectionVolumeSource::HeaderSize;
#if !UE5_4_BEYOND
		TArray<FFloat16> HalfVoxels;
		if (Mip.Source.BytesPerVoxel == 16) {
			const int32 NumChannels = (Data.Num() - ReflectionVolumeSource::HeaderSize) / sizeof(float);
			HalfVoxels.SetNumUninitialized(NumChannels);
			for (int32 Index = 0; Index < NumChannels; ++Index) {
				float Value;
				FMemory::Memcpy(&Value, Voxels + Index * sizeof(float), sizeof(float));
				HalfVoxels[Index] = Value;
			}
			Voxels = reinterpret_cast<const uint8*>(HalfVoxels.GetData());
		}
#endif
		VolumeTexture->Source.Init(Mip.SizeX, Mip.SizeY, Mip.SizeZ, 1, Mip.Source.SourceFormat, Voxels);
		ReportReducedMip(VolumeTexture, Cooked, Mip);
	} else if (!BuildSourceFromRawMip(VolumeTexture, Data, Cooked)) {
		return false;
	}

	if (VolumeTexture->LODGroup == 255) {
		VolumeTexture->LODGroup = TEXTUREGROUP_World;
	}

	OutVolumeTexture = VolumeTexture;

	return true;
}

bool FTextureCreator::CreateRenderTarget2D(UTexture*& OutRenderTarget2D, const TSharedPtr<FJsonObject>& Export) {
	UTextureRenderTargetFactoryNew* TextureFactory = NewObject<UTextureRenderTargetFactoryNew>();
	TextureFactory->AddToRoot();
	FString Kind;
	const bool bCanvas = Export.IsValid() && Export->TryGetStringField(TEXT("Type"), Kind) && Kind == TEXT("CanvasRenderTarget2D");
	UClass* Wanted = bCanvas ? UCanvasRenderTarget2D::StaticClass() : UTextureRenderTarget2D::StaticClass();

	if (UObject* Before = StaticFindObjectFast(nullptr, Package, FName(*AssetName))) {
		if (Before->GetClass() != Wanted) {
			Before->ClearFlags(RF_Standalone | RF_Public);
			Before->Rename(*MakeUniqueObjectName(GetTransientPackage(), Before->GetClass(), Before->GetFName()).ToString(), GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional | REN_ForceNoResetLoaders);
		}
	}

	UTextureRenderTarget2D* RenderTarget2D = bCanvas
		? NewObject<UCanvasRenderTarget2D>(Package, FName(*AssetName), RF_Standalone | RF_Public)
		: Cast<UTextureRenderTarget2D>(TextureFactory->FactoryCreateNew(UTextureRenderTarget2D::StaticClass(), Package, *AssetName, RF_Standalone | RF_Public, nullptr, GWarn));

	if (RenderTarget2D == nullptr) {
		return false;
	}

	DeserializeTexture(RenderTarget2D, Export);

	const TSharedPtr<FJsonObject> Properties = GetProperties(Export);

	int SizeX;
	if (Properties->TryGetNumberField(TEXT("SizeX"), SizeX)) RenderTarget2D->SizeX = SizeX;
	int SizeY;
	if (Properties->TryGetNumberField(TEXT("SizeY"), SizeY)) RenderTarget2D->SizeY = SizeY;

	FString AddressX;
	if (Properties->TryGetStringField(TEXT("AddressX"), AddressX)) RenderTarget2D->AddressX = static_cast<TextureAddress>(StaticEnum<TextureAddress>()->GetValueByNameString(AddressX));
	FString AddressY;
	if (Properties->TryGetStringField(TEXT("AddressY"), AddressY)) RenderTarget2D->AddressY = static_cast<TextureAddress>(StaticEnum<TextureAddress>()->GetValueByNameString(AddressY));
	FString RenderTargetFormat;
	if (Properties->TryGetStringField(TEXT("RenderTargetFormat"), RenderTargetFormat)) RenderTarget2D->RenderTargetFormat = static_cast<ETextureRenderTargetFormat>(StaticEnum<ETextureRenderTargetFormat>()->GetValueByNameString(RenderTargetFormat));

	bool bAutoGenerateMips = false;
	if (Properties->TryGetBoolField(TEXT("bAutoGenerateMips"), bAutoGenerateMips)) RenderTarget2D->bAutoGenerateMips = bAutoGenerateMips;
	
#if !UE4_22_BELOW
	if (bAutoGenerateMips) {
		FString MipsSamplerFilter;

		if (Properties->TryGetStringField(TEXT("MipsSamplerFilter"), MipsSamplerFilter))
			RenderTarget2D->MipsSamplerFilter = static_cast<TextureFilter>(StaticEnum<TextureFilter>()->GetValueByNameString(MipsSamplerFilter));
	}
#endif

	OutRenderTarget2D = RenderTarget2D;

	return true;
}

bool FTextureCreator::CreateMediaTexture(UTexture*& OutMediaTexture, const TSharedPtr<FJsonObject>& Export) {
	UMediaTexture* MediaTexture = NewObject<UMediaTexture>(Package, *AssetName, RF_Standalone | RF_Public);

	if (MediaTexture == nullptr) {
		return false;
	}

	DeserializeTexture(MediaTexture, Export);

	OutMediaTexture = MediaTexture;

	return true;
}

int64 FTextureCookedLayout::GetEncodedSize() const {
	return Source.GetEncodedSliceSize(SizeX, SizeY) * SizeZ;
}

bool FTextureCookedLayout::DropMip() {
	
	const int32 Smallest = Source.BlockDim;

	if (SizeX <= Smallest && SizeY <= Smallest && (!SlicesHalvePerMip || SizeZ == 1)) {
		return false;
	}

	SizeX = FMath::Max(Smallest, SizeX / 2);
	SizeY = FMath::Max(Smallest, SizeY / 2);

	if (SlicesHalvePerMip) {
		SizeZ = FMath::Max(1, SizeZ / 2);
	}

	return true;
}

bool FTextureCreator::GetCookedLayout(const TSharedPtr<FJsonObject>& Export, const int32 FallbackSlices, FTextureCookedLayout& OutCooked) const {
	int32 SizeX = 0;
	int32 ReportedSizeY = 0;

	Export->TryGetNumberField(TEXT("SizeX"), SizeX);
	Export->TryGetNumberField(TEXT("SizeY"), ReportedSizeY);

	int32 MipSlices = 0;
	int64 MipPayload = 0;
	GetFirstMipDescription(Export, MipSlices, MipPayload);

	int32 Slices = MipSlices > 1 ? MipSlices : 0;

	if (Slices <= 0 && (!Export->TryGetNumberField(TEXT("SizeZ"), Slices) || Slices <= 0)) {
		Slices = FallbackSlices > 0 ? FallbackSlices : GetReportedSliceCount(Export);

		if (Slices <= 0) {
			Slices = SizeX > 0 ? ReportedSizeY / SizeX : 0;

			UE_LOG(LogReflection, Warning, TEXT("\"%s\" was sent without a slice count, reading %d off its width. Update Mirror to import this reliably."), *AssetName, Slices);
		}
	}

	if (Slices <= 0) {
		UE_LOG(LogReflection, Error, TEXT("\"%s\" was cooked at an unusable size (%d x %d over %d slices)"), *AssetName, SizeX, ReportedSizeY, Slices);

		return false;
	}

	int32 SizeY = ReportedSizeY;

	FTextureSourceLayout Layout;
	FString PixelFormatName;
	Export->TryGetStringField(TEXT("PixelFormat"), PixelFormatName);

	if (MipSlices <= 1 && MipPayload > 0 && FTextureFormats::GetLayout(FTextureFormats::FromName(PixelFormatName), Layout)
		&& Layout.GetEncodedSliceSize(SizeX, ReportedSizeY) == MipPayload) {
		SizeY = ReportedSizeY / Slices;

		if (SizeY * Slices != ReportedSizeY) {
			UE_LOG(LogReflection, Error, TEXT("\"%s\" was cooked at an unusable size (%d x %d over %d slices)"), *AssetName, SizeX, ReportedSizeY, Slices);

			return false;
		}
	}

	return ReadCookedLayout(Export, SizeX, SizeY, Slices, OutCooked);
}

void FTextureCreator::GetFirstMipDescription(const TSharedPtr<FJsonObject>& Export, int32& OutSlices, int64& OutPayload) {
	OutSlices = 0;
	OutPayload = 0;

	const TArray<TSharedPtr<FJsonValue>>* Mips;
	if (!Export->TryGetArrayField(TEXT("Mips"), Mips) || Mips->Num() == 0) return;

	const TSharedPtr<FJsonObject> Mip = (*Mips)[0]->AsObject();
	if (!Mip.IsValid()) return;

	Mip->TryGetNumberField(TEXT("SizeZ"), OutSlices);

	const TSharedPtr<FJsonObject>* BulkData;
	if (Mip->TryGetObjectField(TEXT("BulkData"), BulkData)) {
		(*BulkData)->TryGetNumberField(TEXT("ElementCount"), OutPayload);
	}
}

bool FTextureCreator::GetCookedArrayLayout(const TSharedPtr<FJsonObject>& Export, FTextureCookedLayout& OutCooked) const {
	int32 SizeX = 0;
	int32 SizeY = 0;

	Export->TryGetNumberField(TEXT("SizeX"), SizeX);
	Export->TryGetNumberField(TEXT("SizeY"), SizeY);

	const int32 Slices = GetReportedSliceCount(Export);

	return ReadCookedLayout(Export, SizeX, SizeY, Slices > 0 ? Slices : 1, OutCooked);
}

bool FTextureCreator::ReadCookedLayout(const TSharedPtr<FJsonObject>& Export, const int32 SizeX, const int32 SizeY, const int32 Slices, FTextureCookedLayout& OutCooked) const {
	OutCooked.SizeX = SizeX;
	OutCooked.SizeY = SizeY;
	OutCooked.SizeZ = Slices;

	FString PixelFormatName;
	Export->TryGetStringField(TEXT("PixelFormat"), PixelFormatName);
	OutCooked.PixelFormat = FTextureFormats::FromName(PixelFormatName);

	if (SizeX <= 0 || SizeY <= 0 || Slices <= 0) {
		UE_LOG(LogReflection, Error, TEXT("\"%s\" was cooked at an unusable size (%d x %d over %d slices)"), *AssetName, SizeX, SizeY, Slices);

		return false;
	}

	if (!FTextureFormats::GetLayout(OutCooked.PixelFormat, OutCooked.Source)) {
		UE_LOG(LogReflection, Error, TEXT("\"%s\" was cooked as %s, which has no source format mapping yet"), *AssetName, *PixelFormatName);

		return false;
	}

	return true;
}

int32 FTextureCreator::GetReportedSliceCount(const TSharedPtr<FJsonObject>& Export) {
	
	uint32 PackedData = 0;
	if (Export->TryGetNumberField(TEXT("PackedData"), PackedData)) {
		constexpr uint32 SliceMask = (1u << 30) - 1u;

		return static_cast<int32>(PackedData & SliceMask);
	}

	int32 NumSlices = 0;
	Export->TryGetNumberField(TEXT("NumSlices"), NumSlices);

	return NumSlices;
}

bool FTextureCreator::BuildSourceFromRawMip(UTexture* Texture, const TArray<uint8>& Data, const FTextureCookedLayout& Cooked) const {
	
	FTextureCookedLayout Mip = Cooked;

	const int64 DecodedPayload = static_cast<int64>(Cooked.SizeX) * Cooked.SizeY * Cooked.SizeZ * 4;

	if (Data.Num() != Cooked.GetEncodedSize() && Data.Num() == DecodedPayload) {
		Texture->Source.Init(Cooked.SizeX, Cooked.SizeY, Cooked.SizeZ, 1, TSF_BGRA8, Data.GetData());

		if (Texture->LODGroup == 255) {
			Texture->LODGroup = TEXTUREGROUP_World;
		}

		Texture->UpdateResource();
		FlushRenderingCommands();

		return true;
	}

	while (Data.Num() != Mip.GetEncodedSize()) {
		if (!Mip.DropMip()) {
			UE_LOG(LogReflection, Error, TEXT("\"%s\" came back with %d bytes, which matches no mip of a %d x %d x %d %s texture"), *AssetName, Data.Num(), Cooked.SizeX, Cooked.SizeY, Cooked.SizeZ, *UTexture::GetPixelFormatEnum()->GetNameStringByValue(Cooked.PixelFormat));

			return false;
		}
	}

	ReportReducedMip(Texture, Cooked, Mip);

	TUniquePtr<uint8[]> Decoded;
	const uint8* SourceData = Data.GetData();
	if (Mip.Source.RequiresDecode) {
		const int64 EncodedSliceSize = Mip.Source.GetEncodedSliceSize(Mip.SizeX, Mip.SizeY);
		const int64 DecodedSliceSize = Mip.Source.GetDecodedSliceSize(Mip.SizeX, Mip.SizeY);
		Decoded.Reset(new uint8[DecodedSliceSize * Mip.SizeZ]);

		for (int32 SliceIndex = 0; SliceIndex < Mip.SizeZ; SliceIndex++) {
			FTextureFormats::Decode(Data.GetData() + EncodedSliceSize * SliceIndex,
				Decoded.Get() + DecodedSliceSize * SliceIndex, Mip.SizeX, Mip.SizeY, DecodedSliceSize, Mip.PixelFormat);
		}
		SourceData = Decoded.Get();
	}

	Texture->Source.Init(Mip.SizeX, Mip.SizeY, Mip.SizeZ, 1, Mip.Source.SourceFormat, SourceData);

	if (Texture->LODGroup == 255) {
		Texture->LODGroup = TEXTUREGROUP_World;
	}

	return true;
}

void FTextureCreator::ReportReducedMip(UTexture* Texture, const FTextureCookedLayout& Cooked, const FTextureCookedLayout& Mip) const {
	if (Mip.SizeX < Cooked.SizeX || Mip.SizeY < Cooked.SizeY || Mip.SizeZ < Cooked.SizeZ) {
		UE_LOG(LogReflection, Error, TEXT("\"%s\" only had mip data down at %d x %d x %d, importing that instead of %d x %d x %d"), *AssetName, Mip.SizeX, Mip.SizeY, Mip.SizeZ, Cooked.SizeX, Cooked.SizeY, Cooked.SizeZ);

		FImportIssues::ReportFor(
			AssetName,
			Package != nullptr ? Package->GetName() : FString(),
			Texture != nullptr ? Texture->GetClass()->GetName() : FString(),
			EImportIssue::Data,
			FString::Printf(
				TEXT("Imported at %d x %d x %d instead of %d x %d x %d"),
				Mip.SizeX, Mip.SizeY, Mip.SizeZ, Cooked.SizeX, Cooked.SizeY, Cooked.SizeZ
			),
			TEXT("The mips above that one weren't in a mounted pak, so this is all there was to import.")
		);
	}
}

void FTextureCreator::DeserializeTexture(UTexture* Texture, const TSharedPtr<FJsonObject>& Export) const {
	if (Texture == nullptr) return;

	const TSharedPtr<FJsonObject> Properties = RemovePropertiesShared(GetProperties(Export), {
		"ImportedSize",
		"LODBias"
	});
	FString Group;
	if (Properties->TryGetStringField(TEXT("LODGroup"), Group)) {
		Group.RemoveFromStart(TEXT("TextureGroup::"));
		if (Group.StartsWith(TEXT("TEXTUREGROUP_Project"))) {
			const UEnum* Groups = StaticEnum<TextureGroup>();
			bool bAvailable = false;
			for (int32 Index = 0; Index < Groups->NumEnums(); ++Index) {
				if (Groups->GetNameStringByIndex(Index) == Group) {
					bAvailable = true;
					break;
				}
			}
			
			if (!bAvailable) {
				Properties->RemoveField(TEXT("LODGroup"));
				UE_LOG(LogReflection, Display, TEXT("\"%s\" uses the target LOD group because %s is unavailable"), *AssetName, *Group);
			}
		}
	}

	GetObjectSerializer()->DeserializeObjectProperties(Properties, Texture);
}

void FTextureCreator::DeserializeTexture2D(UTexture2D* Texture2D, const TSharedPtr<FJsonObject>& Export) const {
	if (Texture2D == nullptr) return;

	DeserializeTexture(Texture2D, Export);

	const TSharedPtr<FJsonObject> Properties = GetProperties(Export);

	FString AddressX;
	FString AddressY;
	bool bHasBeenPaintedInEditor;

	if (Properties->TryGetStringField(TEXT("AddressX"), AddressX)) Texture2D->AddressX = static_cast<TextureAddress>(StaticEnum<TextureAddress>()->GetValueByNameString(AddressX));
	if (Properties->TryGetStringField(TEXT("AddressY"), AddressY)) Texture2D->AddressY = static_cast<TextureAddress>(StaticEnum<TextureAddress>()->GetValueByNameString(AddressY));
	if (Properties->TryGetBoolField(TEXT("bHasBeenPaintedInEditor"), bHasBeenPaintedInEditor)) Texture2D->bHasBeenPaintedInEditor = bHasBeenPaintedInEditor;

	int FirstResourceMemMip;
	int LevelIndex;

	if (Properties->TryGetNumberField(TEXT("FirstResourceMemMip"), FirstResourceMemMip)) Texture2D->FirstResourceMemMip = FirstResourceMemMip;
	if (Properties->TryGetNumberField(TEXT("LevelIndex"), LevelIndex)) Texture2D->LevelIndex = LevelIndex;

	FTexturePlatformData* PlatformData = GetPlatformData(Texture2D);
	if (PlatformData == nullptr) return;

	int SizeX;
	int SizeY;
#if !UE4_23_BELOW
	uint32 PackedData;
#endif
	FString PixelFormat;

	if (Export->TryGetNumberField(TEXT("SizeX"), SizeX)) PlatformData->SizeX = SizeX;
	if (Export->TryGetNumberField(TEXT("SizeY"), SizeY)) PlatformData->SizeY = SizeY;
	
#if UE4_23_BELOW
	int NumSlices;
	if (Export->TryGetNumberField(TEXT("NumSlices"), NumSlices)) PlatformData->NumSlices = NumSlices;
#else
	if (Export->TryGetNumberField(TEXT("PackedData"), PackedData)) PlatformData->PackedData = PackedData;
#endif
	if (Export->TryGetStringField(TEXT("PixelFormat"), PixelFormat)) PlatformData->PixelFormat = FTextureFormats::FromName(PixelFormat);
}

bool FTextureCreator::HasSingleMip(const TSharedPtr<FJsonObject>& Export) {
	const TArray<TSharedPtr<FJsonValue>>* Mips;

	return Export->TryGetArrayField(TEXT("Mips"), Mips) && Mips->Num() == 1;
}

TSharedPtr<FJsonObject> FTextureCreator::GetProperties(const TSharedPtr<FJsonObject>& Export) {
	const TSharedPtr<FJsonObject>* Properties = nullptr;

	if (Export.IsValid() && Export->TryGetObjectField(TEXT("Properties"), Properties)) {
		return *Properties;
	}

	return MakeShared<FJsonObject>();
}
