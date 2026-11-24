#include "Assets/MaterialAssetService.h"

#include "Assets/AssetOperations.h"
#include "Assets/AssetPathResolver.h"
#include "Assets/AssetTypes.h"
#include "Core/BoundedInput.h"
#include "Core/OwnedTemporaryFile.h"

#include <array>
#include <fstream>
#include <span>
#include <utility>

namespace PulseForge
{
	namespace
	{
		std::expected<std::filesystem::path, MaterialAssetError> ResolveMaterialPath(
			const AssetID& MaterialAsset,
			const std::filesystem::path& ProjectRoot,
			const AssetRegistry& Registry)
		{
			const auto Record = Registry.Find(MaterialAsset);
			if (!Record)
			{
				return std::unexpected(MaterialAssetError{
					MaterialAssetErrorCode::AssetNotFound,
					MaterialAsset,
					"Material asset UUID " + MaterialAsset.ToString() + " is not present in the project asset registry" });
			}
			if (!HasAssetTypeExtension(Record->ProjectRelativePath, AssetFileType::Material))
			{
				return std::unexpected(MaterialAssetError{
					MaterialAssetErrorCode::UnsupportedAssetType,
					MaterialAsset,
					"Asset UUID " + MaterialAsset.ToString() + " does not refer to a .material file" });
			}

			auto Path = AssetPathResolver::ResolveManagedSourcePath(ProjectRoot, Record->ProjectRelativePath);
			if (!Path)
			{
				return std::unexpected(MaterialAssetError{
					MaterialAssetErrorCode::PathResolutionFailed,
					MaterialAsset,
					Path.error().Message });
			}
			return *Path;
		}

