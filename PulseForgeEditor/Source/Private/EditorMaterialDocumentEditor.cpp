#include "Editor/EditorMaterialDocumentEditor.h"

#include "Assets/AssetTypes.h"
#include "Assets/Project.h"
#include "Editor/EditorAssetSelector.h"
#include "Editor/EditorMaterialDetailsPanel.h"
#include "Editor/EditorMaterialDraftController.h"
#include "Editor/EditorGraphDocumentEditor.h"
#include "Editor/EditorMaterialGraphAdapter.h"
#include "Editor/EditorStyle.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace PulseForgeEditor
{
	struct EditorMaterialDocumentEditor::State final : EditorDocumentEditorState
	{
		EditorGraphDocumentEditor* SharedCanvas = nullptr;
		std::unique_ptr<EditorDocumentSession> GraphSession;
		uint64_t GraphCanvasDrawCount = 0;
		uint64_t AdaptedDraftRevision = 0;
		bool CaptureGraphCanvasForTesting = false;
		std::string Error;
	};

	EditorGraphDocumentEditor* EditorMaterialDocumentEditorTestAccess::GraphCanvas(EditorDocumentSession& Session)
	{
		auto* const Current = dynamic_cast<EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		return Current ? Current->SharedCanvas : nullptr;
	}

	EditorDocumentSession* EditorMaterialDocumentEditorTestAccess::EmbeddedGraphSession(EditorDocumentSession& Session)
	{
		auto* const Current = dynamic_cast<EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		return Current ? Current->GraphSession.get() : nullptr;
	}

	uint64_t EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(const EditorDocumentSession& Session)
	{
		const auto* const Current = dynamic_cast<const EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		return Current ? Current->GraphCanvasDrawCount : 0;
	}

	void EditorMaterialDocumentEditorTestAccess::EnableCanvasTestCapture(EditorDocumentSession& Session)
	{
		if (auto* const Current = dynamic_cast<EditorMaterialDocumentEditor::State*>(Session.EditorState.get()))
		{
			Current->CaptureGraphCanvasForTesting = true;
			if (Current->SharedCanvas && Current->GraphSession)
				Current->SharedCanvas->CaptureEmbeddedPresentationForTesting(*Current->GraphSession, true);
		}
	}

	std::optional<std::array<float, 2>> EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
		const EditorDocumentSession& Session, const PulseForge::UUID& Node, bool Output, uint8_t Slot)
	{
		const auto* const Current = dynamic_cast<const EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		if (!Current || !Current->SharedCanvas || !Current->GraphSession) return std::nullopt;
		const auto Position = Current->SharedCanvas->GetEmbeddedPinScreenPositionForTesting(*Current->GraphSession,
			PulseForge::GetMaterialGraphPinID(Node, Output, Slot));
		if (!Position) return std::nullopt;
		return std::array<float, 2>{ static_cast<float>(Position->X), static_cast<float>(Position->Y) };
	}

	std::optional<size_t> EditorMaterialDocumentEditorTestAccess::EmbeddedConnectionCount(
		const EditorDocumentSession& Session)
	{
		const auto* const Current = dynamic_cast<const EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		if (!Current || !Current->SharedCanvas || !Current->GraphSession) return std::nullopt;
		return Current->SharedCanvas->GetEmbeddedGraph(*Current->GraphSession).Connections.size();
	}

	std::string EditorMaterialDocumentEditorTestAccess::GetEmbeddedError(const EditorDocumentSession& Session)
	{
		const auto* const Current = dynamic_cast<const EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		if (!Current || !Current->SharedCanvas || !Current->GraphSession) return {};
		return Current->SharedCanvas->GetEmbeddedErrorForTesting(*Current->GraphSession);
	}

	std::string EditorMaterialDocumentEditorTestAccess::GetEmbeddedLinkProbe(const EditorDocumentSession& Session)
	{
		const auto* const Current = dynamic_cast<const EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		if (!Current || !Current->SharedCanvas || !Current->GraphSession) return {};
		return Current->SharedCanvas->GetEmbeddedLinkProbeForTesting(*Current->GraphSession);
	}

	PulseForge::UUID EditorMaterialDocumentEditorTestAccess::GetEmbeddedHoveredPin(EditorDocumentSession& Session)
	{
		auto* const Current = dynamic_cast<EditorMaterialDocumentEditor::State*>(Session.EditorState.get());
		if (!Current || !Current->SharedCanvas || !Current->GraphSession) return {};
		return Current->SharedCanvas->GetEmbeddedHoveredPinForTesting(*Current->GraphSession);
	}


	EditorMaterialDocumentEditor::EditorMaterialDocumentEditor(EditorDocumentManager& Documents,
		EditorDocumentEditorRegistry& Editors, EditorMaterialDraftController& Drafts, EditorMaterialDetailsPanel& Panel,
		EditorAssetSelector& AssetSelector, EditorStyle& Style, EditorMaterialDetailsActionSink& Actions,
		ProjectProvider Project, AssetListProvider Assets)
		: m_Documents(Documents), m_Editors(Editors), m_GraphCanvas(std::make_unique<EditorGraphDocumentEditor>(Documents, Editors)),
		  m_Drafts(Drafts), m_Panel(Panel), m_AssetSelector(AssetSelector),
		  m_Style(Style), m_Actions(Actions), m_ProjectProvider(std::move(Project)), m_AssetListProvider(std::move(Assets))
	{
	}

	EditorMaterialDocumentEditor::~EditorMaterialDocumentEditor() = default;

	std::expected<void, std::string> EditorMaterialDocumentEditor::Register()
	{
		EditorDocumentEditorAdapter Adapter;
		Adapter.Kind = EditorDocumentKind::Material;
		Adapter.IsEligible = [this](const auto& Context) { return IsEligible(Context); };
		Adapter.LoadSession = [this](const auto& Context) { return LoadSession(Context); };
		Adapter.DrawWorkspace = [this](auto& Session) { DrawWorkspace(Session); };
		Adapter.Save = [this](auto& Session, uint64_t) { return SaveSession(Session); };
		Adapter.Discard = [this](auto& Session) { return DiscardSession(Session); };
		Adapter.FocusedCommand = [this](auto& Session, auto Command) { return DispatchFocusedCommand(Session, Command); };
		Adapter.AssetLocationChanged = [this](auto& Session, const auto& Path, std::string_view Name)
		{ return UpdateAssetLocation(Session, Path, Name); };
		Adapter.PrepareClose = [this](const auto& Context) { return PrepareClose(Context); };
		return m_Editors.Register(std::move(Adapter));
	}

	bool EditorMaterialDocumentEditor::Open(EditorDocumentSession& Session, const EditorDocumentEditorContext& Context) const
	{
		if (Session.Identity.Kind != EditorDocumentKind::Material || !m_Editors.Load(Session, Context)) return false;
		auto* Current = dynamic_cast<State*>(Session.EditorState.get());
		PulseForge::Project* const Project = m_ProjectProvider ? m_ProjectProvider() : nullptr;
		if (!Current || !Project || Project->GetDescription().ID != Session.Identity.Project) return false;
		PulseForge::MaterialAssetDesc* const Draft = m_Drafts.FindDraft(*Project, Session.Identity.Asset);
		if (!Draft || !Draft->Graph) return true;
		auto Graph = ToEditorMaterialGraph(*Draft->Graph);
		if (!Graph)
		{
			Current->Error = "Could not adapt the saved Material graph to the shared editor: " + Graph.error();
			return false;
		}
		Current->GraphSession = m_GraphCanvas->CreateEmbeddedSession(Session.Identity,
			Session.ProjectRelativePath, Session.DisplayName, Session.HostID, Session.SessionGeneration,
			std::move(*Graph), MakeMaterialGraphEditorSchema());
		if (!Current->GraphSession)
		{
			Current->Error = "Could not create the shared Material graph workspace";
			return false;
		}
		if (Current->CaptureGraphCanvasForTesting)
			m_GraphCanvas->CaptureEmbeddedPresentationForTesting(*Current->GraphSession, true);
		Current->AdaptedDraftRevision = m_Drafts.GetContentRevision(*Project, Session.Identity.Asset);
		return true;
	}

	bool EditorMaterialDocumentEditor::IsEligible(const EditorDocumentEditorContext& Context) const
	{
		if (Context.Identity.Kind != EditorDocumentKind::Material || !Context.Registry) return false;
		const auto Asset = Context.Registry->Find(Context.Identity.Asset);
		return Asset && PulseForge::HasAssetTypeExtension(Asset->ProjectRelativePath, PulseForge::AssetFileType::Material);
	}

	std::expected<std::unique_ptr<EditorDocumentEditorState>, std::string>
	EditorMaterialDocumentEditor::LoadSession(const EditorDocumentEditorContext& Context) const
	{
		PulseForge::Project* const Project = m_ProjectProvider ? m_ProjectProvider() : nullptr;
		if (!Project || Project->GetDescription().ID != Context.Identity.Project ||
			&Project->GetAssetRegistry() != Context.Registry)
			return std::unexpected("The active project changed while opening this material document");
		auto Draft = m_Drafts.LoadDraft(*Project, Context.Identity.Asset);
		if (!Draft) return std::unexpected("Could not open material draft: " + Draft.error());
		auto StateValue = std::make_unique<State>();
		StateValue->SharedCanvas = m_GraphCanvas.get();
		return std::unique_ptr<EditorDocumentEditorState>(std::move(StateValue));
	}

	void EditorMaterialDocumentEditor::DrawWorkspace(EditorDocumentSession& Session)
	{
		State* const Current = dynamic_cast<State*>(Session.EditorState.get());
		PulseForge::Project* const Project = m_ProjectProvider ? m_ProjectProvider() : nullptr;
		if (!Current || !Project || Project->GetDescription().ID != Session.Identity.Project)
		{
			m_Style.EmptyState(EditorIcon::Warning, "The material document project is no longer active.");
			return;
		}
		if (ImGui::Button("Undo")) (void)DispatchFocusedCommand(Session, EditorDocumentCommand::Undo);
		ImGui::SameLine();
		if (ImGui::Button("Redo")) (void)DispatchFocusedCommand(Session, EditorDocumentCommand::Redo);
		ImGui::SameLine();
		ImGui::BeginDisabled(!Session.IsDirty());
		if (ImGui::Button("Save"))
		{
			if (!SaveSession(Session) && Current->Error.empty()) Current->Error = "The material could not be saved.";
		}
		ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::BeginDisabled(!Session.IsDirty());
		if (ImGui::Button("Discard") && !DiscardSession(Session) && Current->Error.empty())
			Current->Error = "The material draft could not be reloaded.";
		ImGui::EndDisabled();
		ImGui::SameLine();
		if (Session.IsDirty()) ImGui::TextDisabled("Unsaved changes");
		else ImGui::TextDisabled("Saved");
		ImGui::Separator();
		const std::vector<PulseForge::AssetRecord> Assets = m_AssetListProvider();
		m_Panel.DrawEditorContents(*Project, Session.Identity.Asset, Assets, m_Drafts,
			m_AssetSelector, m_Style, m_Actions, false);
		if (PulseForge::MaterialAssetDesc* Draft = m_Drafts.FindDraft(*Project, Session.Identity.Asset))
		{
			ImGui::SeparatorText("Material Graph Source");
			if (!Draft->Graph)
			{
				Current->GraphSession.reset();
				if (ImGui::Button("Convert fixed material to graph"))
				{
					const PulseForge::MaterialAssetDesc Before = *Draft;
					auto Graph = EditorMaterialDraftController::ConvertFixedMaterialToGraph(*Draft);
					if (!Graph)
						Current->Error = Graph.error();
					else
					{
						if (m_Drafts.BeginEdit(*Project, Session.Identity.Asset, Before))
							(void)m_Documents.MarkEdited(Session.Identity);
						Current->Error.clear();
					}
				}
				ImGui::TextWrapped("Converts the fixed base-color factor to an RGB graph node. Existing texture, alpha, surface, and sidedness settings stay on this Material asset.");
			}
			else
			{
				const uint64_t DraftRevision = m_Drafts.GetContentRevision(*Project, Session.Identity.Asset);
				if (!Current->GraphSession || Current->AdaptedDraftRevision != DraftRevision)
				{
					auto Adapted = ToEditorMaterialGraph(*Draft->Graph);
					if (!Adapted)
						Current->Error = "Could not adapt the current Material graph: " + Adapted.error();
					else
					{
						if (!Current->GraphSession)
						{
							Current->GraphSession = m_GraphCanvas->CreateEmbeddedSession(Session.Identity,
								Session.ProjectRelativePath, Session.DisplayName, Session.HostID, Session.SessionGeneration,
								std::move(*Adapted), MakeMaterialGraphEditorSchema());
							if (Current->GraphSession && Current->CaptureGraphCanvasForTesting)
								m_GraphCanvas->CaptureEmbeddedPresentationForTesting(*Current->GraphSession, true);
						}
						else if (!m_GraphCanvas->SetEmbeddedGraph(*Current->GraphSession, std::move(*Adapted)))
							Current->Error = "The shared Material graph workspace could not accept the current draft";
						Current->AdaptedDraftRevision = DraftRevision;
					}
				}
				Current->SharedCanvas = m_GraphCanvas.get();
				if (!Current->GraphSession && Current->Error.empty())
					Current->Error = "The shared Material graph workspace could not be created";
				const auto Validation = PulseForge::ValidateMaterialGraphSource(*Draft->Graph);
				if (!Validation.IsValid())
					ImGui::TextColored(m_Style.GetColor(EditorColorToken::Error), "Graph source is invalid: %s",
						Validation.Diagnostics.front().Message.c_str());
				else
					ImGui::TextDisabled("Graph source is valid. Cooking compiles this graph to a Vulkan SPIR-V product.");
				if (Current->GraphSession)
				{
					++Current->GraphCanvasDrawCount;
					m_GraphCanvas->DrawEmbeddedWorkspace(*Current->GraphSession,
						[this, Project, Asset = Session.Identity.Asset, Current](std::span<const EditorGraph> GraphStates,
							std::string& Error)
						{
							auto Result = m_Drafts.ApplyGraphHistorySequence(*Project, Asset, GraphStates, m_Documents);
							if (!Result)
							{
								Error = Result.error();
								return false;
							}
							// Material pins are derived from stable node identity and source slots,
							// not stored independently in MaterialGraphSource. Re-adapt the committed
							// source now so the live canvas adopts those canonical pin IDs before it
							// publishes the new embedded history base.
							const PulseForge::MaterialAssetDesc* Updated = m_Drafts.FindDraft(*Project, Asset);
							auto Canonical = Updated && Updated->Graph
								? ToEditorMaterialGraph(*Updated->Graph)
								: std::expected<EditorGraph, std::string>(std::unexpected("The committed Material graph is unavailable"));
							if (!Canonical || !Current->GraphSession ||
								!m_GraphCanvas->SetEmbeddedGraph(*Current->GraphSession, std::move(*Canonical)))
							{
								Error = Canonical ? "The Material canvas could not adopt the committed graph identity" : Canonical.error();
								return false;
							}
							Current->AdaptedDraftRevision = m_Drafts.GetContentRevision(*Project, Asset);
							return true;
						},
						[this, Project, Asset = Session.Identity.Asset, Current](bool Redo)
						{
							const auto Changed = m_Drafts.ApplyHistoryStep(*Project, Asset, Redo, m_Documents);
							if (!Changed || !*Changed) return false;
							PulseForge::MaterialAssetDesc* Updated = m_Drafts.FindDraft(*Project, Asset);
							if (!Updated || !Updated->Graph) return false;
							auto Adapted = ToEditorMaterialGraph(*Updated->Graph);
							if (!Adapted || !Current->GraphSession ||
								!m_GraphCanvas->SetEmbeddedGraph(*Current->GraphSession, std::move(*Adapted))) return false;
							Current->AdaptedDraftRevision = m_Drafts.GetContentRevision(*Project, Asset);
							return true;
						});
				}
				ImGui::TextDisabled("Scalar graph outputs replicate to RGB. RGB graph values feed PBR base color; other material and texture settings remain on this Material asset.");
			}
		}
		ImGui::SeparatorText("Draft Preview");
		if (m_Preview)
		{
			const ImVec2 Available = ImGui::GetContentRegionAvail();
			const float Width = (std::min)(Available.x, 480.0f);
			const float Height = Width * (240.0f / 320.0f);
			const uint64_t DraftContentRevision = m_Drafts.GetContentRevision(*Project, Session.Identity.Asset);
			const bool Shown = m_Preview->Draw(Session.SessionGeneration, DraftContentRevision, Width, Height);
			const std::string& PreviewError = m_Preview->GetError(Session.SessionGeneration);
			if (!PreviewError.empty())
			{
				ImGui::TextWrapped(Shown ? "Last complete preview retained. New draft preview unavailable: %s" :
					"Preview unavailable: %s", PreviewError.c_str());
				if (ImGui::SmallButton("Retry Preview"))
					(void)m_Preview->RequestRetry(Session.SessionGeneration, DraftContentRevision);
			}
			else if (!Shown) ImGui::TextDisabled("Preparing the fixed-PBR preview…");
		}
		else ImGui::TextDisabled("The material preview renderer is not available.");
		if (!Current->Error.empty()) ImGui::TextWrapped("%s", Current->Error.c_str());
	}

	bool EditorMaterialDocumentEditor::SaveSession(EditorDocumentSession& Session)
	{
		State* const Current = dynamic_cast<State*>(Session.EditorState.get());
		if (!Current || !m_Actions.SaveMaterialFromDetails(Session.Identity.Asset))
		{
			if (Current) Current->Error = "Save failed. The draft and history remain available for retry.";
			return false;
		}
		Current->Error.clear();
		return true;
	}

	bool EditorMaterialDocumentEditor::DiscardSession(EditorDocumentSession& Session)
	{
		State* const Current = dynamic_cast<State*>(Session.EditorState.get());
		if (!Current || !m_Actions.RevertMaterialFromDetails(Session.Identity.Asset))
		{
			if (Current) Current->Error = "Reload failed. The current draft remains available.";
			return false;
		}
		Current->Error.clear();
		return true;
	}

	bool EditorMaterialDocumentEditor::DispatchFocusedCommand(EditorDocumentSession& Session, EditorDocumentCommand Command)
	{
		PulseForge::Project* const Project = m_ProjectProvider ? m_ProjectProvider() : nullptr;
		if (!Project || Project->GetDescription().ID != Session.Identity.Project) return false;
		const auto Changed = m_Drafts.ApplyHistoryStep(*Project, Session.Identity.Asset,
			Command == EditorDocumentCommand::Redo, m_Documents).value_or(false);
		if (!Changed) return false;
		auto* Current = dynamic_cast<State*>(Session.EditorState.get());
		PulseForge::MaterialAssetDesc* Draft = m_Drafts.FindDraft(*Project, Session.Identity.Asset);
		if (Current && Draft && Draft->Graph && Current->GraphSession)
		{
			auto Adapted = ToEditorMaterialGraph(*Draft->Graph);
			if (!Adapted || !m_GraphCanvas->SetEmbeddedGraph(*Current->GraphSession, std::move(*Adapted))) return false;
			Current->AdaptedDraftRevision = m_Drafts.GetContentRevision(*Project, Session.Identity.Asset);
		}
		else if (Current && (!Draft || !Draft->Graph)) Current->GraphSession.reset();
		return true;
	}

	bool EditorMaterialDocumentEditor::UpdateAssetLocation(EditorDocumentSession& Session,
		const std::filesystem::path& Path, std::string_view)
	{
		return Session.Identity.Kind == EditorDocumentKind::Material && !Path.empty();
	}

	std::expected<void, std::string> EditorMaterialDocumentEditor::PrepareClose(const EditorDocumentCloseContext& Context) const
	{
		if (Context.Identity.Kind != EditorDocumentKind::Material || !Context.EditorState)
			return std::unexpected("The material document session is unavailable");
		const auto* Current = dynamic_cast<const State*>(Context.EditorState);
		if (Current && Current->GraphSession && m_GraphCanvas->HasEmbeddedGraphTransaction(*Current->GraphSession))
			return std::unexpected("Finish or cancel the active Material graph gesture before closing this document");
		return {};
	}
}
