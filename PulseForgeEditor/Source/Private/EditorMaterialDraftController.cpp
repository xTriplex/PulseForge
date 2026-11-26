#include "Editor/EditorMaterialDraftController.h"
#include "Editor/EditorMaterialGraphAdapter.h"

#include "Assets/MaterialAssetService.h"
#include "Assets/AssetTypes.h"
#include "Editor/EditorMaterialEditorPolicy.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <utility>

namespace PulseForgeEditor
{
	namespace
	{
		std::string PathToUtf8(const std::filesystem::path& Path)
		{
			const std::u8string Encoded = Path.u8string();
			return std::string(reinterpret_cast<const char*>(Encoded.data()), Encoded.size());
		}

	} // namespace

	std::expected<void, std::string> EditorMaterialDraftController::ConvertFixedMaterialToGraph(
		PulseForge::MaterialAssetDesc& Description)
	{
		const auto GraphID = PulseForge::UUID::Generate();
		const auto ColorID = PulseForge::UUID::Generate();
		const auto OutputID = PulseForge::UUID::Generate();
		const auto ConnectionID = PulseForge::UUID::Generate();
		if (!GraphID || !ColorID || !OutputID || !ConnectionID)
			return std::unexpected("Could not allocate material graph identities");

		PulseForge::MaterialGraphSource Graph;
		Graph.GraphID = *GraphID;
		Graph.Nodes = {
			{ *ColorID, PulseForge::MaterialGraphNodeKind::ColorConstant, 0.0f, {}, 80.0, 100.0,
				{ Description.BaseColorFactor.r, Description.BaseColorFactor.g, Description.BaseColorFactor.b } },
			{ *OutputID, PulseForge::MaterialGraphNodeKind::PbrOutput, 0.0f, {}, 420.0, 100.0 }
		};
		Graph.Connections = { { *ConnectionID, *ColorID, *OutputID, 0 } };
		const auto Validation = PulseForge::ValidateMaterialGraphSource(Graph);
		if (!Validation.IsValid()) return std::unexpected(Validation.Diagnostics.front().Message);
		Description.Graph = std::move(Graph);
		Description.BaseColorFactor.r = 1.0f;
		Description.BaseColorFactor.g = 1.0f;
		Description.BaseColorFactor.b = 1.0f;
		return {};
	}

	std::string EditorMaterialDraftController::MakeKey(const PulseForge::Project& Project, const PulseForge::AssetID& Asset)
	{
		return MakeMaterialDraftKey(PathToUtf8(Project.GetRootPath().lexically_normal()), Asset.ToString());
	}

	PulseForge::MaterialAssetDesc* EditorMaterialDraftController::FindDraft(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset)
	{
		return m_Drafts.FindDraft(MakeKey(Project, Asset));
	}

	bool EditorMaterialDraftController::ContainsDraft(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.ContainsDraft(MakeKey(Project, Asset));
	}

	EditorMaterialDraftController::DraftResult EditorMaterialDraftController::LoadDraft(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset)
	{
		const std::string Key = MakeKey(Project, Asset);
		if (auto* Draft = m_Drafts.FindDraft(Key)) return std::ref(*Draft);
		if (const std::string* Error = m_Drafts.FindError(Key)) return std::unexpected(*Error);

		const auto Record = Project.GetAssetRegistry().Find(Asset);
		if (!Record || !PulseForge::HasAssetTypeExtension(Record->ProjectRelativePath, PulseForge::AssetFileType::Material))
		{
			const std::string Error = "The selected material is no longer registered.";
			m_Drafts.SetError(Key, Error);
			return std::unexpected(Error);
		}

		auto Loaded = PulseForge::MaterialAssetService::LoadSourceSnapshot(Asset, Project.GetRootPath(), Project.GetAssetRegistry());
		if (!Loaded)
		{
			m_Drafts.SetError(Key, Loaded.error().Message);
			return std::unexpected(Loaded.error().Message);
		}
		PulseForge::MaterialAssetDesc Description = std::move(Loaded->Description);
		std::string SourceBytes = std::move(Loaded->SourceBytes);
		auto& Draft = m_Drafts.PutDraft(Key, std::move(Description));
		m_Drafts.SetSourceBytes(Key, std::move(SourceBytes));
		return std::ref(Draft);
	}

	void EditorMaterialDraftController::ReplaceDraft(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset, PulseForge::MaterialAssetDesc Draft,
		std::string SourceBytes)
	{
		m_Drafts.ReplaceDraft(MakeKey(Project, Asset), std::move(Draft), std::move(SourceBytes));
	}

	const std::string* EditorMaterialDraftController::FindError(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.FindError(MakeKey(Project, Asset));
	}

	void EditorMaterialDraftController::ClearLoadError(const PulseForge::Project& Project, const PulseForge::AssetID& Asset)
	{
		m_Drafts.ClearError(MakeKey(Project, Asset));
	}

	bool EditorMaterialDraftController::IsDirty(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.IsDirty(MakeKey(Project, Asset));
	}

