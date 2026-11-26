#pragma once

#include "Assets/MaterialAsset.h"
#include "Assets/Project.h"
#include "Editor/EditorDocumentManager.h"
#include "Editor/EditorGraphModel.h"
#include "Editor/EditorMaterialDraftStore.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace PulseForgeEditor
{
	class EditorMaterialDraftController final
	{
	public:
		using DraftResult = std::expected<std::reference_wrapper<PulseForge::MaterialAssetDesc>, std::string>;

		[[nodiscard]] static std::expected<void, std::string> ConvertFixedMaterialToGraph(
			PulseForge::MaterialAssetDesc& Description);

		[[nodiscard]] PulseForge::MaterialAssetDesc* FindDraft(const PulseForge::Project& Project, const PulseForge::AssetID& Asset);
		[[nodiscard]] bool ContainsDraft(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		[[nodiscard]] DraftResult LoadDraft(const PulseForge::Project& Project, const PulseForge::AssetID& Asset);
		void ReplaceDraft(const PulseForge::Project& Project, const PulseForge::AssetID& Asset,
			PulseForge::MaterialAssetDesc Draft, std::string SourceBytes);

		[[nodiscard]] const std::string* FindError(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		void ClearLoadError(const PulseForge::Project& Project, const PulseForge::AssetID& Asset);
		[[nodiscard]] bool IsDirty(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		[[nodiscard]] bool CanUndo(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		[[nodiscard]] bool CanRedo(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		[[nodiscard]] uint64_t GetContentRevision(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		[[nodiscard]] size_t GetHistoryStateCount(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const;
		[[nodiscard]] bool BeginEdit(
			const PulseForge::Project& Project, const PulseForge::AssetID& Asset, const PulseForge::MaterialAssetDesc& InitialState);
		void FinalizePendingEdits(bool HasActiveImGuiItem);
		void FinalizePendingEdits(const PulseForge::Project& Project, bool HasActiveImGuiItem,
			EditorDocumentManager& Documents);
		[[nodiscard]] std::optional<bool> ApplyHistoryStep(
			const PulseForge::Project& Project, const PulseForge::AssetID& Asset, bool Redo, EditorDocumentManager& Documents);
		[[nodiscard]] std::expected<void, std::string> ApplyGraphHistorySequence(
			const PulseForge::Project& Project, const PulseForge::AssetID& Asset,
			std::span<const EditorGraph> GraphStates, EditorDocumentManager& Documents);

		[[nodiscard]] std::expected<std::filesystem::path, std::string> Save(
			PulseForge::Project& Project, const PulseForge::AssetID& Asset, EditorDocumentManager& Documents);
		[[nodiscard]] std::expected<void, std::string> Reload(
			PulseForge::Project& Project, const PulseForge::AssetID& Asset, EditorDocumentManager& Documents);
		[[nodiscard]] std::vector<PulseForge::AssetID> GetDirtyAssets(const PulseForge::Project& Project) const;
		void ReconcileProjectSources(PulseForge::Project& Project);
		void Forget(const PulseForge::Project& Project, const PulseForge::AssetID& Asset);
		void ClearProject(const PulseForge::Project& Project);

	private:
		[[nodiscard]] static std::string MakeKey(const PulseForge::Project& Project, const PulseForge::AssetID& Asset);
		EditorMaterialDraftStore m_Drafts;
	};
} // namespace PulseForgeEditor