		std::expected<std::string, MaterialAssetError> ReadMaterialSource(const std::filesystem::path& Path, const AssetID& Asset)
		{
			std::error_code Error;
			if (!std::filesystem::is_regular_file(Path, Error) || Error)
				return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::FileReadFailed, Asset,
					"Material source is missing or is not a regular file" });
			const uintmax_t Size = std::filesystem::file_size(Path, Error);
			if (Error)
				return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::FileReadFailed, Asset,
					"Could not inspect material source: " + Error.message() });
			if (Size > 1024 * 1024)
				return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::InvalidDocument, Asset,
					"Material source exceeds the 1 MiB size limit" });
			std::ifstream Input(Path, std::ios::binary);
			if (!Input.is_open())
				return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::FileReadFailed, Asset,
					"Could not open material source" });
			auto Bytes = Detail::ReadBoundedInput(Input, 1024 * 1024);
			if (!Bytes)
				return std::unexpected(MaterialAssetError{ Bytes.error().Code == Detail::BoundedInputErrorCode::TooLarge
						? MaterialAssetErrorCode::InvalidDocument : MaterialAssetErrorCode::FileReadFailed,
					Asset, "Could not read the complete material source" });
			return *Bytes;
		}


	}

	std::expected<AssetRecord, MaterialAssetError> MaterialAssetService::Create(
		AssetRegistry& Registry,
		const std::filesystem::path& ProjectRoot,
		const std::filesystem::path& ProjectRelativePath,
		const MaterialAssetDesc& Material)
	{
		if (!HasAssetTypeExtension(ProjectRelativePath, AssetFileType::Material))
			return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::UnsupportedAssetType, {}, "New material assets must use the .material extension" });

		const auto Serialized = MaterialAssetSerializer::Serialize(Material);
		if (!Serialized)
			return std::unexpected(Serialized.error());

		const std::span<const char> Characters(Serialized->data(), Serialized->size());
		auto Created = AssetOperations::CreateAssetFromBytes(
			Registry,
			ProjectRoot,
			std::as_bytes(Characters),
			ProjectRelativePath);
		if (!Created)
		{
			MaterialAssetError Error{
				Created.error().Code == AssetOperationErrorCode::CommittedWithCleanupFailure
					? MaterialAssetErrorCode::CommittedWithCleanupFailure
					: MaterialAssetErrorCode::AssetOperationFailed,
				{},
				Created.error().Message };
			Error.CommittedAsset = Created.error().CommittedAsset;
			Error.RecoveryPath = Created.error().RecoveryPath;
			if (Error.CommittedAsset)
				Error.Asset = Error.CommittedAsset->ID;
			return std::unexpected(std::move(Error));
		}
		return *Created;
	}

	std::expected<MaterialAssetDesc, MaterialAssetError> MaterialAssetService::Load(
		const AssetID& MaterialAsset,
		const std::filesystem::path& ProjectRoot,
		const AssetRegistry& Registry)
	{
		auto Snapshot = LoadSourceSnapshot(MaterialAsset, ProjectRoot, Registry);
		if (!Snapshot) return std::unexpected(std::move(Snapshot.error()));
		return std::move(Snapshot->Description);
	}

	std::expected<MaterialAssetSourceSnapshot, MaterialAssetError> MaterialAssetService::LoadSourceSnapshot(
		const AssetID& MaterialAsset, const std::filesystem::path& ProjectRoot, const AssetRegistry& Registry)
	{
		auto Path = ResolveMaterialPath(MaterialAsset, ProjectRoot, Registry);
		if (!Path) return std::unexpected(std::move(Path.error()));
		auto Bytes = ReadMaterialSource(*Path, MaterialAsset);
		if (!Bytes) return std::unexpected(std::move(Bytes.error()));
		auto Description = MaterialAssetSerializer::Deserialize(*Bytes);
		if (!Description)
		{
			Description.error().Asset = MaterialAsset;
			return std::unexpected(std::move(Description.error()));
		}
		return MaterialAssetSourceSnapshot{ std::move(*Description), std::move(*Bytes), std::move(*Path) };
	}

	std::expected<void, MaterialAssetError> MaterialAssetService::Save(
		const AssetID& MaterialAsset,
		const std::filesystem::path& ProjectRoot,
		const AssetRegistry& Registry,
		const MaterialAssetDesc& Material)
	{
		auto Path = ResolveMaterialPath(MaterialAsset, ProjectRoot, Registry);
		if (!Path)
			return std::unexpected(std::move(Path.error()));
		if (auto SaveResult = MaterialAssetSerializer::SaveToFile(Material, *Path); !SaveResult)
		{
			SaveResult.error().Asset = MaterialAsset;
			return std::unexpected(std::move(SaveResult.error()));
		}
		return {};
	}

	std::expected<std::string, MaterialAssetError> MaterialAssetService::SaveIfSourceUnchanged(
		const AssetID& MaterialAsset, const std::filesystem::path& ProjectRoot, const AssetRegistry& Registry,
		const MaterialAssetDesc& Material, std::string_view ExpectedSourceBytes)
	{
		auto Path = ResolveMaterialPath(MaterialAsset, ProjectRoot, Registry);
		if (!Path) return std::unexpected(std::move(Path.error()));
		auto CurrentBytes = ReadMaterialSource(*Path, MaterialAsset);
		if (!CurrentBytes) return std::unexpected(std::move(CurrentBytes.error()));
		if (*CurrentBytes != ExpectedSourceBytes)
			return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::SourceChanged, MaterialAsset,
				"Material source changed since this draft was loaded; reload or discard before saving" });

		if (auto Valid = ValidateMaterialAssetDescription(Material); !Valid)
		{
			Valid.error().Asset = MaterialAsset;
			return std::unexpected(std::move(Valid.error()));
		}
		const std::array<AssetID, 5> References{ Material.BaseColorTexture, Material.MetallicRoughnessTexture,
			Material.NormalTexture, Material.OcclusionTexture, Material.EmissiveTexture };
		for (const AssetID& Reference : References)
		{
			if (Reference.IsNil()) continue;
			const auto Record = Registry.Find(Reference);
			if (!Record || !HasAssetTypeExtension(Record->ProjectRelativePath, AssetFileType::Image))
				return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::UnsupportedAssetType, MaterialAsset,
					"A material texture reference is missing or does not identify a managed image asset" });
		}

		auto Serialized = MaterialAssetSerializer::Serialize(Material);
		if (!Serialized)
		{
			Serialized.error().Asset = MaterialAsset;
			return std::unexpected(std::move(Serialized.error()));
		}
		auto Temporary = OwnedTemporaryFile::CreateInDirectory(Path->parent_path(), ".pfmaterial-save-");
		if (!Temporary)
			return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::FileWriteFailed, MaterialAsset,
				Temporary.error() });
		if (auto Written = Temporary->WriteAndFlush(*Serialized); !Written)
			return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::FileWriteFailed, MaterialAsset, Written.error() });
		if (auto Published = Temporary->Publish(*Path); !Published)
			return std::unexpected(MaterialAssetError{ MaterialAssetErrorCode::FileReplaceFailed, MaterialAsset, Published.error() });
		return std::move(*Serialized);
	}
}
