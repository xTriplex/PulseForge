#pragma once
#include "Editor/EditorDocumentEditorRegistry.h"
#include "Editor/EditorMaterialPreviewService.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace PulseForge
{
	class Project;
}

namespace PulseForgeEditor
{
	class EditorGraphDocumentEditor;

	class EditorAssetSelector;
	class EditorMaterialDetailsActionSink;
	class EditorMaterialDetailsPanel;
	class EditorGraphDocumentEditor;
	class EditorMaterialDraftController;
	class EditorStyle;
	struct EditorMaterialDocumentEditorTestAccess;

	class EditorMaterialDocumentEditor final
	{
	public:
		using ProjectProvider = std::function<PulseForge::Project*()>;
		using AssetListProvider = std::function<std::vector<PulseForge::AssetRecord>()>;

		EditorMaterialDocumentEditor(EditorDocumentManager& Documents, EditorDocumentEditorRegistry& Editors,
			EditorMaterialDraftController& Drafts, EditorMaterialDetailsPanel& Panel, EditorAssetSelector& AssetSelector,
			EditorStyle& Style, EditorMaterialDetailsActionSink& Actions, ProjectProvider Project,
			AssetListProvider Assets);
		~EditorMaterialDocumentEditor();

		[[nodiscard]] std::expected<void, std::string> Register();
		[[nodiscard]] bool Open(EditorDocumentSession& Session, const EditorDocumentEditorContext& Context) const;
		void SetPreviewService(EditorMaterialPreviewService* Preview) noexcept { m_Preview = Preview; }

	private:
		friend struct EditorMaterialDocumentEditorTestAccess;
		struct State;
		[[nodiscard]] bool IsEligible(const EditorDocumentEditorContext& Context) const;
		[[nodiscard]] std::expected<std::unique_ptr<EditorDocumentEditorState>, std::string> LoadSession(
			const EditorDocumentEditorContext& Context) const;
		void DrawWorkspace(EditorDocumentSession& Session);
		[[nodiscard]] bool SaveSession(EditorDocumentSession& Session);
		[[nodiscard]] bool DiscardSession(EditorDocumentSession& Session);
		[[nodiscard]] bool DispatchFocusedCommand(EditorDocumentSession& Session, EditorDocumentCommand Command);
		[[nodiscard]] bool UpdateAssetLocation(EditorDocumentSession& Session,
			const std::filesystem::path& Path, std::string_view Name);
		[[nodiscard]] std::expected<void, std::string> PrepareClose(const EditorDocumentCloseContext& Context) const;

		EditorDocumentManager& m_Documents;
		EditorDocumentEditorRegistry& m_Editors;
		std::unique_ptr<EditorGraphDocumentEditor> m_GraphCanvas;
		EditorMaterialDraftController& m_Drafts;
		EditorMaterialDetailsPanel& m_Panel;
		EditorAssetSelector& m_AssetSelector;
		EditorStyle& m_Style;
		EditorMaterialDetailsActionSink& m_Actions;
		ProjectProvider m_ProjectProvider;
		AssetListProvider m_AssetListProvider;
		EditorMaterialPreviewService* m_Preview = nullptr;
	};

	struct EditorMaterialDocumentEditorTestAccess final
	{
		[[nodiscard]] static EditorGraphDocumentEditor* GraphCanvas(EditorDocumentSession& Session);
		[[nodiscard]] static EditorDocumentSession* EmbeddedGraphSession(EditorDocumentSession& Session);
		static void EnableCanvasTestCapture(EditorDocumentSession& Session);
		[[nodiscard]] static uint64_t GraphCanvasDrawCount(const EditorDocumentSession& Session);
		[[nodiscard]] static std::optional<std::array<float, 2>> PinScreenPosition(
			const EditorDocumentSession& Session, const PulseForge::UUID& Node, bool Output, uint8_t Slot = 0);
		[[nodiscard]] static std::optional<size_t> EmbeddedConnectionCount(const EditorDocumentSession& Session);
		[[nodiscard]] static std::string GetEmbeddedError(const EditorDocumentSession& Session);
		[[nodiscard]] static std::string GetEmbeddedLinkProbe(const EditorDocumentSession& Session);
		[[nodiscard]] static PulseForge::UUID GetEmbeddedHoveredPin(EditorDocumentSession& Session);
	};
}
