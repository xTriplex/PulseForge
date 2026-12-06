#pragma once

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Scene/Entity.h"
#include "Scene/Scene.h"

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace PulseForgeEditor
{
	struct EditorSceneComponentAddOption final
	{
		std::string_view ID;
		std::string_view Label;
		std::optional<PulseForge::AssetFileType> RequiredAssetType;
	};

	// Shared typed defaults and asset requirements for the Inspector and structured authoring tools.
	// Call Add inside the active scene-history transaction so a failed primary-role update can roll back.
	class EditorSceneComponentCommands final
	{
	public:
		[[nodiscard]] static std::span<const EditorSceneComponentAddOption> GetOptions() noexcept;
		[[nodiscard]] static const EditorSceneComponentAddOption* FindOption(std::string_view ID) noexcept;
		[[nodiscard]] static std::expected<void, std::string> Validate(
			std::string_view ComponentID, const PulseForge::AssetRecord* Asset = nullptr);
		[[nodiscard]] static std::expected<std::vector<const EditorSceneComponentAddOption*>, std::string>
			GetAvailableOptions(const PulseForge::Entity& Entity);
		[[nodiscard]] static std::expected<void, std::string> Add(
			PulseForge::Scene& Scene, const PulseForge::Entity& Entity, std::string_view ComponentID,
			const PulseForge::AssetRecord* Asset = nullptr);
	};
} // namespace PulseForgeEditor
