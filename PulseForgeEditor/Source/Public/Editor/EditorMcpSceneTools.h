#pragma once

#include "Editor/EditorMcpStdioServer.h"
#include "Editor/EditorSceneEditController.h"
#include "Editor/EditorSceneWorkspaceState.h"

#include "Assets/AssetID.h"
#include "Assets/Project.h"
#include "Scene/Scene.h"

#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace PulseForgeEditor
{
	struct EditorMcpSceneToolContext final
	{
		const PulseForge::Project* Project = nullptr;
		PulseForge::Scene* Scene = nullptr;
		std::optional<PulseForge::AssetID> SceneAsset;
		EditorSceneEditController* History = nullptr;
		EditorSceneWorkspaceState* Workspace = nullptr;
		bool RuntimeActive = false;
		EditorSceneEditController::RestoreCallback RestoreState;
		std::function<std::expected<void, std::string>()> SaveScene;
	};

	// Scene-editing tools deliberately receive the same Project, Scene, workspace and history objects used by EditorLayer.
	// Rebuilding this lightweight context is not an edit; every mutation goes through the existing scene transaction owner.
	class EditorMcpSceneTools final
	{
	public:
		[[nodiscard]] static std::vector<EditorMcpToolDefinition> GetDefinitions();
		[[nodiscard]] static std::expected<std::string, std::string> Handle(
			const EditorMcpSceneToolContext& Context, std::string_view ToolName, std::string_view ArgumentsJson);
	};
} // namespace PulseForgeEditor
