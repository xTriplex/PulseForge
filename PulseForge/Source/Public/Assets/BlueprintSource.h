#pragma once

#include "Assets/AssetID.h"
#include "Assets/BlueprintSourceLayout.h"
#include "Core/Core.h"
#include "Scripting/BlueprintAsset.h"

#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace PulseForge
{
	enum class BlueprintSourceVerificationStatus : uint8_t
	{
		Verified,
		MissingProgram,
		InvalidProgram,
		MissingGraphSource,
		InvalidGraphSource,
		RevisionMismatch
	};

	struct BlueprintSourceVerification final
	{
		BlueprintSourceVerificationStatus Status = BlueprintSourceVerificationStatus::Verified;
		std::filesystem::path ProgramPath;
		std::filesystem::path GraphSourcePath;
		std::string ProgramBytes;
		std::string GraphSourceBytes;
		std::optional<VerifiedBlueprintAsset> Program;
		std::string Message;
	};

	// Shared source-host contract. Managed paths are resolved beneath Assets, both payloads are bounded,
	// and tagged programs are accepted only when the graph source revision matches. Editor recovery may
	// inspect the returned status and bytes; runtime hosts should execute only Status::Verified programs.
	[[nodiscard]] PULSEFORGE_API std::expected<BlueprintSourceVerification, std::string> ReadBlueprintSource(
		const std::filesystem::path& ProjectRoot,
		const std::filesystem::path& ProgramRelativePath,
		const AssetID& Asset,
		size_t MaximumBytes = BlueprintMaximumAssetBytes);

	[[nodiscard]] PULSEFORGE_API std::expected<void, std::string> VerifyBlueprintSourcePair(
		const VerifiedBlueprintAsset& Program,
		std::span<const std::byte> GraphSource,
		const std::filesystem::path& GraphSourcePath = {});
}
