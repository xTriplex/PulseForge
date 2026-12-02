#pragma once

#include "Editor/EditorRuntimeUIDocumentEditor.h"

#include <functional>
#include <expected>
#include <string>
#include <string_view>

namespace PulseForge
{
	class Project;
}

namespace PulseForgeEditor
{
	struct EditorMcpRuntimeUIToolContext final
	{
		const PulseForge::Project* Project = nullptr;
		EditorDocumentManager* Documents = nullptr;
		EditorRuntimeUIDocumentEditor* DocumentEditor = nullptr;
		bool RuntimeActive = false;
		std::function<void(const PulseForge::AssetID&)> DocumentOpened;
	};

	// Runtime UI MCP requests use the registered document editor, its authoritative draft history and save path.
	class EditorMcpRuntimeUITools final
	{
	public:
		[[nodiscard]] static bool Owns(std::string_view ToolName) noexcept;
		[[nodiscard]] static std::expected<std::string, std::string> Handle(
			const EditorMcpRuntimeUIToolContext& Context,
			std::string_view ToolName,
			std::string_view ArgumentsJson);
	};
} // namespace PulseForgeEditor
