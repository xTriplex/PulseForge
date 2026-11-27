#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BlueprintSourceLayout.h"

#include <algorithm>
#include <array>
#include <limits>
#include <queue>
#include <system_error>
#include <unordered_map>

namespace PulseForge
{
	namespace
	{
		AssetRegistryIssue MakeIssue(
			AssetRegistryIssueCode Code,
			std::filesystem::path Path,
			std::string Message,
			std::filesystem::path RelatedPath = {})
		{
			return { Code, std::move(Path), std::move(RelatedPath), std::move(Message) };
		}

		std::string PathForMessage(const std::filesystem::path& Path)
		{
			const std::u8string UTF8Path = Path.generic_u8string();
			return { reinterpret_cast<const char*>(UTF8Path.data()), UTF8Path.size() };
		}

		bool HasRecoverableBlueprintGraph(const std::filesystem::path& ProjectRoot, const AssetID& Asset)
		{
			const std::array<std::filesystem::path, 3> Components{
				".pulseforge", "blueprint-graphs", Asset.ToString() + ".pfg" };
			std::filesystem::path Current = ProjectRoot;
			for (size_t Index = 0; Index < Components.size(); ++Index)
			{
				Current /= Components[Index];
				std::error_code Error;
				const auto Status = std::filesystem::symlink_status(Current, Error);
				if (Error || Status.type() == std::filesystem::file_type::not_found || std::filesystem::is_symlink(Status))
					return false;
				const bool IsFile = Index + 1 == Components.size();
				if ((IsFile && !std::filesystem::is_regular_file(Status)) ||
					(!IsFile && !std::filesystem::is_directory(Status))) return false;
			}
			return true;
		}
	} // namespace

