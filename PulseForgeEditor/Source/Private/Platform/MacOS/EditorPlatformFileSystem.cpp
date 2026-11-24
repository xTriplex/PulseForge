#include "Editor/EditorPlatformFileSystem.h"
#include "Core/PlatformServices.h"

#include <cstdlib>
#include <string>

namespace PulseForgeEditor
{
	std::expected<std::optional<std::filesystem::path>, std::string> EditorPlatformFileSystem::GetSettingsDirectoryOverride()
	{
		if (const char* Override = std::getenv("PULSEFORGE_EDITOR_SETTINGS_DIR"); Override && Override[0] != '\0')
			return std::optional<std::filesystem::path>(std::filesystem::path(Override));
		return std::optional<std::filesystem::path>{};
	}

	std::expected<void, std::string> EditorPlatformFileSystem::ReplaceFileAtomically(
		const std::filesystem::path& TemporaryPath, const std::filesystem::path& DestinationPath)
	{
		auto Replaced = PulseForge::Platform::ReplaceFileAtomically(TemporaryPath, DestinationPath);
		if (!Replaced) return std::unexpected(std::move(Replaced.error().Message));
		return {};
	}
} // namespace PulseForgeEditor