	bool EditorMaterialDraftController::CanUndo(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.CanUndo(MakeKey(Project, Asset));
	}

	bool EditorMaterialDraftController::CanRedo(const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.CanRedo(MakeKey(Project, Asset));
	}

	uint64_t EditorMaterialDraftController::GetContentRevision(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.GetContentRevision(MakeKey(Project, Asset));
	}

	size_t EditorMaterialDraftController::GetHistoryStateCount(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset) const
	{
		return m_Drafts.GetHistoryStateCount(MakeKey(Project, Asset));
	}

	bool EditorMaterialDraftController::BeginEdit(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset, const PulseForge::MaterialAssetDesc& InitialState)
	{
		return m_Drafts.BeginEdit(MakeKey(Project, Asset), InitialState);
	}

	void EditorMaterialDraftController::FinalizePendingEdits(bool HasActiveImGuiItem)
	{
		m_Drafts.FinalizePendingEdits(HasActiveImGuiItem);
	}

	void EditorMaterialDraftController::FinalizePendingEdits(
		const PulseForge::Project& Project, bool HasActiveImGuiItem, EditorDocumentManager& Documents)
	{
		m_Drafts.FinalizePendingEdits(HasActiveImGuiItem);
		if (HasActiveImGuiItem) return;

		// A property edit marks its document session as edited when the widget changes. If bounded history
		// admission rejected that edit, the draft has been restored to its saved history state; reconcile
		// that session without adding another revision or marking the restored draft dirty.
		for (const auto& [Identity, Session] : Documents.GetSessions())
		{
			(void)Session;
			if (Identity.Project != Project.GetDescription().ID || Identity.Kind != EditorDocumentKind::Material) continue;
			if (!m_Drafts.IsDirty(MakeKey(Project, Identity.Asset)))
				if (auto* MutableSession = Documents.Find(Identity))
					MutableSession->SavedRevision = MutableSession->Revision;
		}
	}

	std::optional<bool> EditorMaterialDraftController::ApplyHistoryStep(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset, bool Redo, EditorDocumentManager& Documents)
	{
		const std::string Key = MakeKey(Project, Asset);
		const auto Changed = m_Drafts.ApplyHistoryStep(Key, Redo);
		if (!Changed || !*Changed) return Changed;

		const PulseForgeEditor::EditorDocumentIdentity Identity{ Project.GetDescription().ID, Asset,
			PulseForgeEditor::EditorDocumentKind::Material };
		if (auto* Session = Documents.Find(Identity))
		{
			if (!Documents.MarkEdited(Identity)) return std::nullopt;
			if (!m_Drafts.IsDirty(Key)) Session->SavedRevision = Session->Revision;
		}
		return Changed;
	}

	std::expected<void, std::string> EditorMaterialDraftController::ApplyGraphHistorySequence(
		const PulseForge::Project& Project, const PulseForge::AssetID& Asset,
		std::span<const EditorGraph> GraphStates, EditorDocumentManager& Documents)
	{
		const std::string Key = MakeKey(Project, Asset);
		const auto* Current = m_Drafts.FindDraft(Key);
		if (!Current) return std::unexpected("The Material draft no longer exists");
		if (GraphStates.empty()) return {};
		const EditorDocumentIdentity Identity{ Project.GetDescription().ID, Asset, EditorDocumentKind::Material };
		if (!Documents.Find(Identity)) return std::unexpected("The Material document closed before the graph edit committed");

		std::vector<PulseForge::MaterialAssetDesc> Snapshots;
		try
		{
			Snapshots.reserve(GraphStates.size());
			PulseForge::MaterialAssetDesc Previous = *Current;
			for (const EditorGraph& Graph : GraphStates)
			{
				auto Fallbacks = GetEditorMaterialGraphFallbackValues(Graph);
				if (!Fallbacks) return std::unexpected(Fallbacks.error());
				auto MaterialGraph = FromEditorMaterialGraph(Graph);
				if (!MaterialGraph) return std::unexpected(MaterialGraph.error());
				if (Previous.Graph && *Previous.Graph == *MaterialGraph &&
					Previous.MetallicFactor == Fallbacks->MetallicFactor &&
					Previous.RoughnessFactor == Fallbacks->RoughnessFactor) continue;
				Previous.Graph = std::move(*MaterialGraph);
				Previous.MetallicFactor = Fallbacks->MetallicFactor;
				Previous.RoughnessFactor = Fallbacks->RoughnessFactor;
				Snapshots.push_back(Previous);
			}
		}
		catch (const std::bad_alloc&)
		{
			return std::unexpected("The Material graph transaction could not stage its complete history");
		}
		if (Snapshots.empty()) return {};
		auto Recorded = m_Drafts.RecordSequence(Key, Snapshots);
		if (!Recorded) return Recorded;
		if (!Documents.MarkEdited(Identity))
			return std::unexpected("The Material history was recorded but its document session could not be marked edited");
		return {};
	}

