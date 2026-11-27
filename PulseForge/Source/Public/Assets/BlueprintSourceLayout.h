#pragma once

#include "Assets/AssetID.h"

#include <filesystem>

namespace PulseForge
{
	// Stable source-sidecar layout shared by host tools, the asset registry and runtime verification.
	[[nodiscard]] inline std::filesystem::path GetBlueprintGraphSourceRelativePath(const AssetID& Asset)
	{
		return std::filesystem::path(".pulseforge") / "blueprint-graphs" / (Asset.ToString() + ".pfg");
	}
}
