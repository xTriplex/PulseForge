#include "Editor/EditorMcpStdioServer.h"

#include "Core/Log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#else
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace PulseForgeEditor
{
	namespace
	{
		using Json = nlohmann::json;
		constexpr std::string_view ModernVersion = "2026-07-28";
		constexpr std::array<std::string_view, 5> SupportedVersions = {
			"2026-07-28", "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05" };
		constexpr size_t MaximumMessageBytes = 1024u * 1024u;
		constexpr size_t MaximumBytesReadPerPoll = 64u * 1024u;
		constexpr size_t MaximumMessagesPerPoll = 8;
		constexpr std::string_view ServerName = "pulseforge-editor";
		constexpr std::string_view ServerVersion = "0.1.0";

		[[nodiscard]] bool IsSupportedVersion(std::string_view Version) noexcept
		{
			return std::find(SupportedVersions.begin(), SupportedVersions.end(), Version) != SupportedVersions.end();
		}

		[[nodiscard]] Json MakeError(const Json& ID, int Code, std::string Message, Json Data = nullptr)
		{
			Json Error = { { "jsonrpc", "2.0" }, { "id", ID }, { "error", { { "code", Code }, { "message", std::move(Message) } } } };
			if (!Data.is_null()) Error["error"]["data"] = std::move(Data);
			return Error;
		}

		[[nodiscard]] bool IsValidRequestID(const Json& ID) noexcept
		{
			return (ID.is_string() || ID.is_number_integer() || ID.is_number_unsigned()) && !ID.is_null();
		}

		[[nodiscard]] bool HasValidRequestMetadata(const Json& Params, std::string& Error)
		{
			if (!Params.is_object() || !Params.contains("_meta") || !Params["_meta"].is_object())
			{
				Error = "Modern MCP requests require params._meta.";
				return false;
			}
			const Json& Metadata = Params["_meta"];
			const auto Version = Metadata.find("io.modelcontextprotocol/protocolVersion");
			const auto Capabilities = Metadata.find("io.modelcontextprotocol/clientCapabilities");
			if (Version == Metadata.end() || !Version->is_string() || Capabilities == Metadata.end() || !Capabilities->is_object())
			{
				Error = "Modern MCP requests require protocolVersion and an object clientCapabilities in params._meta.";
				return false;
			}
			const auto ClientInfo = Metadata.find("io.modelcontextprotocol/clientInfo");
			if (ClientInfo != Metadata.end() && !ClientInfo->is_object())
			{
				Error = "The MCP clientInfo metadata must be an object.";
				return false;
			}
			return true;
		}

		[[nodiscard]] bool WriteAll(
#ifdef _WIN32
			HANDLE Output,
#else
			int Output,
#endif
			std::string_view Bytes)
		{
			size_t Offset = 0;
			while (Offset < Bytes.size())
			{
#ifdef _WIN32
				const DWORD Remaining = static_cast<DWORD>((std::min)(Bytes.size() - Offset,
					static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
				DWORD Written = 0;
				if (!WriteFile(Output, Bytes.data() + Offset, Remaining, &Written, nullptr) || Written == 0) return false;
				Offset += Written;
#else
				const ssize_t Written = write(Output, Bytes.data() + Offset, Bytes.size() - Offset);
				if (Written < 0 && errno == EINTR) continue;
				if (Written <= 0) return false;
				Offset += static_cast<size_t>(Written);
#endif
			}
			return true;
		}
	} // namespace

	std::expected<std::optional<std::string>, std::string> EditorMcpProtocol::HandleLine(
		std::string_view Line, std::span<const EditorMcpToolDefinition> Tools, const EditorMcpToolHandler& Handler)
	{
		if (Line.empty() || Line.size() > MaximumMessageBytes)
			return std::unexpected("The MCP message is empty or exceeds the 1 MiB request limit.");

		Json Request;
		try
		{
			Request = Json::parse(Line);
		}
		catch (const Json::exception& Exception)
		{
			return Json({ { "jsonrpc", "2.0" }, { "id", nullptr },
				{ "error", { { "code", -32700 }, { "message", std::string("Invalid JSON: ") + Exception.what() } } } }).dump();
		}

		if (!Request.is_object() || Request.value("jsonrpc", std::string{}) != "2.0" ||
			!Request.contains("method") || !Request["method"].is_string())
			return MakeError(Request.contains("id") ? Request["id"] : Json(nullptr), -32600, "Invalid JSON-RPC request.").dump();

		const bool IsNotification = !Request.contains("id");
		const Json ID = IsNotification ? Json(nullptr) : Request["id"];
		if (!IsNotification && !IsValidRequestID(ID))
			return MakeError(nullptr, -32600, "MCP request IDs must be non-null strings or integers.").dump();

		const std::string Method = Request["method"].get<std::string>();
		const Json Params = Request.value("params", Json::object());
		const auto Respond = [IsNotification](Json Response) -> std::optional<std::string>
		{
			if (IsNotification) return std::nullopt;
			return Response.dump();
		};

		if (IsNotification)
		{
			if (Method == "notifications/initialized" && m_Lifecycle == Lifecycle::Legacy) return std::nullopt;
			if (Method == "notifications/cancelled") return std::nullopt;
			return std::nullopt;
		}

		if (Method == "initialize")
		{
			if (m_Lifecycle != Lifecycle::Unselected || !Params.is_object() || !Params.contains("protocolVersion") ||
				!Params["protocolVersion"].is_string())
				return MakeError(ID, -32602, "Invalid or repeated MCP initialize request.").dump();
			const std::string RequestedVersion = Params["protocolVersion"].get<std::string>();
			if (!IsSupportedVersion(RequestedVersion) || RequestedVersion == ModernVersion)
				return MakeError(ID, -32602, "The initialize handshake supports MCP versions through 2025-11-25.",
					Json({ { "supported", { "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05" } },
						{ "requested", RequestedVersion } })).dump();
			m_Lifecycle = Lifecycle::Legacy;
			m_LegacyProtocolVersion = RequestedVersion;
			return Respond({ { "jsonrpc", "2.0" }, { "id", ID }, { "result", {
				{ "protocolVersion", RequestedVersion }, { "capabilities", { { "tools", { { "listChanged", false } } } } },
				{ "serverInfo", { { "name", ServerName }, { "version", ServerVersion } } } } } }).value();
		}

		if (Method == "server/discover")
		{
			std::string MetadataError;
			if (!HasValidRequestMetadata(Params, MetadataError)) return MakeError(ID, -32602, std::move(MetadataError)).dump();
			const std::string RequestedVersion = Params["_meta"]["io.modelcontextprotocol/protocolVersion"].get<std::string>();
			if (RequestedVersion != ModernVersion)
				return MakeError(ID, -32022, "Unsupported MCP protocol version.",
					Json({ { "supported", { ModernVersion } }, { "requested", RequestedVersion } })).dump();
			if (m_Lifecycle == Lifecycle::Legacy)
				return MakeError(ID, -32600, "This stdio connection has already selected the legacy MCP lifecycle.").dump();
			m_Lifecycle = Lifecycle::Modern;
			return Respond({ { "jsonrpc", "2.0" }, { "id", ID }, { "result", {
				{ "resultType", "complete" }, { "supportedVersions", { ModernVersion } },
				{ "capabilities", { { "tools", Json::object() } } },
				{ "_meta", { { "io.modelcontextprotocol/serverInfo", { { "name", ServerName }, { "version", ServerVersion } } } } },
				{ "instructions", "This server controls the explicitly selected PulseForge Editor project. Mutations use its normal scene history and save services." },
				{ "cacheScope", "private" }, { "ttlMs", 0 } } } }).value();
		}

		bool ModernRequest = m_Lifecycle == Lifecycle::Modern;
		if (m_Lifecycle == Lifecycle::Unselected)
		{
			std::string MetadataError;
			if (!HasValidRequestMetadata(Params, MetadataError))
				return MakeError(ID, -32600, "Send server/discover or initialize before using this MCP connection.").dump();
			const std::string RequestedVersion = Params["_meta"]["io.modelcontextprotocol/protocolVersion"].get<std::string>();
			if (RequestedVersion != ModernVersion)
				return MakeError(ID, -32022, "Unsupported MCP protocol version.",
					Json({ { "supported", { ModernVersion } }, { "requested", RequestedVersion } })).dump();
			m_Lifecycle = Lifecycle::Modern;
			ModernRequest = true;
		}
		else if (ModernRequest)
		{
			std::string MetadataError;
			if (!HasValidRequestMetadata(Params, MetadataError)) return MakeError(ID, -32602, std::move(MetadataError)).dump();
			const std::string RequestedVersion = Params["_meta"]["io.modelcontextprotocol/protocolVersion"].get<std::string>();
			if (RequestedVersion != ModernVersion)
				return MakeError(ID, -32022, "Unsupported MCP protocol version.",
					Json({ { "supported", { ModernVersion } }, { "requested", RequestedVersion } })).dump();
		}
		else if (m_Lifecycle == Lifecycle::Legacy && Method == "initialize")
			return MakeError(ID, -32600, "The legacy MCP lifecycle has already been initialized.").dump();

		if (Method == "ping")
		{
			Json Result = Json::object();
			if (ModernRequest) Result["resultType"] = "complete";
			return Respond({ { "jsonrpc", "2.0" }, { "id", ID }, { "result", std::move(Result) } });
		}

		if (Method == "tools/list")
		{
			Json ToolList = Json::array();
			for (const EditorMcpToolDefinition& Tool : Tools)
			{
				Json Schema;
				try
				{
					Schema = Json::parse(Tool.InputSchemaJson);
				}
				catch (const Json::exception& Exception)
				{
					return MakeError(ID, -32603, "A registered MCP tool has an invalid input schema: " + std::string(Exception.what())).dump();
				}
				if (!Schema.is_object()) return MakeError(ID, -32603, "An MCP tool input schema must be an object.").dump();
				ToolList.push_back({ { "name", Tool.Name }, { "title", Tool.Title }, { "description", Tool.Description },
					{ "inputSchema", std::move(Schema) } });
			}
			Json Result = { { "tools", std::move(ToolList) } };
			if (ModernRequest)
			{
				Result["resultType"] = "complete";
				Result["cacheScope"] = "private";
				Result["ttlMs"] = 0;
			}
			return Respond({ { "jsonrpc", "2.0" }, { "id", ID }, { "result", std::move(Result) } });
		}

		if (Method == "tools/call")
		{
			if (!Params.is_object() || !Params.contains("name") || !Params["name"].is_string())
				return MakeError(ID, -32602, "tools/call requires a string tool name.").dump();
			const std::string ToolName = Params["name"].get<std::string>();
			const auto Tool = std::find_if(Tools.begin(), Tools.end(), [&ToolName](const EditorMcpToolDefinition& Entry)
				{ return Entry.Name == ToolName; });
			if (Tool == Tools.end()) return MakeError(ID, -32602, "Unknown PulseForge Editor tool: " + ToolName).dump();
			const Json Arguments = Params.value("arguments", Json::object());
			if (!Arguments.is_object()) return MakeError(ID, -32602, "Tool arguments must be a JSON object.").dump();

			Json ToolResult;
			bool IsError = false;
			try
			{
				auto Result = Handler(ToolName, Arguments.dump());
				if (Result) ToolResult = Json::parse(*Result);
				else
				{
					IsError = true;
					ToolResult = { { "error", Result.error() } };
				}
			}
			catch (const std::exception& Exception)
			{
				IsError = true;
				ToolResult = { { "error", std::string("PulseForge tool failed safely: ") + Exception.what() } };
			}
			if (!ToolResult.is_object() && !ToolResult.is_array())
			{
				IsError = true;
				ToolResult = { { "error", "The PulseForge tool returned an invalid structured result." } };
			}
			Json Result = {
				{ "content", Json::array({ Json({ { "type", "text" }, { "text", ToolResult.dump(2) } }) }) },
				{ "structuredContent", ToolResult }, { "isError", IsError } };
			if (ModernRequest) Result["resultType"] = "complete";
			return Respond({ { "jsonrpc", "2.0" }, { "id", ID }, { "result", std::move(Result) } });
		}

		return MakeError(ID, -32601, "Unknown MCP method: " + Method).dump();
	}

	struct EditorMcpStdioServer::Impl final
	{
		std::vector<EditorMcpToolDefinition> Tools;
		EditorMcpToolHandler Handler;
		EditorMcpProtocol Protocol;
		std::string InputBuffer;
		bool Running = false;
#ifdef _WIN32
		HANDLE Input = INVALID_HANDLE_VALUE;
		HANDLE Output = INVALID_HANDLE_VALUE;
#else
		int Input = -1;
		int Output = -1;
#endif
	};

	EditorMcpStdioServer::EditorMcpStdioServer() : m_Impl(std::make_unique<Impl>()) {}
	EditorMcpStdioServer::~EditorMcpStdioServer() = default;

	std::expected<void, std::string> EditorMcpStdioServer::Start(
		std::vector<EditorMcpToolDefinition> Tools, EditorMcpToolHandler Handler)
	{
		if (m_Impl->Running) return std::unexpected("The Editor MCP stdio server is already running.");
		if (!Handler || Tools.empty()) return std::unexpected("The Editor MCP server requires registered tools and a handler.");
#ifdef _WIN32
		const HANDLE Input = GetStdHandle(STD_INPUT_HANDLE);
		const HANDLE Output = GetStdHandle(STD_OUTPUT_HANDLE);
		if (!Input || Input == INVALID_HANDLE_VALUE || !Output || Output == INVALID_HANDLE_VALUE ||
			GetFileType(Input) != FILE_TYPE_PIPE || GetFileType(Output) != FILE_TYPE_PIPE)
			return std::unexpected("MCP stdio must be launched by a client with redirected stdin and stdout pipes.");
		m_Impl->Input = Input;
		m_Impl->Output = Output;
#else
		struct stat InputStatus{};
		struct stat OutputStatus{};
		const bool InputIsPipe = fstat(STDIN_FILENO, &InputStatus) == 0 &&
			(S_ISFIFO(InputStatus.st_mode) || S_ISSOCK(InputStatus.st_mode));
		const bool OutputIsPipe = fstat(STDOUT_FILENO, &OutputStatus) == 0 &&
			(S_ISFIFO(OutputStatus.st_mode) || S_ISSOCK(OutputStatus.st_mode));
		if (!InputIsPipe || !OutputIsPipe)
			return std::unexpected("MCP stdio must be launched by a client with redirected stdin and stdout pipes.");
		m_Impl->Input = STDIN_FILENO;
		m_Impl->Output = STDOUT_FILENO;
#endif
		m_Impl->Tools = std::move(Tools);
		m_Impl->Handler = std::move(Handler);
		m_Impl->InputBuffer.clear();
		m_Impl->Running = true;
		return {};
	}

	std::expected<bool, std::string> EditorMcpStdioServer::Poll()
	{
		if (!m_Impl->Running) return false;
		std::array<char, MaximumBytesReadPerPoll> Buffer{};
		size_t BytesRead = 0;
#ifdef _WIN32
		DWORD Available = 0;
		if (!PeekNamedPipe(m_Impl->Input, nullptr, 0, nullptr, &Available, nullptr))
		{
			const DWORD Error = GetLastError();
			if (Error == ERROR_BROKEN_PIPE || Error == ERROR_PIPE_NOT_CONNECTED)
			{
				m_Impl->Running = false;
				return false;
			}
			return std::unexpected("Could not poll MCP stdin pipe (Windows error " + std::to_string(Error) + ").");
		}
		if (Available > 0)
		{
			const DWORD Requested = static_cast<DWORD>((std::min)(static_cast<size_t>(Available), Buffer.size()));
			DWORD Read = 0;
			if (!ReadFile(m_Impl->Input, Buffer.data(), Requested, &Read, nullptr))
			{
				const DWORD Error = GetLastError();
				if (Error == ERROR_BROKEN_PIPE || Error == ERROR_PIPE_NOT_CONNECTED)
				{
					m_Impl->Running = false;
					return false;
				}
				return std::unexpected("Could not read MCP stdin pipe (Windows error " + std::to_string(Error) + ").");
			}
			BytesRead = Read;
		}
#else
		pollfd Descriptor{ .fd = m_Impl->Input, .events = POLLIN, .revents = 0 };
		const int PollResult = poll(&Descriptor, 1, 0);
		if (PollResult < 0 && errno != EINTR)
			return std::unexpected("Could not poll MCP stdin: " + std::string(std::strerror(errno)));
		if (PollResult > 0 && (Descriptor.revents & (POLLIN | POLLHUP | POLLERR)) != 0)
		{
			const ssize_t Read = read(m_Impl->Input, Buffer.data(), Buffer.size());
			if (Read == 0)
			{
				m_Impl->Running = false;
				return false;
			}
			if (Read < 0 && errno != EAGAIN && errno != EINTR)
				return std::unexpected("Could not read MCP stdin: " + std::string(std::strerror(errno)));
			if (Read > 0) BytesRead = static_cast<size_t>(Read);
		}
#endif
		if (BytesRead > 0) m_Impl->InputBuffer.append(Buffer.data(), BytesRead);
		if (m_Impl->InputBuffer.size() > MaximumMessageBytes && m_Impl->InputBuffer.find('\n') == std::string::npos)
			return std::unexpected("MCP stdin exceeded the 1 MiB per-message limit before a newline.");

		for (size_t MessageCount = 0; MessageCount < MaximumMessagesPerPoll; ++MessageCount)
		{
			const size_t Newline = m_Impl->InputBuffer.find('\n');
			if (Newline == std::string::npos) break;
			std::string Line = m_Impl->InputBuffer.substr(0, Newline);
			m_Impl->InputBuffer.erase(0, Newline + 1);
			if (!Line.empty() && Line.back() == '\r') Line.pop_back();
			if (Line.size() > MaximumMessageBytes) return std::unexpected("An MCP request exceeded the 1 MiB message limit.");
			auto Response = m_Impl->Protocol.HandleLine(Line, m_Impl->Tools, m_Impl->Handler);
			if (!Response) return std::unexpected(Response.error());
			if (!Response->has_value()) continue;
			std::string Frame = std::move(**Response);
			Frame.push_back('\n');
			if (!WriteAll(m_Impl->Output, Frame))
			{
				m_Impl->Running = false;
				return false;
			}
		}
		return true;
	}

	void EditorMcpStdioServer::Stop() noexcept
	{
		if (m_Impl) m_Impl->Running = false;
	}

	bool EditorMcpStdioServer::IsRunning() const noexcept
	{
		return m_Impl && m_Impl->Running;
	}
} // namespace PulseForgeEditor
