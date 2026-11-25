#pragma once

#include "Assets/MaterialAsset.h"
#include "Editor/EditorSnapshotHistory.h"

#include <cstdint>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace PulseForgeEditor
{
	struct EditorMaterialDraftHistoryLimits final
	{
		size_t MaximumStates = 129;
		size_t MaximumBytes = 32 * 1024 * 1024;
		size_t MaximumPreparationBytes = 128 * 1024 * 1024;
	};

	class EditorMaterialDraftStore final
	{
	public:
		explicit EditorMaterialDraftStore(EditorMaterialDraftHistoryLimits HistoryLimits = {})
			: m_HistoryLimits(HistoryLimits) {}

		[[nodiscard]] bool ContainsDraft(std::string_view Key) const;
		[[nodiscard]] PulseForge::MaterialAssetDesc* FindDraft(std::string_view Key);
		[[nodiscard]] const PulseForge::MaterialAssetDesc* FindDraft(std::string_view Key) const;
		PulseForge::MaterialAssetDesc& PutDraft(std::string Key, PulseForge::MaterialAssetDesc Draft);
		void ReplaceDraft(std::string Key, PulseForge::MaterialAssetDesc Draft);

		[[nodiscard]] const std::string* FindError(std::string_view Key) const;
		void SetError(std::string Key, std::string Error);
		void ClearError(std::string_view Key);

		[[nodiscard]] bool IsDirty(std::string_view Key) const;
		[[nodiscard]] std::vector<std::string> GetDirtyKeys() const;
		[[nodiscard]] std::vector<std::string> GetKeys() const;
		[[nodiscard]] bool CanUndo(std::string_view Key) const;
		[[nodiscard]] bool CanRedo(std::string_view Key) const;
		[[nodiscard]] uint64_t GetContentRevision(std::string_view Key) const noexcept;
		[[nodiscard]] size_t GetHistoryStateCount(std::string_view Key) const noexcept;
		[[nodiscard]] size_t GetHistoryRetainedBytes(std::string_view Key) const noexcept;
		[[nodiscard]] bool BeginEdit(std::string_view Key, const PulseForge::MaterialAssetDesc& InitialState);
		[[nodiscard]] std::expected<void, std::string> RecordSequence(
			std::string_view Key, std::span<const PulseForge::MaterialAssetDesc> States);
		void FinalizePendingEdits(bool HasActiveImGuiItem);
		[[nodiscard]] std::optional<bool> ApplyHistoryStep(std::string_view Key, bool Redo);
		void MarkSaved(std::string_view Key);
		void MarkSaved(std::string_view Key, std::string SourceBytes);
		void SetSourceBytes(std::string Key, std::string SourceBytes);
		void ReplaceDraft(std::string Key, PulseForge::MaterialAssetDesc Draft, std::string SourceBytes);
		[[nodiscard]] const std::string* FindSourceBytes(std::string_view Key) const;
		void Forget(std::string_view Key);
		void ClearProject(std::string_view ProjectKeyPrefix);

	private:
		struct Entry final
		{
			std::optional<PulseForge::MaterialAssetDesc> Draft;
			EditorSnapshotHistory<PulseForge::MaterialAssetDesc> History;
			std::optional<PulseForge::MaterialAssetDesc> EditStart;
			std::optional<std::string> Error;
			std::optional<std::string> SavedSourceBytes;
			uint64_t ContentRevision = 0;
			bool Dirty = false;
		};

		[[nodiscard]] Entry* FindEntry(std::string_view Key);
		[[nodiscard]] const Entry* FindEntry(std::string_view Key) const;
		[[nodiscard]] static bool KeyMatchesProject(std::string_view Key, std::string_view Prefix) noexcept;
		EditorMaterialDraftHistoryLimits m_HistoryLimits;
		std::unordered_map<std::string, Entry> m_Entries;
	};
} // namespace PulseForgeEditor
