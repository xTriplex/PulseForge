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
		std::optional<std::array<float, 4>> m_BaseColorFactorControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_AlphaCutoffControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_MetallicControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_RoughnessControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_NormalScaleControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_OcclusionStrengthControlBoundsForTesting;
		std::optional<std::array<float, 4>> m_EmissiveFactorControlBoundsForTesting;
	};

	struct EditorMaterialDetailsPanelTestAccess final
	{
		static void CapturePropertyBounds(EditorMaterialDetailsPanel& Panel, bool Capture)
		{
			Panel.m_CapturePropertyBoundsForTesting = Capture;
			Panel.m_BaseColorFactorControlBoundsForTesting.reset();
			Panel.m_AlphaCutoffControlBoundsForTesting.reset();
			Panel.m_MetallicControlBoundsForTesting.reset();
			Panel.m_RoughnessControlBoundsForTesting.reset();
			Panel.m_NormalScaleControlBoundsForTesting.reset();
			Panel.m_OcclusionStrengthControlBoundsForTesting.reset();
			Panel.m_EmissiveFactorControlBoundsForTesting.reset();
		}
		[[nodiscard]] static std::optional<std::array<float, 4>> BaseColorFactorControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_BaseColorFactorControlBoundsForTesting;
		}
		[[nodiscard]] static std::optional<std::array<float, 4>> AlphaCutoffControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_AlphaCutoffControlBoundsForTesting;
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
		[[nodiscard]] static std::optional<std::array<float, 4>> NormalScaleControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_NormalScaleControlBoundsForTesting;
		}
		[[nodiscard]] static std::optional<std::array<float, 4>> OcclusionStrengthControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_OcclusionStrengthControlBoundsForTesting;
		}
		[[nodiscard]] static std::optional<std::array<float, 4>> EmissiveFactorControlBounds(
			const EditorMaterialDetailsPanel& Panel)
		{
			return Panel.m_EmissiveFactorControlBoundsForTesting;
		}
	};
} // namespace PulseForgeEditor
