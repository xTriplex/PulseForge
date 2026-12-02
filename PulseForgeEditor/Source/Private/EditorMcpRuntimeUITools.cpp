#include "Editor/EditorMcpRuntimeUITools.h"

#include "Assets/AssetTypes.h"
#include "Assets/Project.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>

namespace PulseForgeEditor
{
	namespace
	{
		using Json = nlohmann::json;
		constexpr size_t MaximumArguments = 64u * 1024u;

		[[nodiscard]] std::expected<Json, std::string> ParseArguments(std::string_view Text)
		{
			if (Text.size() > MaximumArguments)
				return std::unexpected("Runtime UI MCP arguments exceed the 64 KiB limit.");
			try
			{
				Json Value = Json::parse(Text);
				if (!Value.is_object()) return std::unexpected("Runtime UI MCP arguments must be a JSON object.");
				return Value;
			}
			catch (const Json::exception& Exception)
			{
				return std::unexpected(std::string("Invalid Runtime UI MCP arguments: ") + Exception.what());
			}
		}

		[[nodiscard]] std::expected<std::string, std::string> Encode(Json Value)
		{
			try { return Value.dump(); }
			catch (const Json::exception& Exception)
			{
				return std::unexpected(std::string("Could not encode Runtime UI MCP result: ") + Exception.what());
			}
		}

		[[nodiscard]] std::expected<uint64_t, std::string> ReadRevision(const Json& Arguments)
		{
			if (!Arguments.contains("expectedRevision") || !Arguments["expectedRevision"].is_number_integer())
				return std::unexpected("expectedRevision must be copied from the current Runtime UI inspection.");
			if (Arguments["expectedRevision"].is_number_unsigned())
				return Arguments["expectedRevision"].get<uint64_t>();
			const int64_t Signed = Arguments["expectedRevision"].get<int64_t>();
			if (Signed < 0) return std::unexpected("expectedRevision cannot be negative.");
			return static_cast<uint64_t>(Signed);
		}

		[[nodiscard]] std::expected<EditorDocumentSession*, std::string> OpenDocument(
			const EditorMcpRuntimeUIToolContext& Context,
			const PulseForge::AssetRecord& Asset,
			const PulseForge::AssetID& AssetID)
		{
			const EditorDocumentIdentity Identity{
				Context.Project->GetDescription().ID, AssetID, EditorDocumentKind::RuntimeUI };
			const std::string DisplayName = "Runtime UI " + AssetID.ToString();
			auto Opened = Context.Documents->Open(Identity, Asset.ProjectRelativePath, DisplayName,
				Context.Documents->GetOpeningPreference());
			if (!Opened) return std::unexpected("Runtime UI document could not be opened: " + Opened.error());
			EditorDocumentSession* Session = Context.Documents->Find(Identity);
			const EditorDocumentEditorContext DocumentContext{
				Identity, Context.Project->GetRootPath(), Asset.ProjectRelativePath, DisplayName,
				&Context.Project->GetAssetRegistry() };
			if (!Session || (!Session->EditorState && !Context.DocumentEditor->Open(*Session, DocumentContext)))
			{
				if (Opened->Created)
					(void)Context.Documents->Close(Identity, EditorDocumentCloseChoice::Discard, {}, {});
				return std::unexpected("Runtime UI document could not load its managed source.");
			}
			if (!Context.Documents->Activate(Identity))
				return std::unexpected("Runtime UI document loaded but could not be activated.");
			return Session;
		}
	}

	bool EditorMcpRuntimeUITools::Owns(std::string_view ToolName) noexcept
	{
		return ToolName == "ui.open" || ToolName == "ui.inspect" || ToolName == "ui.set_text" ||
			ToolName == "ui.save" || ToolName == "ui.undo" || ToolName == "ui.redo";
	}

