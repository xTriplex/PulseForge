#pragma once

#include "Editor/EditorBuildProfileController.h"
#include "Editor/EditorMcpStdioServer.h"
#include "Input/GameplayInput.h"

#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace PulseForgeEditor
{
	struct EditorMcpActionPulseTarget final
	{
		const PulseForge::GameplayActionDefinition* Action = nullptr;
		const PulseForge::ActionBinding* Binding = nullptr;
	};

	struct EditorMcpWorkflowToolContext final
	{
		bool RuntimeActive = false;
		const PulseForge::GameplayActionMap* GameplayActions = nullptr;
		std::function<std::expected<void, std::string>()> StartPlay;
		std::function<void()> StopPlay;
		std::function<std::expected<std::string, std::string>(std::string_view EntityID)> InspectPlay;
		std::function<std::expected<std::string, std::string>(
			std::string_view ActionID, std::string_view BindingID, size_t Frames)> SendAction;
		std::function<std::expected<std::string, std::string>(std::string_view ToolName, std::string_view ArgumentsJson)> HandleUI;
		EditorBuildProfileController* BuildProfiles = nullptr;
		EditorBuildProfileProjectContext BuildProfileContext;
		std::function<std::expected<std::filesystem::path, std::string>(std::string_view RelativePath)> ResolveProfilePath;
	};

	// Workflow operations delegate to the Editor's existing Play, input and Build Profiles owners.
	class EditorMcpWorkflowTools final
	{
	public:
		[[nodiscard]] static std::vector<EditorMcpToolDefinition> GetDefinitions();
		[[nodiscard]] static bool Owns(std::string_view ToolName) noexcept;
		[[nodiscard]] static std::expected<EditorMcpActionPulseTarget, std::string> ResolveActionPulseTarget(
			const PulseForge::GameplayActionMap& ActionMap, std::string_view ActionID, std::string_view BindingID);
		[[nodiscard]] static std::expected<std::string, std::string> Handle(
			const EditorMcpWorkflowToolContext& Context, std::string_view ToolName, std::string_view ArgumentsJson);
	};
} // namespace PulseForgeEditor