	std::expected<std::filesystem::path, std::string> EditorMaterialDraftController::Save(
		PulseForge::Project& Project, const PulseForge::AssetID& Asset, EditorDocumentManager& Documents)
	{
		const auto Record = Project.GetAssetRegistry().Find(Asset);
		if (!Record || !PulseForge::HasAssetTypeExtension(Record->ProjectRelativePath, PulseForge::AssetFileType::Material))
			return std::unexpected("The material asset is no longer registered.");

		const std::string Key = MakeKey(Project, Asset);
		PulseForge::MaterialAssetDesc* const Draft = m_Drafts.FindDraft(Key);
		if (Draft && m_Drafts.IsDirty(Key))
		{
			const std::string* const Baseline = m_Drafts.FindSourceBytes(Key);
			if (!Baseline)
				return std::unexpected("The material draft has no committed source baseline; reload before saving");
			const auto Saved = PulseForge::MaterialAssetService::SaveIfSourceUnchanged(
				Asset, Project.GetRootPath(), Project.GetAssetRegistry(), *Draft, *Baseline);
			if (!Saved) return std::unexpected(Saved.error().Message);
			m_Drafts.MarkSaved(Key, *Saved);

			const PulseForgeEditor::EditorDocumentIdentity Identity{ Project.GetDescription().ID, Asset,
				PulseForgeEditor::EditorDocumentKind::Material };
			if (const auto* Session = Documents.Find(Identity)) (void)Documents.MarkSaved(Identity, Session->Revision);
		}
		return Project.GetRootPath() / Record->ProjectRelativePath;
	}

	std::expected<void, std::string> EditorMaterialDraftController::Reload(
		PulseForge::Project& Project, const PulseForge::AssetID& Asset, EditorDocumentManager& Documents)
	{
		auto Loaded = PulseForge::MaterialAssetService::LoadSourceSnapshot(Asset, Project.GetRootPath(), Project.GetAssetRegistry());
		if (!Loaded) return std::unexpected(Loaded.error().Message);

		const std::string Key = MakeKey(Project, Asset);
		m_Drafts.ReplaceDraft(Key, std::move(Loaded->Description), std::move(Loaded->SourceBytes));
		const PulseForgeEditor::EditorDocumentIdentity Identity{ Project.GetDescription().ID, Asset,
			PulseForgeEditor::EditorDocumentKind::Material };
		if (auto* Session = Documents.Find(Identity)) Session->Revision = Session->SavedRevision;
		return {};
	}

	std::vector<PulseForge::AssetID> EditorMaterialDraftController::GetDirtyAssets(const PulseForge::Project& Project) const
	{
		const std::string Prefix = PathToUtf8(Project.GetRootPath().lexically_normal()) + ":";
		std::vector<PulseForge::AssetID> Assets;
		for (const std::string& Key : m_Drafts.GetDirtyKeys())
		{
			if (!Key.starts_with(Prefix)) continue;
			const size_t Separator = Key.rfind(':');
			if (Separator == std::string::npos) continue;
			if (auto Asset = PulseForge::UUID::Parse(std::string_view(Key).substr(Separator + 1))) Assets.push_back(*Asset);
		}
		return Assets;
	}

	void EditorMaterialDraftController::ReconcileProjectSources(PulseForge::Project& Project)
	{
		const std::string Prefix = PathToUtf8(Project.GetRootPath().lexically_normal()) + ":";
		for (const std::string& Key : m_Drafts.GetKeys())
		{
			if (!Key.starts_with(Prefix)) continue;
			const size_t Separator = Key.rfind(':');
			if (Separator == std::string::npos) continue;
			const auto AssetID = PulseForge::UUID::Parse(std::string_view(Key).substr(Separator + 1));
			if (!AssetID) continue;
			auto* Draft = m_Drafts.FindDraft(Key);
			if (!Draft) continue;

			auto Snapshot = PulseForge::MaterialAssetService::LoadSourceSnapshot(
				*AssetID, Project.GetRootPath(), Project.GetAssetRegistry());
			if (!Snapshot)
			{
				m_Drafts.SetError(Key, Snapshot.error().Message);
				continue;
			}
			const std::string* const Baseline = m_Drafts.FindSourceBytes(Key);
			if (Baseline && *Baseline == Snapshot->SourceBytes)
			{
				if (!m_Drafts.IsDirty(Key)) m_Drafts.ClearError(Key);
				continue;
			}
			if (m_Drafts.IsDirty(Key))
			{
				m_Drafts.SetError(Key, "The material source changed outside this draft. Save is blocked; reload or discard to adopt the new source.");
				continue;
			}
			m_Drafts.ReplaceDraft(Key, std::move(Snapshot->Description), std::move(Snapshot->SourceBytes));
		}
	}

	void EditorMaterialDraftController::Forget(const PulseForge::Project& Project, const PulseForge::AssetID& Asset)
	{
		m_Drafts.Forget(MakeKey(Project, Asset));
	}

	void EditorMaterialDraftController::ClearProject(const PulseForge::Project& Project)
	{
		m_Drafts.ClearProject(PathToUtf8(Project.GetRootPath().lexically_normal()) + ":");
	}
} // namespace PulseForgeEditor
