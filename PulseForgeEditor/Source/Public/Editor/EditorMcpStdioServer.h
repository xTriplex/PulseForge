#pragma once

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace PulseForgeEditor
{
	struct EditorMcpToolDefinition final
	{
		std::string Name;
		std::string Title;
		std::string Description;
		std::string InputSchemaJson;
	};

	using EditorMcpToolHandler = std::function<std::expected<std::string, std::string>(
		std::string_view ToolName, std::string_view ArgumentsJson)>;

	class EditorMcpProtocol final
	{
	public:
		[[nodiscard]] std::expected<std::optional<std::string>, std::string> HandleLine(
			std::string_view Line,
			std::span<const EditorMcpToolDefinition> Tools,
			const EditorMcpToolHandler& Handler);

	private:
		enum class Lifecycle : unsigned char
		{
			Unselected,
			Legacy,
			Modern
		};

		Lifecycle m_Lifecycle = Lifecycle::Unselected;
		std::string m_LegacyProtocolVersion;
	};

	class EditorMcpStdioServer final
	{
	public:
		EditorMcpStdioServer();
		~EditorMcpStdioServer();
		EditorMcpStdioServer(const EditorMcpStdioServer&) = delete;
		EditorMcpStdioServer& operator=(const EditorMcpStdioServer&) = delete;

		[[nodiscard]] std::expected<void, std::string> Start(
			std::vector<EditorMcpToolDefinition> Tools,
			EditorMcpToolHandler Handler);
		// Returns false after the peer closes stdin; reads and processes only bounded, currently available input.
		[[nodiscard]] std::expected<bool, std::string> Poll();
		void Stop() noexcept;
		[[nodiscard]] bool IsRunning() const noexcept;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_Impl;
	};
} // namespace PulseForgeEditor
