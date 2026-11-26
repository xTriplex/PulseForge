#pragma once

#include "Assets/AssetRegistry.h"

#include <array>
#include <optional>
#include <vector>

namespace PulseForge
{
	class Project;
}

namespace PulseForgeEditor
{
	class EditorAssetSelector;
	class EditorMaterialDraftController;
	class EditorStyle;
	struct EditorMaterialDetailsPanelTestAccess;

	class EditorMaterialDetailsActionSink
	{
	public:
		virtual ~EditorMaterialDetailsActionSink() = default;
		virtual bool SaveMaterialFromDetails(const PulseForge::AssetID& Asset) = 0;
		virtual bool RevertMaterialFromDetails(const PulseForge::AssetID& Asset) = 0;
		virtual void MaterialDetailsDraftEdited(const PulseForge::UUID& Project, const PulseForge::AssetID& Asset) = 0;
	};

	class EditorMaterialDetailsPanel final
	{
	public:
		void DrawContents(const PulseForge::Project* Project, std::optional<PulseForge::AssetID>& SelectedAsset,
			const std::vector<PulseForge::AssetRecord>& Assets, EditorMaterialDraftController& Drafts, EditorAssetSelector& AssetSelector,
			EditorStyle& Style, EditorMaterialDetailsActionSink& Actions);
		void DrawEditorContents(const PulseForge::Project& Project, const PulseForge::AssetID& Asset,
			const std::vector<PulseForge::AssetRecord>& Assets, EditorMaterialDraftController& Drafts, EditorAssetSelector& AssetSelector,
			EditorStyle& Style, EditorMaterialDetailsActionSink& Actions, bool ShowActions = true);

	private:
		friend struct EditorMaterialDetailsPanelTestAccess;
		[[nodiscard]] bool DrawMaterialProperties(const PulseForge::Project& Project, const PulseForge::AssetRecord& Asset,
			const std::vector<PulseForge::AssetRecord>& Assets, EditorMaterialDraftController& Drafts, EditorAssetSelector& AssetSelector,
			EditorStyle& Style, EditorMaterialDetailsActionSink& Actions);
		void DrawMaterialActions(const PulseForge::AssetRecord& Asset, const PulseForge::Project& Project,
			EditorMaterialDraftController& Drafts, EditorStyle& Style, EditorMaterialDetailsActionSink& Actions);
		bool m_CapturePropertyBoundsForTesting = false;
		std::optional<std::array<float, 4>> m_MetallicControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_RoughnessControlBoundsForTesting;
	};

	struct EditorMaterialDetailsPanelTestAccess final
	{
		static void CapturePropertyBounds(EditorMaterialDetailsPanel& Panel, bool Capture)
		{
			Panel.m_CapturePropertyBoundsForTesting = Capture;
			Panel.m_MetallicControlBoundsForTesting.reset();
			Panel.m_RoughnessControlBoundsForTesting.reset();
		}
		[[nodiscard]] static std::optional<std::array<float, 4>> MetallicControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_MetallicControlBoundsForTesting;
		}
		[[nodiscard]] static std::optional<std::array<float, 4>> RoughnessControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_RoughnessControlBoundsForTesting;
		}
	};
} // namespace PulseForgeEditor