	std::expected<void, AssetRegistryError> AssetRegistry::Rebuild(
		const std::filesystem::path& ProjectRoot, std::stop_token CancellationToken)
	{
		AssetRegistryError Error;
		const auto Cancel = [&]() -> std::expected<void, AssetRegistryError>
		{
			Error.Issues.push_back(MakeIssue(AssetRegistryIssueCode::Cancelled, {}, "Asset registry scan was cancelled"));
			return std::unexpected(std::move(Error));
		};
		if (CancellationToken.stop_requested()) return Cancel();
		if (ProjectRoot.empty())
		{
			Error.Issues.push_back(MakeIssue(
				AssetRegistryIssueCode::InvalidProjectRoot,
				{},
				"Project root path must not be empty"));
			return std::unexpected(std::move(Error));
		}

		std::error_code FileError;
		const std::filesystem::path AbsoluteProjectRoot =
			std::filesystem::absolute(ProjectRoot, FileError).lexically_normal();
		if (FileError || !std::filesystem::is_directory(AbsoluteProjectRoot, FileError) || FileError)
		{
			Error.Issues.push_back(MakeIssue(
				AssetRegistryIssueCode::InvalidProjectRoot,
				ProjectRoot,
				"Project root is not an accessible directory: " + PathForMessage(ProjectRoot)));
			return std::unexpected(std::move(Error));
		}

		const std::filesystem::path AssetRoot = AbsoluteProjectRoot / "Assets";
		FileError.clear();
		const std::filesystem::file_status AssetRootStatus = std::filesystem::symlink_status(AssetRoot, FileError);
		if (FileError || AssetRootStatus.type() == std::filesystem::file_type::not_found)
		{
			Error.Issues.push_back(MakeIssue(
				AssetRegistryIssueCode::MissingAssetDirectory,
				"Assets",
				"Project must contain an accessible Assets directory: " + PathForMessage(AssetRoot)));
			return std::unexpected(std::move(Error));
		}
		if (std::filesystem::is_symlink(AssetRootStatus))
		{
			Error.Issues.push_back(MakeIssue(
				AssetRegistryIssueCode::UnsupportedEntry,
				"Assets",
				"Project Assets directory must not be a symbolic link: " + PathForMessage(AssetRoot)));
			return std::unexpected(std::move(Error));
		}
		if (!std::filesystem::is_directory(AssetRootStatus))
		{
			Error.Issues.push_back(MakeIssue(
				AssetRegistryIssueCode::MissingAssetDirectory,
				"Assets",
				"Project must contain an accessible Assets directory: " + PathForMessage(AssetRoot)));
			return std::unexpected(std::move(Error));
		}

		std::vector<std::filesystem::path> SourceFiles;
		std::vector<std::filesystem::path> SidecarFiles;
		std::filesystem::recursive_directory_iterator Iterator(AssetRoot, FileError);
		const std::filesystem::recursive_directory_iterator End;
		if (FileError)
		{
			Error.Issues.push_back(MakeIssue(
				AssetRegistryIssueCode::AssetScanFailed,
				"Assets",
				"Could not enumerate project assets: " + FileError.message()));
			return std::unexpected(std::move(Error));
		}

		while (Iterator != End)
		{
			if (CancellationToken.stop_requested()) return Cancel();
			const std::filesystem::directory_entry Entry = *Iterator;
			const std::filesystem::path RelativePath = Entry.path().lexically_relative(AbsoluteProjectRoot);
			const std::filesystem::file_status Status = Entry.symlink_status(FileError);
			if (FileError)
			{
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::AssetScanFailed,
					RelativePath,
					"Could not inspect project asset entry: " + FileError.message()));
				FileError.clear();
			}
			else if (std::filesystem::is_symlink(Status))
			{
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::UnsupportedEntry,
					RelativePath,
					"Symbolic links are not registered as managed assets: " + PathForMessage(RelativePath)));
			}
			else if (std::filesystem::is_regular_file(Status))
			{
				if (IsImportProvenanceSidecarPath(Entry.path()))
				{
					// Import receipts are generated provenance, not managed source assets or UUID sidecars.
				}
				else if (IsMetadataSidecarPath(Entry.path())) SidecarFiles.push_back(Entry.path());
				else
					SourceFiles.push_back(Entry.path());
			}
			else if (!std::filesystem::is_directory(Status))
			{
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::UnsupportedEntry,
					RelativePath,
					"Unsupported filesystem entry in project Assets directory: " + PathForMessage(RelativePath)));
			}

			Iterator.increment(FileError);
			if (FileError)
			{
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::AssetScanFailed,
					"Assets",
					"Could not continue enumerating project assets: " + FileError.message()));
				break;
			}
		}

		const auto SortByPath = [](const std::filesystem::path& First, const std::filesystem::path& Second)
		{ return First.generic_u8string() < Second.generic_u8string(); };
		if (CancellationToken.stop_requested()) return Cancel();
		std::sort(SourceFiles.begin(), SourceFiles.end(), SortByPath);
		std::sort(SidecarFiles.begin(), SidecarFiles.end(), SortByPath);
		if (CancellationToken.stop_requested()) return Cancel();
		std::unordered_map<std::filesystem::path, std::filesystem::path> SidecarsBySourcePath;
		SidecarsBySourcePath.reserve(SidecarFiles.size());
		for (const std::filesystem::path& SidecarPath : SidecarFiles)
			SidecarsBySourcePath.try_emplace(SidecarPath.parent_path() / SidecarPath.stem(), SidecarPath);

		for (const std::filesystem::path& SourcePath : SourceFiles)
		{
			if (CancellationToken.stop_requested()) return Cancel();
			const auto Sidecar = SidecarsBySourcePath.find(SourcePath);
			const std::filesystem::path SidecarPath =
				Sidecar != SidecarsBySourcePath.end() ? Sidecar->second : AssetMetadataSerializer::GetSidecarPath(SourcePath);
			FileError.clear();
			const std::filesystem::file_status SidecarStatus = std::filesystem::symlink_status(SidecarPath, FileError);
			if (FileError == std::errc::no_such_file_or_directory ||
				(!FileError && SidecarStatus.type() == std::filesystem::file_type::not_found))
			{
				const std::filesystem::path RelativePath = SourcePath.lexically_relative(AbsoluteProjectRoot);
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::MissingMetadata,
					RelativePath,
					"Managed source asset has no adjacent .meta file: " + PathForMessage(RelativePath)));
			}
			else if (FileError)
			{
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::AssetScanFailed,
					SourcePath.lexically_relative(AbsoluteProjectRoot),
					"Could not check adjacent asset metadata: " + FileError.message()));
			}
			else if (std::filesystem::is_symlink(SidecarStatus) || !std::filesystem::is_regular_file(SidecarStatus))
			{
				const std::filesystem::path RelativePath = SourcePath.lexically_relative(AbsoluteProjectRoot);
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::InvalidMetadata,
					RelativePath,
					"Adjacent asset metadata must be a regular, non-symlink file: " + PathForMessage(RelativePath)));
			}
		}

		std::unordered_map<AssetID, AssetRecord, UUIDHash> RebuiltAssets;
		AssetSourceByteAccounting SourceByteAccounting;
		RebuiltAssets.reserve(SidecarFiles.size());
		for (const std::filesystem::path& SidecarPath : SidecarFiles)
		{
			if (CancellationToken.stop_requested()) return Cancel();
			std::filesystem::path SourcePath = SidecarPath;
			SourcePath.replace_extension();
			if (IsMetadataSidecarPath(SourcePath))
			{
				const std::filesystem::path RelativePath = SidecarPath.lexically_relative(AbsoluteProjectRoot);
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::UnsupportedEntry,
					RelativePath,
					"The .meta suffix is reserved for sidecar files and cannot identify a source asset: " +
						PathForMessage(RelativePath)));
				continue;
			}

			const auto Metadata = AssetMetadataSerializer::LoadFromFile(SidecarPath);
			if (!Metadata)
			{
				const std::filesystem::path RelativePath = SourcePath.lexically_relative(AbsoluteProjectRoot);
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::InvalidMetadata,
					RelativePath,
					Metadata.error().Message));
				continue;
			}

			FileError.clear();
			const auto SourceStatus = std::filesystem::symlink_status(SourcePath, FileError);
			const bool SourceMissing = FileError == std::errc::no_such_file_or_directory ||
				(!FileError && SourceStatus.type() == std::filesystem::file_type::not_found);
			const bool RecoverableMissingBlueprint = SourceMissing &&
				HasAssetTypeExtension(SourcePath, AssetFileType::Blueprint) &&
				HasRecoverableBlueprintGraph(AbsoluteProjectRoot, Metadata->ID);
			if ((!SourceMissing && (FileError || std::filesystem::is_symlink(SourceStatus) ||
				!std::filesystem::is_regular_file(SourceStatus))) || (SourceMissing && !RecoverableMissingBlueprint))
			{
				const std::filesystem::path RelativePath = SourcePath.lexically_relative(AbsoluteProjectRoot);
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::MissingSourceAsset,
					RelativePath,
					"Asset metadata has no corresponding source file: " + PathForMessage(RelativePath)));
				continue;
			}

			const std::filesystem::path RelativePath = SourcePath.lexically_relative(AbsoluteProjectRoot);
			FileError.clear();
			const uintmax_t SourceBytes = SourceMissing ? 0 : std::filesystem::file_size(SourcePath, FileError);
			if (SourceMissing || FileError || SourceBytes > std::numeric_limits<uint64_t>::max() - SourceByteAccounting.KnownBytes)
				++SourceByteAccounting.UnavailableAssetCount;
			else
				SourceByteAccounting.KnownBytes += static_cast<uint64_t>(SourceBytes);
			const auto [Existing, Inserted] = RebuiltAssets.try_emplace(
				Metadata->ID,
				AssetRecord{ Metadata->ID, RelativePath });
			if (!Inserted)
			{
				Error.Issues.push_back(MakeIssue(
					AssetRegistryIssueCode::DuplicateAssetID,
					RelativePath,
					"Asset UUID " + Metadata->ID.ToString() + " is also assigned to " +
						PathForMessage(Existing->second.ProjectRelativePath),
					Existing->second.ProjectRelativePath));
			}
		}

		if (!Error.Issues.empty())
			return std::unexpected(std::move(Error));

		m_Assets.swap(RebuiltAssets);
		m_SourceByteAccounting = SourceByteAccounting;
		return {};
	}

	std::optional<AssetRecord> AssetRegistry::Find(const AssetID& ID) const
	{
		const auto Asset = m_Assets.find(ID);
		if (Asset == m_Assets.end())
			return std::nullopt;
		return Asset->second;
	}

	std::vector<AssetRecord> AssetRegistry::GetAssets() const
	{
		std::vector<AssetRecord> Assets;
		Assets.reserve(m_Assets.size());
		for (const auto& Entry : m_Assets)
		{
			Assets.push_back(Entry.second);
		}
		std::sort(Assets.begin(), Assets.end(), [](const AssetRecord& First, const AssetRecord& Second)
		{
			return First.ProjectRelativePath < Second.ProjectRelativePath;
		});
		return Assets;
	}

	std::vector<AssetRecord> AssetRegistry::GetAssets(size_t MaximumCount) const
	{
		if (MaximumCount >= m_Assets.size()) return GetAssets();
		std::vector<AssetRecord> Assets;
		if (MaximumCount == 0) return Assets;
		Assets.reserve(MaximumCount);
		const auto PathLess = [](const AssetRecord& First, const AssetRecord& Second)
		{
			return First.ProjectRelativePath < Second.ProjectRelativePath;
		};
		std::priority_queue<AssetRecord, std::vector<AssetRecord>, decltype(PathLess)> LargestPaths(PathLess);
		for (const auto& [Asset, Record] : m_Assets)
		{
			(void)Asset;
			if (LargestPaths.size() < MaximumCount)
				LargestPaths.push(Record);
			else if (PathLess(Record, LargestPaths.top()))
			{
				LargestPaths.pop();
				LargestPaths.push(Record);
			}
		}
		while (!LargestPaths.empty())
		{
			Assets.push_back(LargestPaths.top());
			LargestPaths.pop();
		}
		std::sort(Assets.begin(), Assets.end(), PathLess);
		return Assets;
	}
}
