#include "Assets/BlueprintSource.h"

#include "Assets/AssetPathResolver.h"
#include "Assets/AssetTypes.h"
#include "Core/BoundedInput.h"

#include <fstream>
#include <array>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace PulseForge
{
	namespace
	{
		std::string PathForMessage(const std::filesystem::path& Path)
		{
			const std::u8string Encoded = Path.generic_u8string();
			return { reinterpret_cast<const char*>(Encoded.data()), Encoded.size() };
		}

		std::expected<std::string, std::string> ReadRegularFile(const std::filesystem::path& Path, size_t MaximumBytes)
		{
			std::ifstream Input(Path, std::ios::binary);
			if (!Input) return std::unexpected("Could not open Blueprint source file: " + PathForMessage(Path));
			auto Bytes = Detail::ReadBoundedInput(Input, MaximumBytes);
			if (!Bytes) return std::unexpected("Could not read Blueprint source file within its supported size: " +
				PathForMessage(Path));
			return std::move(*Bytes);
		}

		std::expected<std::filesystem::path, std::string> ResolveGraphSourcePath(
			const std::filesystem::path& ProjectRoot,
			const AssetID& Asset,
			bool& Missing)
		{
			Missing = false;
			const std::array<std::filesystem::path, 3> Components{
				".pulseforge", "blueprint-graphs", Asset.ToString() + ".pfg" };
			const std::filesystem::path RelativePath = GetBlueprintGraphSourceRelativePath(Asset);
			std::filesystem::path Current = ProjectRoot;
			for (size_t Index = 0; Index < Components.size(); ++Index)
			{
				Current /= Components[Index];
				std::error_code Error;
				const auto Status = std::filesystem::symlink_status(Current, Error);
				if (Error == std::errc::no_such_file_or_directory ||
					(!Error && Status.type() == std::filesystem::file_type::not_found))
				{
					Missing = true;
					return ProjectRoot / RelativePath;
				}
				if (Error) return std::unexpected("Could not inspect Blueprint graph source path: " + PathForMessage(Current));
				if (std::filesystem::is_symlink(Status))
					return std::unexpected("Blueprint graph source path may not traverse a symbolic link: " + PathForMessage(Current));
				const bool IsFinal = Index + 1 == Components.size();
				if ((!IsFinal && !std::filesystem::is_directory(Status)) ||
					(IsFinal && !std::filesystem::is_regular_file(Status)))
					return std::unexpected("Blueprint graph source path must contain directories and a regular file: " +
						PathForMessage(Current));
			}
			return Current;
		}
	}

	std::expected<void, std::string> VerifyBlueprintSourcePair(
		const VerifiedBlueprintAsset& Program,
		std::span<const std::byte> GraphSource,
		const std::filesystem::path& GraphSourcePath)
	{
		if (Program.GetSourceRevision() == 0) return {};
		if (!DoesBlueprintSourceRevisionMatch(Program, GraphSource))
			return std::unexpected("Compiled Blueprint program does not match the current graph source" +
				(GraphSourcePath.empty() ? std::string{} : ": " + PathForMessage(GraphSourcePath)));
		return {};
	}

	std::expected<BlueprintSourceVerification, std::string> ReadBlueprintSource(
		const std::filesystem::path& ProjectRoot,
		const std::filesystem::path& ProgramRelativePath,
		const AssetID& Asset,
		size_t MaximumBytes)
	{
		if (Asset.IsNil()) return std::unexpected("Blueprint source identity is nil");
		if (!HasAssetTypeExtension(ProgramRelativePath, AssetFileType::Blueprint))
			return std::unexpected("Blueprint program path does not identify a .pfblueprint asset");
		BlueprintSourceVerification Result;
		auto ProgramPath = AssetPathResolver::ResolveManagedSourcePath(ProjectRoot, ProgramRelativePath);
		bool ProgramMissing = false;
		if (!ProgramPath)
		{
			if (ProgramPath.error().Code == AssetPathErrorCode::MissingAssetEntry)
			{
				ProgramMissing = true;
				Result.ProgramPath = ProjectRoot / ProgramRelativePath;
			}
			else return std::unexpected("Could not resolve managed Blueprint program path: " + ProgramPath.error().Message);
		}
		std::optional<VerifiedBlueprintAsset> Program;
		if (!ProgramMissing)
		{
			Result.ProgramPath = *ProgramPath;
			auto ProgramBytes = ReadRegularFile(*ProgramPath, MaximumBytes);
			if (!ProgramBytes) return std::unexpected(ProgramBytes.error());
			Result.ProgramBytes = std::move(*ProgramBytes);
			const auto ProgramSpan = std::as_bytes(std::span<const char>(Result.ProgramBytes.data(), Result.ProgramBytes.size()));
			auto DecodedProgram = DeserializeBlueprintAsset(ProgramSpan);
			if (!DecodedProgram)
			{
				Result.Status = BlueprintSourceVerificationStatus::InvalidProgram;
				Result.Message = "Blueprint runtime program is invalid: " + DecodedProgram.error().Message;
				return Result;
			}
			Program.emplace(std::move(*DecodedProgram));
			if (Program->GetSourceRevision() == 0)
			{
				Result.Program.emplace(std::move(*Program));
				return Result;
			}
		}

		bool MissingGraph = false;
		auto GraphPath = ResolveGraphSourcePath(ProjectRoot, Asset, MissingGraph);
		if (!GraphPath) return std::unexpected(GraphPath.error());
		Result.GraphSourcePath = *GraphPath;
		if (MissingGraph)
		{
			if (ProgramMissing)
				return std::unexpected("Blueprint graph source is missing for recovery: " + PathForMessage(*GraphPath));
			Result.Status = BlueprintSourceVerificationStatus::MissingGraphSource;
			Result.Message = "Blueprint graph source is missing for a revision-tagged program: " + PathForMessage(*GraphPath);
			return Result;
		}
		std::error_code StatusError;
		const auto FinalStatus = std::filesystem::symlink_status(*GraphPath, StatusError);
		if (StatusError || std::filesystem::is_symlink(FinalStatus) || !std::filesystem::is_regular_file(FinalStatus))
			return std::unexpected("Blueprint graph source must be a regular, non-symlink file: " + PathForMessage(*GraphPath));
		auto GraphBytes = ReadRegularFile(*GraphPath, MaximumBytes);
		if (!GraphBytes) return std::unexpected(GraphBytes.error());
		Result.GraphSourceBytes = std::move(*GraphBytes);
		if (ProgramMissing)
		{
			Result.Status = BlueprintSourceVerificationStatus::MissingProgram;
			Result.Message = "Managed Blueprint program is missing: " + PathForMessage(Result.ProgramPath);
			return Result;
		}
		const auto GraphSpan = std::as_bytes(std::span<const char>(Result.GraphSourceBytes.data(),
			Result.GraphSourceBytes.size()));
		if (auto Match = VerifyBlueprintSourcePair(*Program, GraphSpan, *GraphPath); !Match)
		{
			Result.Status = BlueprintSourceVerificationStatus::RevisionMismatch;
			Result.Message = Match.error();
			return Result;
		}
		Result.Program.emplace(std::move(*Program));
		return Result;
	}
}