	std::expected<std::string, std::string> EditorMcpRuntimeUITools::Handle(
		const EditorMcpRuntimeUIToolContext& Context,
		std::string_view ToolName,
		std::string_view ArgumentsJson)
	{
		if (!Owns(ToolName)) return std::unexpected("Unknown Runtime UI MCP tool: " + std::string(ToolName));
		if (!Context.Project || !Context.Documents || !Context.DocumentEditor)
			return std::unexpected("The registered Runtime UI document services are unavailable.");
		auto Parsed = ParseArguments(ArgumentsJson);
		if (!Parsed) return std::unexpected(Parsed.error());
		const Json& Arguments = *Parsed;
		if (!Arguments.contains("assetId") || !Arguments["assetId"].is_string())
			return std::unexpected("assetId must identify a managed Runtime UI document.");
		auto AssetID = PulseForge::AssetID::Parse(Arguments["assetId"].get<std::string>());
		if (!AssetID) return std::unexpected(AssetID.error().Message);
		const auto Asset = Context.Project->GetAssetRegistry().Find(*AssetID);
		if (!Asset || !PulseForge::HasAssetTypeExtension(Asset->ProjectRelativePath, PulseForge::AssetFileType::RuntimeUI))
			return std::unexpected("assetId is not a current managed Runtime UI asset in the selected project.");

		const EditorDocumentIdentity Identity{
			Context.Project->GetDescription().ID, *AssetID, EditorDocumentKind::RuntimeUI };
		EditorDocumentSession* Session = Context.Documents->Find(Identity);
		if (ToolName == "ui.open")
		{
			auto Opened = OpenDocument(Context, *Asset, *AssetID);
			if (!Opened) return std::unexpected(Opened.error());
			Session = *Opened;
			if (Context.DocumentOpened) Context.DocumentOpened(*AssetID);
		}
		if (!Session || !Session->EditorState)
			return std::unexpected("Open the Runtime UI document before inspecting or editing it.");

		const auto MakeSnapshot = [&]() -> std::expected<std::string, std::string>
		{
			const PulseForge::RuntimeUIDocument* Draft = Context.DocumentEditor->GetDraft(*Session);
			if (!Draft) return std::unexpected("The registered Runtime UI draft is unavailable.");
			Json Elements = Json::array();
			for (size_t Index = 0; Index < (std::min)(Draft->Elements.size(), size_t{ 256 }); ++Index)
			{
				const PulseForge::RuntimeUIElement& Element = Draft->Elements[Index];
				Elements.push_back({ { "elementId", Element.ID.ToString() },
					{ "parentId", Element.Parent.IsNil() ? Json(nullptr) : Json(Element.Parent.ToString()) },
					{ "kind", Element.Kind == PulseForge::RuntimeUIElementKind::Image ? "image" :
						Element.Kind == PulseForge::RuntimeUIElementKind::Text ? "text" : "button" },
					{ "text", Element.Text }, { "action", Element.Action }, { "order", Element.Order },
					{ "visible", Element.Visible }, { "enabled", Element.Enabled },
					{ "offsetMinimum", { Element.OffsetMinimum.x, Element.OffsetMinimum.y } },
					{ "offsetMaximum", { Element.OffsetMaximum.x, Element.OffsetMaximum.y } } });
			}
			return Encode({ { "assetId", AssetID->ToString() },
				{ "designSize", { Draft->DesignSize.x, Draft->DesignSize.y } },
				{ "elements", std::move(Elements) }, { "elementCount", Draft->Elements.size() },
				{ "truncated", Draft->Elements.size() > 256 }, { "revision", Session->Revision },
				{ "dirty", Session->IsDirty() },
				{ "canUndo", Context.DocumentEditor->CanUndo(*Session) },
				{ "canRedo", Context.DocumentEditor->CanRedo(*Session) } });
		};

		if (ToolName == "ui.inspect" || ToolName == "ui.open") return MakeSnapshot();
		if (Context.RuntimeActive)
			return std::unexpected("Runtime UI document edits are unavailable while Play mode is active.");
		auto ExpectedRevision = ReadRevision(Arguments);
		if (!ExpectedRevision) return std::unexpected(ExpectedRevision.error());
		if (*ExpectedRevision != Session->Revision)
			return std::unexpected("The Runtime UI document revision is stale; inspect it again before editing.");

		if (ToolName == "ui.set_text")
		{
			if (!Arguments.contains("elementId") || !Arguments["elementId"].is_string() ||
				!Arguments.contains("text") || !Arguments["text"].is_string())
				return std::unexpected("elementId and text must be strings.");
			auto ElementID = PulseForge::UUID::Parse(Arguments["elementId"].get<std::string>());
			if (!ElementID) return std::unexpected(ElementID.error().Message);
			const std::string Text = Arguments["text"].get<std::string>();
			if (Text.size() > PulseForge::RuntimeUIDocument::MaximumTextBytes || Text.find('\0') != std::string::npos)
				return std::unexpected("text exceeds the Runtime UI text limit or contains an embedded NUL.");
			const PulseForge::RuntimeUIDocument* Current = Context.DocumentEditor->GetDraft(*Session);
			if (!Current) return std::unexpected("The registered Runtime UI draft is unavailable.");
			PulseForge::RuntimeUIDocument Candidate = *Current;
			auto Element = std::find_if(Candidate.Elements.begin(), Candidate.Elements.end(),
				[&](const PulseForge::RuntimeUIElement& Value) { return Value.ID == *ElementID; });
			if (Element == Candidate.Elements.end())
				return std::unexpected("elementId does not exist in the current Runtime UI draft.");
			if (Element->Kind == PulseForge::RuntimeUIElementKind::Image)
				return std::unexpected("Only Text and Button elements have editable text.");
			if (Element->Text == Text) return MakeSnapshot();
			Element->Text = Text;
			auto Applied = Context.DocumentEditor->ApplyDraftEdit(*Session, std::move(Candidate));
			if (!Applied) return std::unexpected(Applied.error());
			return MakeSnapshot();
		}
		if (ToolName == "ui.save")
		{
			if (!Context.DocumentEditor->Save(*Session))
			{
				const std::string_view Error = Context.DocumentEditor->GetLastError(*Session);
				return std::unexpected(Error.empty() ? "Could not save Runtime UI document." : std::string(Error));
			}
			return MakeSnapshot();
		}
		const EditorDocumentCommand Command = ToolName == "ui.undo" ? EditorDocumentCommand::Undo : EditorDocumentCommand::Redo;
		const bool Changed = Context.DocumentEditor->DispatchFocusedCommand(*Session, Command);
		auto Snapshot = MakeSnapshot();
		if (!Snapshot) return Snapshot;
		try
		{
			Json Result = Json::parse(*Snapshot);
			Result["changed"] = Changed;
			return Encode(std::move(Result));
		}
		catch (const Json::exception& Exception)
		{
			return std::unexpected(std::string("Could not construct Runtime UI history response: ") + Exception.what());
		}
	}
} // namespace PulseForgeEditor
