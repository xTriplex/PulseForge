#include "Assets/BlueprintSource.h"

#include "Assets/AssetPathResolver.h"
#include "Assets/AssetTypes.h"
#include "Core/BoundedInput.h"

#include <algorithm>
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

		std::expected<std::string, std::string> ReadGraphFile(
			const std::filesystem::path& Path, size_t MaximumBytes, std::stop_token CancellationToken)
		{
			if (CancellationToken.stop_requested())
				return std::unexpected("Blueprint graph source read was cancelled");
			std::ifstream Input(Path, std::ios::binary);
			if (!Input) return std::unexpected("Could not open Blueprint graph source file: " + PathForMessage(Path));
			std::string Data;
			std::array<char, 8192> Buffer{};
			try
			{
				Data.reserve(std::min<size_t>(MaximumBytes, 64 * 1024));
				while (true)
				{
					if (CancellationToken.stop_requested())
						return std::unexpected("Blueprint graph source read was cancelled");
					const size_t Remaining = MaximumBytes - Data.size();
					const size_t Count = (std::min)(Buffer.size(), Remaining + 1);
					Input.read(Buffer.data(), static_cast<std::streamsize>(Count));
					const size_t Read = static_cast<size_t>(Input.gcount());
					if (Read > Remaining)
						return std::unexpected("Blueprint graph source exceeds its supported size: " + PathForMessage(Path));
					Data.append(Buffer.data(), Read);
					if (Input.bad())
						return std::unexpected("Could not read Blueprint graph source file: " + PathForMessage(Path));
					if (Input.eof()) break;
					if (Input.fail() || Read == 0)
						return std::unexpected("Could not read Blueprint graph source file: " + PathForMessage(Path));
				}
			}
			catch (const std::exception&)
			{
				return std::unexpected("Could not allocate Blueprint graph source bytes: " + PathForMessage(Path));
			}
			if (CancellationToken.stop_requested())
				return std::unexpected("Blueprint graph source read was cancelled");
			return Data;
		}
	}

	std::expected<BlueprintGraphSource, std::string> ReadBlueprintGraphSource(
		const std::filesystem::path& ProjectRoot,
		const AssetID& Asset,
		size_t MaximumBytes,
		std::stop_token CancellationToken)
	{
		if (Asset.IsNil()) return std::unexpected("Blueprint graph source identity is nil");
		if (ProjectRoot.empty()) return std::unexpected("Blueprint graph source project root is empty");
		if (CancellationToken.stop_requested()) return std::unexpected("Blueprint graph source read was cancelled");
		bool Missing = false;
		auto Path = ResolveGraphSourcePath(ProjectRoot, Asset, Missing);
		if (!Path) return std::unexpected(Path.error());
		if (Missing) return BlueprintGraphSource{ .Path = std::move(*Path), .Missing = true };
		auto Bytes = ReadGraphFile(*Path, MaximumBytes, CancellationToken);
		if (!Bytes) return std::unexpected(Bytes.error());
		return BlueprintGraphSource{ .Path = std::move(*Path), .Bytes = std::move(*Bytes) };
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
		auto GraphSource = ReadBlueprintGraphSource(ProjectRoot, Asset, MaximumBytes);
		if (!GraphSource) return std::unexpected(GraphSource.error());
		Result.GraphSourcePath = GraphSource->Path;
		Result.GraphSourceBytes = std::move(GraphSource->Bytes);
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
		if (GraphSource->Missing)
		{
			if (ProgramMissing)
				return std::unexpected("Blueprint graph source is missing for recovery: " + PathForMessage(GraphSource->Path));
			Result.Status = BlueprintSourceVerificationStatus::MissingGraphSource;
			Result.Message = "Blueprint graph source is missing for a revision-tagged program: " + PathForMessage(GraphSource->Path);
			return Result;
		}
		if (ProgramMissing)
		{
			Result.Status = BlueprintSourceVerificationStatus::MissingProgram;
			Result.Message = "Managed Blueprint program is missing: " + PathForMessage(Result.ProgramPath);
			return Result;
		}
		const auto GraphSpan = std::as_bytes(std::span<const char>(Result.GraphSourceBytes.data(),
			Result.GraphSourceBytes.size()));
		if (auto Match = VerifyBlueprintSourcePair(*Program, GraphSpan, GraphSource->Path); !Match)
		{
			Result.Status = BlueprintSourceVerificationStatus::RevisionMismatch;
			Result.Message = Match.error();
			return Result;
		}
		Result.Program.emplace(std::move(*Program));
		return Result;
	}
}
