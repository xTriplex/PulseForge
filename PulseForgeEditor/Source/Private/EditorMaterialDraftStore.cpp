#include "Editor/EditorMaterialDraftStore.h"

#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace PulseForgeEditor
{
	namespace
	{
		void AdvanceContentRevision(uint64_t& Revision) noexcept
		{
			++Revision;
			if (Revision == 0) ++Revision;
		}

		size_t AddEstimatedBytes(size_t Total, size_t Amount) noexcept
		{
			return Amount > (std::numeric_limits<size_t>::max)() - Total
				? (std::numeric_limits<size_t>::max)() : Total + Amount;
		}

		size_t MultiplyEstimatedBytes(size_t Count, size_t ElementSize) noexcept
		{
			return Count && ElementSize > (std::numeric_limits<size_t>::max)() / Count
				? (std::numeric_limits<size_t>::max)() : Count * ElementSize;
		}

		size_t EstimateMaterialHistorySnapshotBytes(const PulseForge::MaterialAssetDesc& Snapshot) noexcept
		{
			size_t Total = sizeof(PulseForge::MaterialAssetDesc);
			if (!Snapshot.Graph) return Total;
			Total = AddEstimatedBytes(Total, MultiplyEstimatedBytes(
				Snapshot.Graph->Nodes.capacity(), sizeof(PulseForge::MaterialGraphNode)));
			Total = AddEstimatedBytes(Total, MultiplyEstimatedBytes(
				Snapshot.Graph->Connections.capacity(), sizeof(PulseForge::MaterialGraphConnection)));
			for (const auto& Node : Snapshot.Graph->Nodes)
				Total = AddEstimatedBytes(Total, Node.ParameterName.capacity());
			return Total;
		}
	} // namespace

	bool EditorMaterialDraftStore::ContainsDraft(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Draft.has_value();
	}

	PulseForge::MaterialAssetDesc* EditorMaterialDraftStore::FindDraft(std::string_view Key)
	{
		Entry* const Found = FindEntry(Key);
		return Found && Found->Draft ? &*Found->Draft : nullptr;
	}

	const PulseForge::MaterialAssetDesc* EditorMaterialDraftStore::FindDraft(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Draft ? &*Found->Draft : nullptr;
	}

	PulseForge::MaterialAssetDesc& EditorMaterialDraftStore::PutDraft(std::string Key, PulseForge::MaterialAssetDesc Draft)
	{
		Entry& State = m_Entries[std::move(Key)];
		State.Draft = std::move(Draft);
		AdvanceContentRevision(State.ContentRevision);
		if (State.History.IsEmpty()) State.History.Reset(*State.Draft);
		return *State.Draft;
	}

	void EditorMaterialDraftStore::ReplaceDraft(std::string Key, PulseForge::MaterialAssetDesc Draft)
	{
		Entry& State = m_Entries[std::move(Key)];
		State.Draft = std::move(Draft);
		AdvanceContentRevision(State.ContentRevision);
		State.History.Reset(*State.Draft);
		State.EditStart.reset();
		State.Error.reset();
		State.SavedSourceBytes.reset();
		State.Dirty = false;
	}

	const std::string* EditorMaterialDraftStore::FindError(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Error ? &*Found->Error : nullptr;
	}

	void EditorMaterialDraftStore::SetError(std::string Key, std::string Error)
	{
		m_Entries[std::move(Key)].Error = std::move(Error);
	}

	void EditorMaterialDraftStore::ClearError(std::string_view Key)
	{
		if (Entry* const Found = FindEntry(Key)) Found->Error.reset();
	}

	bool EditorMaterialDraftStore::IsDirty(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Dirty;
	}

	std::vector<std::string> EditorMaterialDraftStore::GetDirtyKeys() const
	{
		std::vector<std::string> Keys;
		for (const auto& [Key, State] : m_Entries)
			if (State.Dirty) Keys.push_back(Key);
		return Keys;
	}

	std::vector<std::string> EditorMaterialDraftStore::GetKeys() const
	{
		std::vector<std::string> Keys;
		Keys.reserve(m_Entries.size());
		for (const auto& [Key, State] : m_Entries)
		{
			if (State.Draft) Keys.push_back(Key);
		}
		return Keys;
	}

	bool EditorMaterialDraftStore::CanUndo(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Draft && Found->History.CanUndo();
	}

	bool EditorMaterialDraftStore::CanRedo(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Draft && Found->History.CanRedo();
	}

	uint64_t EditorMaterialDraftStore::GetContentRevision(std::string_view Key) const noexcept
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->Draft ? Found->ContentRevision : 0;
	}

	size_t EditorMaterialDraftStore::GetHistoryStateCount(std::string_view Key) const noexcept
	{
		const Entry* const Found = FindEntry(Key);
		return Found ? Found->History.GetStateCount() : 0;
	}

	size_t EditorMaterialDraftStore::GetHistoryRetainedBytes(std::string_view Key) const noexcept
	{
		const Entry* const Found = FindEntry(Key);
		return Found ? Found->History.GetRetainedBytes(EstimateMaterialHistorySnapshotBytes) : 0;
	}

	bool EditorMaterialDraftStore::BeginEdit(std::string_view Key, const PulseForge::MaterialAssetDesc& InitialState)
	{
		Entry* const Found = FindEntry(Key);
		if (!Found || !Found->Draft) return false;
		const bool NewEdit = !Found->EditStart.has_value();
		if (NewEdit) Found->EditStart = InitialState;
		AdvanceContentRevision(Found->ContentRevision);
		Found->Dirty = true;
		return NewEdit;
	}

	std::expected<void, std::string> EditorMaterialDraftStore::RecordSequence(
		std::string_view Key, std::span<const PulseForge::MaterialAssetDesc> States)
	{
		Entry* const Found = FindEntry(Key);
		if (!Found || !Found->Draft) return std::unexpected("The Material draft no longer exists");
		if (Found->EditStart) return std::unexpected("Finish the active Material property edit before changing the graph");
		if (States.empty()) return {};
		try
		{
			static_assert(std::is_nothrow_move_assignable_v<PulseForge::MaterialAssetDesc>,
				"Material graph history publication requires a no-throw draft move after admission");
			PulseForge::MaterialAssetDesc FinalState = States.back();
			EditorSnapshotHistory<PulseForge::MaterialAssetDesc> NextHistory = Found->History;
			if (!NextHistory.RecordBoundedSequence(States, m_HistoryLimits.MaximumStates, m_HistoryLimits.MaximumBytes,
				m_HistoryLimits.MaximumPreparationBytes, EstimateMaterialHistorySnapshotBytes))
				return std::unexpected("The complete graph edit sequence exceeds the Material history budget or could not be staged");
			Found->History = std::move(NextHistory);
			*Found->Draft = std::move(FinalState);
			for (size_t Index = 0; Index < States.size(); ++Index)
				AdvanceContentRevision(Found->ContentRevision);
			Found->Dirty = Found->History.IsDirty();
			Found->Error.reset();
			return {};
		}
		catch (const std::bad_alloc&)
		{
			return std::unexpected("The Material graph history sequence could not be staged; the draft was not changed");
		}
	}

	void EditorMaterialDraftStore::FinalizePendingEdits(bool HasActiveImGuiItem)
	{
		if (HasActiveImGuiItem) return;
		for (auto& [Key, State] : m_Entries)
		{
			(void)Key;
			if (!State.EditStart) continue;
			if (State.Draft)
			{
				if (State.History.IsEmpty()) State.History.Reset(*State.EditStart);
				if (State.History.RecordBounded(*State.Draft, m_HistoryLimits.MaximumStates, m_HistoryLimits.MaximumBytes,
					m_HistoryLimits.MaximumPreparationBytes, EstimateMaterialHistorySnapshotBytes))
				{
					State.Dirty = State.History.IsDirty();
					State.Error.reset();
				}
				else
				{
					*State.Draft = std::move(*State.EditStart);
					AdvanceContentRevision(State.ContentRevision);
					State.Dirty = State.History.IsDirty();
					State.Error = "The Material edit exceeded the bounded history budget; the prior draft value was restored.";
				}
			}
			State.EditStart.reset();
		}
	}

	std::optional<bool> EditorMaterialDraftStore::ApplyHistoryStep(std::string_view Key, bool Redo)
	{
		Entry* const Found = FindEntry(Key);
		if (!Found || !Found->Draft || Found->History.IsEmpty()) return std::nullopt;
		const bool Changed = Redo ? Found->History.Redo() : Found->History.Undo();
		if (Changed)
		{
			*Found->Draft = Found->History.GetCurrent();
			AdvanceContentRevision(Found->ContentRevision);
			Found->Dirty = Found->History.IsDirty();
		}
		return Changed;
	}

	void EditorMaterialDraftStore::MarkSaved(std::string_view Key)
	{
		if (Entry* const Found = FindEntry(Key))
		{
			Found->Dirty = false;
			Found->Error.reset();
			if (!Found->History.IsEmpty()) Found->History.MarkSaved();
		}
	}

	void EditorMaterialDraftStore::MarkSaved(std::string_view Key, std::string SourceBytes)
	{
		MarkSaved(Key);
		if (Entry* const Found = FindEntry(Key)) Found->SavedSourceBytes = std::move(SourceBytes);
	}

	void EditorMaterialDraftStore::SetSourceBytes(std::string Key, std::string SourceBytes)
	{
		m_Entries[std::move(Key)].SavedSourceBytes = std::move(SourceBytes);
	}

	void EditorMaterialDraftStore::ReplaceDraft(std::string Key, PulseForge::MaterialAssetDesc Draft, std::string SourceBytes)
	{
		ReplaceDraft(Key, std::move(Draft));
		SetSourceBytes(std::move(Key), std::move(SourceBytes));
	}

	const std::string* EditorMaterialDraftStore::FindSourceBytes(std::string_view Key) const
	{
		const Entry* const Found = FindEntry(Key);
		return Found && Found->SavedSourceBytes ? &*Found->SavedSourceBytes : nullptr;
	}

	void EditorMaterialDraftStore::Forget(std::string_view Key)
	{
		m_Entries.erase(std::string(Key));
	}

	void EditorMaterialDraftStore::ClearProject(std::string_view ProjectKeyPrefix)
	{
		for (auto Entry = m_Entries.begin(); Entry != m_Entries.end();)
		{
			if (KeyMatchesProject(Entry->first, ProjectKeyPrefix)) Entry = m_Entries.erase(Entry);
			else ++Entry;
		}
	}

	EditorMaterialDraftStore::Entry* EditorMaterialDraftStore::FindEntry(std::string_view Key)
	{
		const auto Found = m_Entries.find(std::string(Key));
		return Found == m_Entries.end() ? nullptr : &Found->second;
	}

	const EditorMaterialDraftStore::Entry* EditorMaterialDraftStore::FindEntry(std::string_view Key) const
	{
		const auto Found = m_Entries.find(std::string(Key));
		return Found == m_Entries.end() ? nullptr : &Found->second;
	}

	bool EditorMaterialDraftStore::KeyMatchesProject(std::string_view Key, std::string_view Prefix) noexcept
	{
		return Key.starts_with(Prefix);
	}
} // namespace PulseForgeEditor
