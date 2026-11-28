#pragma once

#include "Assets/AssetID.h"
#include "Assets/BlueprintSourceLayout.h"
#include "Core/Core.h"
#include "Scripting/BlueprintAsset.h"

#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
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

	struct BlueprintGraphSource final
	{
		std::filesystem::path Path;
		std::string Bytes;
		bool Missing = false;
	};

	// Reads the managed authoring sidecar beneath .pulseforge/blueprint-graphs. The reader rejects linked
	// path components and non-regular files, bounds the bytes, and checks cancellation between chunks.
	// A missing file is represented as Missing so revision-zero runtime programs can remain graph-independent.
	[[nodiscard]] PULSEFORGE_API std::expected<BlueprintGraphSource, std::string> ReadBlueprintGraphSource(
		const std::filesystem::path& ProjectRoot,
		const AssetID& Asset,
		size_t MaximumBytes = BlueprintMaximumAssetBytes,
		std::stop_token CancellationToken = {});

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
