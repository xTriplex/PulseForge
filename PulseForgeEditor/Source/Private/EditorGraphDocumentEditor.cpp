#include "Editor/EditorGraphDocumentEditor.h"

#include "Editor/EditorGraphLayout.h"
#include "Editor/EditorGraphModel.h"
#include "Editor/BlueprintGraphCompiler.h"
#include "Assets/AssetOperations.h"
#include "Assets/AssetPathResolver.h"
#include "Assets/AssetTypes.h"
#include "Assets/BlueprintSource.h"
#include "Core/BoundedInput.h"
#include "Core/OwnedTemporaryFile.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_node_editor.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace
{
	using namespace PulseForgeEditor;
	namespace NodeEditor = ax::NodeEditor;
	using Json = nlohmann::json;
	constexpr size_t MaximumGraphFileBytes = EditorGraphMaximumSourceBytes;
	constexpr size_t MaximumCanvasHandles = 32'768;
	constexpr float GraphRerouteWidth = 40.0f;
	constexpr float GraphRerouteHeight = 22.0f;

	double NormalizeNumericEditValue(double Candidate, double Current,
		const std::optional<EditorGraphNumericEditPolicy>& Policy)
	{
		if (!std::isfinite(Candidate)) return Current;
		if (!Policy) return Candidate;
		if (Policy->Minimum) Candidate = (std::max)(Candidate, *Policy->Minimum);
		if (Policy->Maximum) Candidate = (std::min)(Candidate, *Policy->Maximum);
		return Candidate;
	}

	struct GraphDocumentState;
	struct PinAnchorMeasurement
	{
		PulseForge::UUID NodeID;
		PulseForge::UUID PinID;
		EditorGraphCanvasPoint Position;
	};
	struct PendingScreenPinRelease
	{
		bool Valid = false;
		EditorGraphCanvasDocumentContext Context;
		EditorGraphScreenPoint Position;
	};
	struct PendingPinVisibilityPopup
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID NodeID;
		std::string PopupID;
		EditorGraphCanvasRect TriggerScreenBounds;
		bool OpenRequested = true;
	};
	struct PendingReconnectPopup
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID ConnectionID;
		PulseForge::UUID OriginalOutputPin;
		PulseForge::UUID OriginalInputPin;
		std::string PopupID;
		EditorGraphScreenPoint ScreenAnchor;
		bool OpenRequested = true;
	};
	struct PendingPinMove
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID SourcePin;
		EditorGraphPinDirection Direction = EditorGraphPinDirection::Input;
		std::vector<EditorGraphConnection> CapturedConnections;
		uint64_t CapturedGraphRevision = 0;
		EditorGraphScreenPoint PressPosition;
		bool CtrlDrag = false;
		bool Dragging = false;
		bool AwaitingTargetClick = false;
		bool TargetPressActive = false;
		PulseForge::UUID PressedTarget;
		PulseForge::UUID PreviewTarget;
		uint64_t PreviewRevision = 0;
		EditorGraphPinMoveDecision Preview;
		size_t PreviewDecisionEvaluations = 0;
		size_t CommitCount = 0;
		bool RequireCompleteSourceSet = true;
	};
	struct PendingWireRoute
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID SourcePin;
		EditorGraphPinDirection Direction = EditorGraphPinDirection::Output;
		uint64_t GraphRevision = 0;
		EditorGraphScreenPoint PressPosition;
		std::vector<EditorGraphVector3> Knots;
		EditorGraph ValidatedPrefixGraph;
		PulseForge::UUID ValidatedFreePin;
		std::string ValidatedSchemaKey;
		uint32_t ValidatedSchemaVersion = 0;
		uint64_t ValidatedSchemaRevision = 0;
		EditorGraphWireRouteAdmission Admission;
		size_t ValidatedPrefixStates = 0;
		PulseForge::UUID PreviewTarget;
		uint64_t PreviewGraphRevision = 0;
		uint64_t PreviewSchemaRevision = 0;
		std::vector<EditorGraphVector3> PreviewKnots;
		EditorGraphWireRouteDecision PreviewDecision;
	};

	struct PendingWireRouteStart
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID SourcePin;
		uint64_t GraphRevision = 0;
		EditorGraphScreenPoint ScreenPosition;
		bool Pressed = false;
	};


	class CanvasMouseInputMask final
	{
	public:
		CanvasMouseInputMask()
			: m_Context(ImGui::GetCurrentContext())
		{
			if (!m_Context) return;
			for (int Button = 0; Button < 3; ++Button)
			{
				m_Down[Button] = m_Context->IO.MouseDown[Button];
				m_Clicked[Button] = m_Context->IO.MouseClicked[Button];
				m_DoubleClicked[Button] = m_Context->IO.MouseDoubleClicked[Button];
				m_Released[Button] = m_Context->IO.MouseReleased[Button];
				m_ClickCount[Button] = m_Context->IO.MouseClickedCount[Button];
				m_Context->IO.MouseDown[Button] = false;
				m_Context->IO.MouseClicked[Button] = false;
				m_Context->IO.MouseDoubleClicked[Button] = false;
				m_Context->IO.MouseReleased[Button] = false;
				m_Context->IO.MouseClickedCount[Button] = 0;
			}
		}

		~CanvasMouseInputMask() { Restore(); }
		void Restore()
		{
			if (!m_Context) return;
			for (int Button = 0; Button < 3; ++Button)
			{
				m_Context->IO.MouseDown[Button] = m_Down[Button];
				m_Context->IO.MouseClicked[Button] = m_Clicked[Button];
				m_Context->IO.MouseDoubleClicked[Button] = m_DoubleClicked[Button];
				m_Context->IO.MouseReleased[Button] = m_Released[Button];
				m_Context->IO.MouseClickedCount[Button] = m_ClickCount[Button];
			}
			m_Context = nullptr;
		}

	private:
		ImGuiContext* m_Context = nullptr;
		bool m_Down[3]{};
		bool m_Clicked[3]{};
		bool m_DoubleClicked[3]{};
		bool m_Released[3]{};
		ImU16 m_ClickCount[3]{};
	};

	std::string MakePinVisibilityPopupID(const EditorGraphCanvasDocumentContext& Context, PulseForge::UUID NodeID)
	{
		return "PulseForgeGraphPins_" + Context.Document.Project.ToString() + "_" +
			Context.Document.Asset.ToString() + "_" + std::to_string(static_cast<unsigned>(Context.Document.Kind)) +
			"_" + std::to_string(Context.SessionGeneration) + "_" + Context.HostID + "_" +
			Context.GraphID.ToString() + "_" + NodeID.ToString();
	}

	std::string MakeReconnectPopupID(const EditorGraphCanvasDocumentContext& Context,
		PulseForge::UUID ConnectionID)
	{
		return "PulseForgeGraphReconnect_" + Context.Document.Project.ToString() + "_" +
			Context.Document.Asset.ToString() + "_" + std::to_string(static_cast<unsigned>(Context.Document.Kind)) +
			"_" + std::to_string(Context.SessionGeneration) + "_" + Context.HostID + "_" +
			Context.GraphID.ToString() + "_" + ConnectionID.ToString();
	}

	EditorGraphCanvasRect ToScreenRect(const ImVec2& Minimum, const ImVec2& Maximum)
	{
		const ImVec2 ScreenMinimum = NodeEditor::CanvasToScreen(Minimum);
		const ImVec2 ScreenMaximum = NodeEditor::CanvasToScreen(Maximum);
		return { { ScreenMinimum.x, ScreenMinimum.y }, { ScreenMaximum.x, ScreenMaximum.y } };
	}

	EditorGraphCanvasRect CurrentImGuiScreenRect()
	{
		const ImVec2 Minimum = ImGui::GetItemRectMin();
		const ImVec2 Maximum = ImGui::GetItemRectMax();
		return { { Minimum.x, Minimum.y }, { Maximum.x, Maximum.y } };
	}
	struct PendingNodeSearch
	{
		bool Active = false;
		bool OpenRequested = false;
		bool PopupOpen = false;
		bool FocusSearch = false;
		EditorDocumentIdentity Document;
		uint64_t SessionGeneration = 0;
		std::string HostID;
		PulseForge::UUID GraphID;
		std::optional<PulseForge::UUID> SourcePin;
		EditorGraphVector3 Placement;
		bool PlacementIsConnectedPinAnchor = false;
		std::optional<EditorGraphScreenPoint> PopupScreenAnchor;
		uint64_t DiscoveryRevision = 0;
		PulseForge::UUID DiscoveryGraphID;
		std::optional<PulseForge::UUID> DiscoverySourcePin;
		std::string DiscoverySchemaKey;
		uint32_t DiscoverySchemaVersion = 0;
		std::vector<EditorGraphNodeCreationAction> Actions;
		std::array<char, 256> Search{};
		int SelectedResult = 0;
	};
	struct PendingRouteSearchTail
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID FreePin;
		EditorGraphVector3 DropPoint;
	};
	struct PendingRouteSearchNodePlacement
	{
		EditorGraphCanvasDocumentContext Context;
		PulseForge::UUID NodeID;
		PulseForge::UUID ConnectedPinID;
		EditorGraphVector3 PinAnchor;
	};
	bool SaveCanvasSettings(const char* Data, size_t Size, NodeEditor::SaveReasonFlags, void* UserPointer);
	size_t LoadCanvasSettings(char* Data, void* UserPointer);

	struct GraphDocumentState final : EditorDocumentEditorState
	{
		GraphDocumentState(EditorGraph SourceGraph, EditorGraphSchema SourceSchema, std::filesystem::path Path,
			std::string SourceBytes, std::filesystem::path Root, std::filesystem::path CompiledPath = {},
			std::string CompiledBytes = {}, bool CompiledSourceMissing = false)
			: History(std::move(SourceGraph)), Schema(std::move(SourceSchema)), SourcePath(std::move(Path)),
			  SavedBytes(std::move(SourceBytes)), ProjectRoot(std::move(Root)), ProgramPath(std::move(CompiledPath)),
			  SavedProgramBytes(std::move(CompiledBytes)), ProgramSourceMissing(CompiledSourceMissing)
		{
			Canvas = CreateCanvas();
		}

		NodeEditor::EditorContext* CreateCanvas()
		{
			NodeEditor::Config Configuration;
			Configuration.SettingsFile = nullptr;
			Configuration.UserPointer = this;
			Configuration.SaveSettings = SaveCanvasSettings;
			Configuration.LoadSettings = LoadCanvasSettings;
			return NodeEditor::CreateEditor(&Configuration);
		}

		~GraphDocumentState() noexcept override
		{
			if (Canvas) NodeEditor::DestroyEditor(Canvas);
		}

		EditorGraphCommandHistory History;
		EditorGraphSchema Schema;
		uint64_t BlueprintCompileRevision = (std::numeric_limits<uint64_t>::max)();
		size_t BlueprintCompiledEventCount = 0;
		std::optional<BlueprintGraphDiagnostic> BlueprintCompileDiagnostic;
		uint64_t SchemaRevision = 0;
		std::filesystem::path SourcePath;
		std::string SavedBytes;
		std::filesystem::path ProjectRoot;
		std::filesystem::path ProgramPath;
		std::string SavedProgramBytes;
		bool ProgramSourceMissing = false;
		std::string Error;
		std::string CanvasSettings;
		NodeEditor::EditorContext* Canvas = nullptr;
		std::unordered_map<PulseForge::UUID, uintptr_t, PulseForge::UUIDHash> Handles;
		std::unordered_map<uintptr_t, PulseForge::UUID> Identities;
		std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> HiddenPins;
		uint64_t NextHandle = 1;
		bool NeedsCanvasSync = true;
		bool WasFocused = false;
		bool NodeMoveTransaction = false;
		bool SuppressCanvasInputUntilRelease = false;
		PulseForge::UUID LastHoveredPin;
		bool LastPinWidgetHovered = false;
		PendingNodeSearch NodeSearch;
		PendingScreenPinRelease ScreenPinRelease;
		EditorGraphPendingPinRelease PinRelease;
		EditorGraphPropertyEditCoordinator PropertyEdits;
		std::optional<PendingPinVisibilityPopup> PinVisibilityPopup;
		EditorGraphPinVisibilityPopupPresentation PinVisibilityPopupPresentation;
		std::optional<PendingReconnectPopup> ReconnectPopup;
		std::optional<PendingPinMove> PinMove;
		std::optional<PendingWireRoute> WireRoute;
		std::optional<PendingWireRouteStart> WireRouteStart;
		std::optional<PendingRouteSearchTail> RouteSearchTail;
		std::optional<PendingRouteSearchNodePlacement> RouteSearchNodePlacement;
		bool RouteSearchPlacementAwaiting = false;
		bool WireRouteOwnsNativeCreateThroughRelease = false;
		EditorGraphWireRoutePresentation WireRoutePresentation;
		EditorGraphPinMovePresentation PinMovePresentation;
		EditorGraphReconnectPopupPresentation ReconnectPopupPresentation;
		std::vector<PinAnchorMeasurement> LastPinAnchors;
		std::unordered_map<PulseForge::UUID, EditorGraphCanvasPoint, PulseForge::UUIDHash> LastAnchorNodePositions;
		std::unordered_map<PulseForge::UUID, EditorGraphCanvasPoint, PulseForge::UUIDHash> LastAnchorNodeSizes;
		EditorGraphCanvasDocumentContext LastAnchorContext;
		NodeEditor::EditorContext* LastAnchorCanvas = nullptr;
		uint64_t LastAnchorGraphRevision = 0;
		uint64_t PinLayoutRevision = 0;
		uint64_t LastAnchorLayoutRevision = 0;
		PulseForge::UUID StagedPreviewTarget;
		EditorGraphCanvasPoint StagedPreviewTargetAnchor;
		EditorGraphScreenPoint StagedPreviewPointer;
		EditorGraphCanvasDocumentContext StagedPreviewContext;
		uint64_t StagedPreviewRevision = 0;
		std::vector<PulseForge::UUID> PendingSelectionNodeIDs;
		ImGuiKey GraphShortcutLatchedKey = ImGuiKey_None;
		bool CapturePresentation = false;
		std::vector<EditorGraphCanvasNodePresentation> Presentation;
		EditorGraphCanvasRect CanvasScreenBounds;
		EditorGraphCanvasRect AddNodeButtonScreenBounds;
		std::unordered_map<PulseForge::UUID, EditorGraphScreenPoint, PulseForge::UUIDHash> PinScreenPositions;
		bool EmbeddedTimeline = false;
		EditorGraph EmbeddedPublishedGraph;
		std::function<bool(std::span<const EditorGraph>, std::string&)> EmbeddedCommitHistory;
		std::function<bool(bool)> EmbeddedApplyHistoryStep;
		bool LastLinkRequestSaw = false;
		bool LastLinkRequestAllowed = false;
		bool LastLinkRequestAccepted = false;
		std::string LastLinkRequestReason;
	};

	std::string FitGraphPresentationText(std::string_view Text, float MaximumWidth)
	{
		if (ImGui::CalcTextSize(Text.data(), Text.data() + Text.size()).x <= MaximumWidth)
			return std::string(Text);
		constexpr std::string_view Ellipsis = "…";
		std::string Result(Text);
		while (!Result.empty() && ImGui::CalcTextSize((Result + std::string(Ellipsis)).c_str()).x > MaximumWidth)
		{
			size_t Cut = Result.size() - 1;
			while (Cut > 0 && (static_cast<unsigned char>(Result[Cut]) & 0xC0) == 0x80) --Cut;
			Result.resize(Cut);
		}
		Result += Ellipsis;
		return Result;
	}

	EditorGraphCanvasDocumentContext MakeCanvasDocumentContext(const EditorDocumentSession& Session,
		PulseForge::UUID GraphID)
	{
		return { Session.Identity, Session.SessionGeneration, Session.HostID, GraphID };
	}

	EditorGraphCanvasPinMarkerGeometry DrawGraphPinMarker(const EditorGraphPin& Pin, bool Connected,
		std::string_view Tooltip)
	{
		constexpr float MarkerSize = 14.0f;
		const float VerticalInset = std::max((ImGui::GetFrameHeight() - MarkerSize) * 0.5f, 0.0f);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + VerticalInset);
		ImGui::Dummy(ImVec2(MarkerSize, MarkerSize));
		const ImVec2 Minimum = ImGui::GetItemRectMin();
		const ImVec2 Maximum = ImGui::GetItemRectMax();
		const ImVec2 Center((Minimum.x + Maximum.x) * 0.5f, (Minimum.y + Maximum.y) * 0.5f);
		const auto Geometry = GraphCanvasDetail::MakePinMarkerGeometry(
			GraphCanvasDetail::MakeEditorGraphCanvasPoint(Center.x, Center.y), MarkerSize, MarkerSize);
		auto* DrawList = ImGui::GetWindowDrawList();
		const bool IsExecution = Pin.Type == EditorGraphPinType::Execution;
		const ImU32 Color = ImGui::GetColorU32(IsExecution ? ImGuiCol_PlotHistogram : ImGuiCol_Text);
		const float Radius = MarkerSize * 0.32f;
		if (IsExecution)
		{
			const ImVec2 Top(Center.x, Center.y - Radius);
			const ImVec2 Right(Center.x + Radius, Center.y);
			const ImVec2 Bottom(Center.x, Center.y + Radius);
			const ImVec2 Left(Center.x - Radius, Center.y);
			if (Connected)
				DrawList->AddQuadFilled(Top, Right, Bottom, Left, Color);
			else DrawList->AddQuad(Top, Right, Bottom, Left, Color, 2.0f);
		}
		else if (Connected)
			DrawList->AddCircleFilled(Center, Radius, Color, 16);
		else DrawList->AddCircle(Center, Radius, Color, 16, 2.0f);
		if (ImGui::IsItemHovered())
			ImGui::SetTooltip("%.*s", static_cast<int>(Tooltip.size()), Tooltip.data());

		GraphCanvasDetail::ApplyPinMarkerGeometry(Geometry,
			[](EditorGraphCanvasPoint Minimum, EditorGraphCanvasPoint Maximum)
			{
				NodeEditor::PinRect(ImVec2(static_cast<float>(Minimum.X), static_cast<float>(Minimum.Y)),
					ImVec2(static_cast<float>(Maximum.X), static_cast<float>(Maximum.Y)));
			}, [](EditorGraphCanvasPoint Anchor)
			{
				const ImVec2 Position(static_cast<float>(Anchor.X), static_cast<float>(Anchor.Y));
				NodeEditor::PinPivotRect(Position, Position);
			});
		return Geometry;
	}

	void QueueNodeSearch(GraphDocumentState& State, const EditorDocumentSession& Session,
		std::optional<PulseForge::UUID> SourcePin, EditorGraphVector3 Placement,
		bool PlacementIsConnectedPinAnchor = false,
		std::optional<EditorGraphScreenPoint> PopupScreenAnchor = std::nullopt)
	{
		State.NodeSearch = {};
		State.NodeSearch.Active = true;
		State.NodeSearch.OpenRequested = true;
		State.NodeSearch.FocusSearch = true;
		State.NodeSearch.Document = Session.Identity;
		State.NodeSearch.SessionGeneration = Session.SessionGeneration;
		State.NodeSearch.HostID = Session.HostID;
		State.NodeSearch.GraphID = State.History.Graph().ID;
		State.NodeSearch.SourcePin = SourcePin;
		State.NodeSearch.Placement = Placement;
		State.NodeSearch.PlacementIsConnectedPinAnchor = PlacementIsConnectedPinAnchor;
		State.NodeSearch.PopupScreenAnchor = PopupScreenAnchor;
	}

	bool IsNodeSearchSourceAvailable(const GraphDocumentState& State)
	{
		if (!State.NodeSearch.SourcePin) return true;
		for (const auto& Node : State.History.Graph().Nodes)
			if (std::any_of(Node.Pins.begin(), Node.Pins.end(), [&State](const auto& Pin)
				{ return Pin.ID == *State.NodeSearch.SourcePin; })) return true;
		return false;
	}

	bool SaveCanvasSettings(const char* Data, size_t Size, NodeEditor::SaveReasonFlags, void* UserPointer)
	{
		auto* State = static_cast<GraphDocumentState*>(UserPointer);
		if (!State || (!Data && Size != 0)) return false;
		State->CanvasSettings.assign(Data ? Data : "", Size);
		return true;
	}

	size_t LoadCanvasSettings(char* Data, void* UserPointer)
	{
		const auto* State = static_cast<const GraphDocumentState*>(UserPointer);
		if (!State) return 0;
		if (Data && !State->CanvasSettings.empty())
			std::memcpy(Data, State->CanvasSettings.data(), State->CanvasSettings.size());
		return State->CanvasSettings.size();
	}

	void CancelCanvasInteraction(GraphDocumentState& State)
	{
		if (State.Canvas)
		{
			NodeEditor::SetCurrentEditor(State.Canvas);
			NodeEditor::DestroyEditor(State.Canvas);
			State.Canvas = nullptr;
			NodeEditor::SetCurrentEditor(nullptr);
		}
		State.Canvas = State.CreateCanvas();
		State.NeedsCanvasSync = true;
		State.ScreenPinRelease = {};
		State.PinRelease = {};
		State.ReconnectPopup.reset();
		State.PinMove.reset();
		if (State.RouteSearchNodePlacement && State.History.HasOpenTransaction()) State.History.CancelTransaction();
		State.RouteSearchNodePlacement.reset();
		State.RouteSearchPlacementAwaiting = false;
		State.RouteSearchTail.reset();
		if (!State.Canvas) State.Error = "Could not restore the graph canvas after cancelling its interaction";
	}

	GraphDocumentState* GetState(EditorDocumentSession& Session)
	{
		return dynamic_cast<GraphDocumentState*>(Session.EditorState.get());
	}

	const GraphDocumentState* GetState(const EditorDocumentSession& Session)
	{
		return dynamic_cast<const GraphDocumentState*>(Session.EditorState.get());
	}

	void ReconcileDirtyState(GraphDocumentState& State, EditorDocumentManager& Documents,
		EditorDocumentSession& Session, bool ContentChanged = true)
	{
		if (State.EmbeddedTimeline) return;
		if (State.History.IsDirty())
		{
			if (ContentChanged) (void)Documents.MarkEdited(Session.Identity);
		}
		else if (Session.IsDirty())
			(void)Documents.MarkSaved(Session.Identity, Session.Revision);
	}

	bool ApplyHistoryStep(GraphDocumentState& State, EditorDocumentManager& Documents,
		EditorDocumentSession& Session, bool Redo)
	{
		if (State.EmbeddedTimeline && State.EmbeddedApplyHistoryStep)
			return State.EmbeddedApplyHistoryStep(Redo);
		const bool Changed = Redo ? State.History.Redo() : State.History.Undo();
		if (Changed)
		{
			State.NeedsCanvasSync = true;
			ReconcileDirtyState(State, Documents, Session);
		}
		return Changed;
	}

	EditorGraphPropertyEditResult FinishPropertyEdit(GraphDocumentState& State, EditorDocumentManager& Documents,
		EditorDocumentSession& Session)
	{
		auto Result = State.PropertyEdits.Finish(State.History, State.Schema);
		if (!Result.Error.empty()) State.Error = Result.Error;
		if (Result.GraphChanged)
			ReconcileDirtyState(State, Documents, Session);
		return Result;
	}

	const EditorGraphNodeDefinition* FindNodeDefinition(const EditorGraphSchema& Schema, std::string_view Key)
	{
		return FindEditorGraphNodeDefinition(Schema, Key);
	}

	const EditorGraphPinDefinition* FindPinDefinition(const EditorGraphSchema& Schema,
		std::string_view NodeType, std::string_view PinKey)
	{
		const auto* Node = FindNodeDefinition(Schema, NodeType);
		if (!Node) return nullptr;
		const auto It = std::find_if(Node->Pins.begin(), Node->Pins.end(), [PinKey](const auto& Pin)
			{ return Pin.Key == PinKey; });
		return It == Node->Pins.end() ? nullptr : &*It;
	}

	std::string ReadableNodeLabel(const EditorGraphSchema& Schema, std::string_view Key)
	{
		const auto* Definition = FindNodeDefinition(Schema, Key);
		return Definition ? Definition->Label : std::string(Key);
	}

	std::expected<std::string, std::string> ReadFile(const std::filesystem::path& Path)
	{
		std::error_code Error;
		const auto Size = std::filesystem::file_size(Path, Error);
		if (Error) return std::unexpected("Could not inspect graph source: " + Error.message());
		if (Size > MaximumGraphFileBytes) return std::unexpected("Graph source exceeds the supported file size");
		std::ifstream Input(Path, std::ios::binary);
		if (!Input) return std::unexpected("Could not open graph source " + Path.string());
		auto Text = PulseForge::Detail::ReadBoundedInput(Input, MaximumGraphFileBytes);
		if (!Text)
			return std::unexpected("Could not read the complete graph source");
		if (Text->size() != Size)
			return std::unexpected("Graph source changed during read; expected " + std::to_string(Size) +
				" bytes but read " + std::to_string(Text->size()));
		std::error_code ChangedError;
		const auto FinalSize = std::filesystem::file_size(Path, ChangedError);
		if (ChangedError || FinalSize != Size) return std::unexpected("Graph source changed during read");
		return std::move(*Text);
	}

	std::expected<void, std::string> PublishGraphSource(const std::filesystem::path& Destination,
		std::string_view ExpectedSource, std::string_view NewSource, bool CreateOnly)
	{
		std::error_code Error;
		std::filesystem::create_directories(Destination.parent_path(), Error);
		if (Error) return std::unexpected("Could not create graph source directory: " + Error.message());
		if (CreateOnly && std::filesystem::exists(Destination, Error))
			return std::unexpected("A graph fixture already exists at the destination");
		if (Error) return std::unexpected("Could not inspect graph destination: " + Error.message());
		if (!CreateOnly)
		{
			auto Current = ReadFile(Destination);
			if (!Current) return std::unexpected(Current.error());
			if (*Current != ExpectedSource)
				return std::unexpected("Graph source changed outside this document; reload before saving");
		}
		auto Temporary = PulseForge::OwnedTemporaryFile::CreateInDirectory(Destination.parent_path(), ".pf-graph-save-");
		if (!Temporary) return std::unexpected(Temporary.error());
		if (auto Written = Temporary->WriteAndFlush(NewSource); !Written) return std::unexpected(Written.error());
		if (!CreateOnly)
		{
			auto Current = ReadFile(Destination);
			if (!Current || *Current != ExpectedSource)
			{
				return std::unexpected(Current ? "Graph source changed during save; the draft remains dirty" : Current.error());
			}
		}
		const auto Mode = CreateOnly ? PulseForge::TemporaryFilePublishMode::CreateOnly :
			PulseForge::TemporaryFilePublishMode::ReplaceExisting;
		if (auto Published = Temporary->Publish(Destination, Mode); !Published)
			return std::unexpected("Could not publish graph source: " + Published.error());
		return {};
	}

	std::expected<EditorGraphSchema, std::string> ReadSchema(
		std::string_view Source, const EditorGraphSchemaRegistry& Registry)
	{
		try
		{
			const Json Document = Json::parse(Source);
			if (!Document.is_object() || !Document.contains("schema") || !Document["schema"].is_string() ||
				!Document.contains("schemaVersion"))
				return std::unexpected("Graph source has no valid schema identifier or version");
			const std::string Key = Document["schema"].get<std::string>();
			uint64_t Version = 0;
			if (Document["schemaVersion"].is_number_unsigned()) Version = Document["schemaVersion"].get<uint64_t>();
			else if (Document["schemaVersion"].is_number_integer())
			{
				const int64_t Signed = Document["schemaVersion"].get<int64_t>();
				if (Signed < 0) return std::unexpected("Graph schema version cannot be negative");
				Version = static_cast<uint64_t>(Signed);
			}
			else return std::unexpected("Graph schema version must be an integer");
			if (Version > std::numeric_limits<uint32_t>::max())
				return std::unexpected("Graph schema version is outside the supported integer range");
			return Registry.Resolve(Key, static_cast<uint32_t>(Version));
		}
		catch (const Json::exception& Error)
		{
			return std::unexpected(std::string("Graph source is malformed: ") + Error.what());
		}
	}

	EditorGraphValue ReadPinValue(const EditorGraphPin& Pin)
	{
		return Pin.DefaultValue;
	}

	const char* PinTypeLabel(EditorGraphPinType Type)
	{
		switch (Type)
		{
		case EditorGraphPinType::Float: return "float";
		case EditorGraphPinType::Vector3: return "vec3";
		case EditorGraphPinType::Boolean: return "bool";
		case EditorGraphPinType::String: return "string";
		case EditorGraphPinType::Execution: return "execution";
		case EditorGraphPinType::Color: return "color";
		case EditorGraphPinType::UV: return "UV";
		}
		return "unknown";
	}
}

namespace PulseForgeEditor
{
	EditorGraphDocumentEditor::EditorGraphDocumentEditor(EditorDocumentManager& Documents,
		EditorDocumentEditorRegistry& Editors, std::function<void()> PresentationChanged,
		std::function<void(const PulseForge::AssetID&)> BlueprintProgramPublished)
		: m_Documents(Documents), m_Editors(Editors), m_PresentationChanged(std::move(PresentationChanged)),
		  m_BlueprintProgramPublished(std::move(BlueprintProgramPublished))
	{
	}

	std::filesystem::path EditorGraphDocumentEditor::GetFixturePath(const PulseForge::UUID& GraphID)
	{
		return std::filesystem::path(".pulseforge") / "graphs" / (GraphID.ToString() + ".pfg");
	}

	std::filesystem::path EditorGraphDocumentEditor::GetBlueprintGraphPath(const PulseForge::AssetID& Asset)
	{
		return PulseForge::GetBlueprintGraphSourceRelativePath(Asset);
	}

	std::expected<EditorGraphFixtureLocation, std::string> EditorGraphDocumentEditor::CreateBlueprintAsset(
		PulseForge::AssetRegistry& Registry, const std::filesystem::path& ProjectRoot,
		const std::filesystem::path& ProjectRelativePath) const
	{
		if (ProjectRoot.empty()) return std::unexpected("Open a project before creating a Blueprint asset");
		if (!PulseForge::HasAssetTypeExtension(ProjectRelativePath, PulseForge::AssetFileType::Blueprint))
			return std::unexpected("Blueprint assets must use the .pfblueprint extension");

		PulseForge::BlueprintProgramSource InitialProgram;
		InitialProgram.Instructions.push_back({ PulseForge::BlueprintOpcode::Return, 0, 0, {} });
		const std::array<PulseForge::BlueprintEventProgramSource, 1> InitialEvents{{
			{ PulseForge::BlueprintEventKind::OnCreate, std::move(InitialProgram) } }};
		auto InitialBytes = PulseForge::SerializeBlueprintAsset(InitialEvents);
		if (!InitialBytes) return std::unexpected("Could not initialize the Blueprint runtime program: " + InitialBytes.error().Message);
		const auto InitialCharacters = std::span<const char>(
			reinterpret_cast<const char*>(InitialBytes->data()), InitialBytes->size());
		auto Created = PulseForge::AssetOperations::CreateAssetFromBytes(Registry, ProjectRoot,
			std::as_bytes(InitialCharacters), ProjectRelativePath);
		std::optional<PulseForge::AssetRecord> CreatedRecord;
		if (Created) CreatedRecord = *Created;
		else if (Created.error().CommittedAsset) CreatedRecord = Created.error().CommittedAsset;
		else return std::unexpected("Could not create Blueprint asset: " + Created.error().Message);

		const EditorGraphSchema Schema = MakeBlueprintAuthoringSchema();
		auto Graph = CreateEditorGraph(Schema, CreatedRecord->ID);
		if (!Graph)
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not initialize the Blueprint graph: " + Graph.error());
		}
		EditorGraphCommandHistory History(std::move(*Graph));
		const auto Add = [&History, &Schema](std::string_view Type, double X)
			{ return AddEditorGraphNode(History, Schema, Type, X, 100.0); };
		if (!Add("blueprint.event.on_create", 80.0) || !Add("blueprint.action.write_scalar", 600.0) ||
			!Add("blueprint.value.constant_float", 220.0) || !Add("blueprint.value.constant_float", 220.0) ||
			!Add("blueprint.math.add", 400.0))
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not initialize the Blueprint event graph nodes");
		}
		std::string DefaultsError;
		if (!History.Execute(Schema, [](EditorGraph& Candidate) -> std::expected<void, std::string>
			{
				const auto SetDefault = [](EditorGraphNode& Node, std::string_view Key, EditorGraphValue Value)
				{
					const auto Pin = std::find_if(Node.Pins.begin(), Node.Pins.end(),
						[Key](const EditorGraphPin& CandidatePin) { return CandidatePin.Key == Key; });
					if (Pin == Node.Pins.end()) return false;
					Pin->DefaultValue = std::move(Value);
					return true;
				};
				auto FindNode = [&Candidate](std::string_view Type, size_t Index = 0) -> EditorGraphNode*
				{
					for (EditorGraphNode& Node : Candidate.Nodes)
						if (Node.TypeKey == Type && Index-- == 0) return &Node;
					return nullptr;
				};
				EditorGraphNode* Event = FindNode("blueprint.event.on_create");
				EditorGraphNode* Write = FindNode("blueprint.action.write_scalar");
				EditorGraphNode* A = FindNode("blueprint.value.constant_float");
				EditorGraphNode* B = FindNode("blueprint.value.constant_float", 1);
				if (!Event || !Write || !A || !B || !SetDefault(*Write, "property", std::string("health")) ||
					!SetDefault(*A, "value", 3.0) ||
					!SetDefault(*B, "value", 7.0))
					return std::unexpected("Could not set Blueprint graph defaults");
				return {};
			}, DefaultsError))
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not initialize Blueprint graph defaults: " + DefaultsError);
		}
		const auto FindNode = [&History](std::string_view Type, size_t Index = 0) -> const EditorGraphNode*
		{
			for (const EditorGraphNode& Node : History.Graph().Nodes)
				if (Node.TypeKey == Type && Index-- == 0) return &Node;
			return nullptr;
		};
		const auto FindPin = [](const EditorGraphNode& Node, std::string_view Key) -> const EditorGraphPin*
		{
			const auto Found = std::find_if(Node.Pins.begin(), Node.Pins.end(),
				[Key](const EditorGraphPin& Pin) { return Pin.Key == Key; });
			return Found == Node.Pins.end() ? nullptr : &*Found;
		};
		const EditorGraphNode* Event = FindNode("blueprint.event.on_create");
		const EditorGraphNode* Write = FindNode("blueprint.action.write_scalar");
		const EditorGraphNode* A = FindNode("blueprint.value.constant_float");
		const EditorGraphNode* B = FindNode("blueprint.value.constant_float", 1);
		const EditorGraphNode* AddNode = FindNode("blueprint.math.add");
		if (!Event || !Write || !A || !B || !AddNode)
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("The initialized Blueprint graph is incomplete");
		}
		const auto Link = [&](const EditorGraphNode& Source, std::string_view SourceKey,
			const EditorGraphNode& Target, std::string_view TargetKey)
		{
			const auto* Output = FindPin(Source, SourceKey);
			const auto* Input = FindPin(Target, TargetKey);
			return Output && Input && ConnectEditorGraphPins(History, Schema, Output->ID, Input->ID).has_value();
		};
		if (!Link(*Event, "exec", *Write, "exec-in") || !Link(*A, "value", *AddNode, "a") ||
			!Link(*B, "value", *AddNode, "b") || !Link(*AddNode, "value", *Write, "value"))
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not connect the Blueprint graph source");
		}
		auto GraphBytes = SerializeEditorGraph(History.Graph(), Schema);
		if (!GraphBytes)
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not serialize Blueprint graph source: " + GraphBytes.error());
		}
		auto Compiled = CompileBlueprintGraph(History.Graph(), Schema);
		if (!Compiled)
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not compile the initial Blueprint graph: " + Compiled.error().Message);
		}
		std::vector<PulseForge::BlueprintEventProgramSource> EventSources;
		EventSources.reserve(Compiled->GetEvents().size());
		for (const PulseForge::BlueprintVerifiedEventProgram& Event : Compiled->GetEvents())
			EventSources.push_back({ Event.Event, Event.Program.GetSource() });
		const auto GraphSourceBytes = std::as_bytes(std::span(GraphBytes->data(), GraphBytes->size()));
		auto ProgramBytes = PulseForge::SerializeBlueprintAsset(
			EventSources, PulseForge::ComputeBlueprintSourceRevision(GraphSourceBytes));
		if (!ProgramBytes)
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not serialize the initial Blueprint program: " + ProgramBytes.error().Message);
		}
		const std::string InitialProgramSource(reinterpret_cast<const char*>(InitialBytes->data()), InitialBytes->size());
		const std::string CompiledProgramSource(reinterpret_cast<const char*>(ProgramBytes->data()), ProgramBytes->size());
		const auto ProgramPath = ProjectRoot / CreatedRecord->ProjectRelativePath;
		const auto GraphRelativePath = GetBlueprintGraphPath(CreatedRecord->ID);
		auto Published = PublishGraphSource(ProjectRoot / GraphRelativePath, {}, *GraphBytes, true);
		if (!Published)
		{
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not publish Blueprint graph source: " + Published.error());
		}
		auto ProgramPublished = PublishGraphSource(ProgramPath, InitialProgramSource, CompiledProgramSource, false);
		if (!ProgramPublished)
		{
			std::error_code Ignored;
			std::filesystem::remove(ProjectRoot / GraphRelativePath, Ignored);
			(void)PulseForge::AssetOperations::Delete(Registry, ProjectRoot, CreatedRecord->ID);
			return std::unexpected("Could not publish the initial Blueprint program: " + ProgramPublished.error());
		}
		if (m_BlueprintProgramPublished) m_BlueprintProgramPublished(CreatedRecord->ID);
		return EditorGraphFixtureLocation{ CreatedRecord->ID, CreatedRecord->ProjectRelativePath,
			"Blueprint — " + CreatedRecord->ProjectRelativePath.stem().string() };
	}

	std::expected<EditorGraphFixtureLocation, std::string> EditorGraphDocumentEditor::CreateFixture(
		const std::filesystem::path& ProjectRoot, EditorGraphFixtureKind Kind) const
	{
		if (ProjectRoot.empty()) return std::unexpected("Open a project before creating a graph authoring fixture");
		const EditorGraphSchema Schema = Kind == EditorGraphFixtureKind::MaterialExpression
			? MakeMaterialExpressionFixtureSchema() : Kind == EditorGraphFixtureKind::BlueprintEvent
				? MakeBlueprintAuthoringSchema() : MakeGameplayEventFixtureSchema();
		auto GraphID = PulseForge::UUID::Generate();
		if (!GraphID) return std::unexpected(GraphID.error().Message);
		auto Graph = CreateEditorGraph(Schema, *GraphID);
		if (!Graph) return std::unexpected(Graph.error());
		EditorGraphCommandHistory History(std::move(*Graph));
		const auto Add = [&History, &Schema](std::string_view Type, double X)
			{ return AddEditorGraphNode(History, Schema, Type, X, 100.0); };
		if (Kind == EditorGraphFixtureKind::MaterialExpression)
		{
			if (!Add("material.color", 100.0) || !Add("material.output", 420.0))
				return std::unexpected("Could not build the material-expression fixture");
			const auto& Color = History.Graph().Nodes[0];
			const auto& Output = History.Graph().Nodes[1];
			const auto* SourcePin = std::find_if(Color.Pins.begin(), Color.Pins.end(), [](const auto& Pin) { return Pin.Key == "color"; }).operator->();
			const auto* TargetPin = std::find_if(Output.Pins.begin(), Output.Pins.end(), [](const auto& Pin) { return Pin.Key == "surface"; }).operator->();
			if (!ConnectEditorGraphPins(History, Schema, SourcePin->ID, TargetPin->ID))
				return std::unexpected("Could not connect the material-expression fixture");
		}
		else if (Kind == EditorGraphFixtureKind::GameplayEvent)
		{
			if (!Add("gameplay.event.begin", 80.0) || !Add("gameplay.flow.branch", 320.0) || !Add("gameplay.action.log", 600.0))
				return std::unexpected("Could not build the gameplay-event fixture");
			const auto& Event = History.Graph().Nodes[0];
			const auto& Branch = History.Graph().Nodes[1];
			const auto& Action = History.Graph().Nodes[2];
			const auto* EventPin = std::find_if(Event.Pins.begin(), Event.Pins.end(), [](const auto& Pin) { return Pin.Key == "event"; }).operator->();
			const auto* BranchInput = std::find_if(Branch.Pins.begin(), Branch.Pins.end(), [](const auto& Pin) { return Pin.Key == "exec-in"; }).operator->();
			const auto* BranchOutput = std::find_if(Branch.Pins.begin(), Branch.Pins.end(), [](const auto& Pin) { return Pin.Key == "true"; }).operator->();
			const auto* ActionInput = std::find_if(Action.Pins.begin(), Action.Pins.end(), [](const auto& Pin) { return Pin.Key == "exec-in"; }).operator->();
			if (!ConnectEditorGraphPins(History, Schema, EventPin->ID, BranchInput->ID) ||
				!ConnectEditorGraphPins(History, Schema, BranchOutput->ID, ActionInput->ID))
				return std::unexpected("Could not connect the gameplay-event fixture");
		}
		else
		{
			if (!Add("blueprint.event.action_pressed", 80.0) || !Add("blueprint.action.write_scalar", 600.0) ||
				!Add("blueprint.value.constant_float", 220.0) || !Add("blueprint.value.constant_float", 220.0) ||
				!Add("blueprint.math.add", 400.0))
				return std::unexpected("Could not build the Blueprint event graph fixture");
			std::string DefaultsError;
			const bool DefaultsSet = History.Execute(Schema, [](EditorGraph& Graph) -> std::expected<void, std::string>
			{
				const auto SetDefault = [](EditorGraphNode& Node, std::string_view Key, EditorGraphValue Value)
				{
					const auto Pin = std::find_if(Node.Pins.begin(), Node.Pins.end(),
						[Key](const EditorGraphPin& Candidate) { return Candidate.Key == Key; });
					if (Pin == Node.Pins.end()) return false;
					Pin->DefaultValue = std::move(Value);
					return true;
				};
				auto FindNode = [&Graph](std::string_view Type, size_t Index = 0) -> EditorGraphNode*
				{
					for (EditorGraphNode& Node : Graph.Nodes)
						if (Node.TypeKey == Type && Index-- == 0) return &Node;
					return nullptr;
				};
				EditorGraphNode* Event = FindNode("blueprint.event.action_pressed");
				EditorGraphNode* Write = FindNode("blueprint.action.write_scalar");
				EditorGraphNode* ConstantA = FindNode("blueprint.value.constant_float");
				EditorGraphNode* ConstantB = FindNode("blueprint.value.constant_float", 1);
				if (!Event || !Write || !ConstantA || !ConstantB ||
					!SetDefault(*Event, "action", std::string("Confirm")) ||
					!SetDefault(*Write, "property", std::string("health")) ||
					!SetDefault(*ConstantA, "value", 3.0) || !SetDefault(*ConstantB, "value", 7.0))
					return std::unexpected("Could not initialize Blueprint fixture defaults");
				return {};
			}, DefaultsError);
			if (!DefaultsSet) return std::unexpected(DefaultsError);
			const auto FindNode = [&History](std::string_view Type, size_t Index = 0) -> const EditorGraphNode*
			{
				for (const EditorGraphNode& Node : History.Graph().Nodes)
					if (Node.TypeKey == Type && Index-- == 0) return &Node;
				return nullptr;
			};
			const auto FindPin = [](const EditorGraphNode& Node, std::string_view Key) -> const EditorGraphPin*
			{
				const auto Found = std::find_if(Node.Pins.begin(), Node.Pins.end(),
					[Key](const EditorGraphPin& Pin) { return Pin.Key == Key; });
				return Found == Node.Pins.end() ? nullptr : &*Found;
			};
			const EditorGraphNode* Event = FindNode("blueprint.event.action_pressed");
			const EditorGraphNode* Write = FindNode("blueprint.action.write_scalar");
			const EditorGraphNode* ConstantA = FindNode("blueprint.value.constant_float");
			const EditorGraphNode* ConstantB = FindNode("blueprint.value.constant_float", 1);
			const EditorGraphNode* Add = FindNode("blueprint.math.add");
			if (!Event || !Write || !ConstantA || !ConstantB || !Add)
				return std::unexpected("The Blueprint event graph fixture is incomplete");
			const EditorGraphPin* EventExec = FindPin(*Event, "exec");
			const EditorGraphPin* WriteExec = FindPin(*Write, "exec-in");
			const EditorGraphPin* AValue = FindPin(*ConstantA, "value");
			const EditorGraphPin* BValue = FindPin(*ConstantB, "value");
			const EditorGraphPin* AddA = FindPin(*Add, "a");
			const EditorGraphPin* AddB = FindPin(*Add, "b");
			const EditorGraphPin* AddValue = FindPin(*Add, "value");
			const EditorGraphPin* WriteValue = FindPin(*Write, "value");
			if (!EventExec || !WriteExec || !AValue || !BValue || !AddA || !AddB || !AddValue || !WriteValue ||
				!ConnectEditorGraphPins(History, Schema, EventExec->ID, WriteExec->ID) ||
				!ConnectEditorGraphPins(History, Schema, AValue->ID, AddA->ID) ||
				!ConnectEditorGraphPins(History, Schema, BValue->ID, AddB->ID) ||
				!ConnectEditorGraphPins(History, Schema, AddValue->ID, WriteValue->ID))
				return std::unexpected("Could not connect the Blueprint event graph fixture");
		}
		const auto Serialized = SerializeEditorGraph(History.Graph(), Schema);
		if (!Serialized) return std::unexpected(Serialized.error());
		const auto RelativePath = GetFixturePath(*GraphID);
		const auto FullPath = ProjectRoot / RelativePath;
		if (auto Written = PublishGraphSource(FullPath, {}, *Serialized, true); !Written)
			return std::unexpected(Written.error());
		const std::string Display = Kind == EditorGraphFixtureKind::MaterialExpression
			? "Material Expression Fixture — authoring only" : Kind == EditorGraphFixtureKind::BlueprintEvent
				? "Blueprint Event Graph — authoring preview" : "Gameplay Event Fixture — authoring only";
		return EditorGraphFixtureLocation{ *GraphID, RelativePath, Display };
	}

	std::expected<void, std::string> EditorGraphDocumentEditor::Register()
	{
		if (m_Registered) return std::unexpected("The graph document editor is already registered");
		if (!m_SchemaRegistry.Contains("pulseforge.material-expression-fixture"))
			if (auto Added = m_SchemaRegistry.Register(MakeMaterialExpressionFixtureSchema()); !Added) return Added;
		if (!m_SchemaRegistry.Contains("pulseforge.gameplay-event-fixture"))
			if (auto Added = m_SchemaRegistry.Register(MakeGameplayEventFixtureSchema()); !Added) return Added;
		if (!m_SchemaRegistry.Contains("pulseforge.blueprint"))
			if (auto Added = m_SchemaRegistry.Register(MakeBlueprintAuthoringSchema()); !Added) return Added;
		EditorDocumentEditorAdapter Adapter;
		Adapter.Kind = EditorDocumentKind::Graph;
		Adapter.IsEligible = [this](const auto& Context) { return IsEligible(Context); };
		Adapter.LoadSession = [this](const auto& Context) { return LoadSession(Context); };
		Adapter.DrawWorkspace = [this](auto& Session) { DrawWorkspace(Session); };
		Adapter.Save = [this](auto& Session, uint64_t Revision) { return SaveSession(Session, Revision); };
		Adapter.Discard = [this](auto& Session) { return DiscardSession(Session); };
		Adapter.FocusedCommand = [this](auto& Session, auto Command) { return HandleFocusedCommand(Session, Command); };
		Adapter.AssetLocationChanged = [this](auto& Session, const auto& Path, auto Name)
			{ return UpdateAssetLocation(Session, Path, Name); };
		Adapter.PrepareClose = [this](const auto& Context) { return PrepareClose(Context); };
		auto Registered = m_Editors.Register(std::move(Adapter));
		if (!Registered) return std::unexpected(Registered.error());
		m_Registered = true;
		return {};
	}

	std::expected<void, std::string> EditorGraphDocumentEditor::RegisterSchema(EditorGraphSchema Schema)
	{
		if (m_Registered) return std::unexpected("Graph schemas must be registered before the graph document editor");
		return m_SchemaRegistry.Register(std::move(Schema));
	}

	bool EditorGraphDocumentEditor::IsEligible(const EditorDocumentEditorContext& Context) const
	{
		if (!m_Registered || Context.Identity.Kind != EditorDocumentKind::Graph || Context.Identity.Asset.IsNil() ||
			Context.Identity.Project.IsNil() || Context.ProjectRoot.empty())
			return false;
		if (Context.ProjectRelativePath == GetFixturePath(Context.Identity.Asset)) return true;
		if (!Context.Registry) return false;
		const auto Asset = Context.Registry->Find(Context.Identity.Asset);
		std::error_code Error;
		const bool HasAuthoredGraph = Asset && std::filesystem::is_regular_file(
			Context.ProjectRoot / GetBlueprintGraphPath(Asset->ID), Error) && !Error;
		return Asset && Asset->ProjectRelativePath == Context.ProjectRelativePath &&
			PulseForge::HasAssetTypeExtension(Asset->ProjectRelativePath, PulseForge::AssetFileType::Blueprint) &&
			HasAuthoredGraph;
	}

	std::expected<std::unique_ptr<EditorDocumentEditorState>, std::string> EditorGraphDocumentEditor::LoadSession(
		const EditorDocumentEditorContext& Context) const
	{
		if (!IsEligible(Context)) return std::unexpected("The graph document does not identify a supported project fixture");
		std::filesystem::path SourcePath = Context.ProjectRoot / Context.ProjectRelativePath;
		std::filesystem::path ProgramPath;
		std::string ProgramBytes;
		std::string RecoveryMessage;
		bool ProgramSourceMissing = false;
		std::optional<std::string> VerifiedGraphSourceBytes;
		if (Context.Registry)
		{
			const auto Asset = Context.Registry->Find(Context.Identity.Asset);
			if (Asset && PulseForge::HasAssetTypeExtension(Asset->ProjectRelativePath, PulseForge::AssetFileType::Blueprint))
			{
				auto BlueprintSource = PulseForge::ReadBlueprintSource(
					Context.ProjectRoot, Asset->ProjectRelativePath, Asset->ID);
				if (!BlueprintSource)
					return std::unexpected("Could not verify Blueprint asset source: " + BlueprintSource.error());
				ProgramPath = BlueprintSource->ProgramPath;
				SourcePath = BlueprintSource->GraphSourcePath;
				VerifiedGraphSourceBytes.emplace(std::move(BlueprintSource->GraphSourceBytes));
				ProgramSourceMissing = BlueprintSource->Status == PulseForge::BlueprintSourceVerificationStatus::MissingProgram;
				if (ProgramSourceMissing)
				{
					RecoveryMessage = "The compiled Blueprint program is missing; the saved graph is available for repair by saving.";
				}
				else
				{
					ProgramBytes = std::move(BlueprintSource->ProgramBytes);
					if (BlueprintSource->Status == PulseForge::BlueprintSourceVerificationStatus::InvalidProgram)
					RecoveryMessage = "The compiled Blueprint program is invalid; the saved graph will be recovered: " +
						BlueprintSource->Message;
					else if (BlueprintSource->Status == PulseForge::BlueprintSourceVerificationStatus::MissingGraphSource)
						return std::unexpected(BlueprintSource->Message);
				}
			}
		}
		auto Source = VerifiedGraphSourceBytes
			? std::expected<std::string, std::string>(std::move(*VerifiedGraphSourceBytes))
			: ReadFile(SourcePath);
		if (!Source) return std::unexpected(Source.error());
		auto Schema = ReadSchema(*Source, m_SchemaRegistry);
		if (!Schema) return std::unexpected(Schema.error());
		auto Graph = DeserializeEditorGraph(*Source, *Schema);
		if (!Graph) return std::unexpected(Graph.error());
		if (Graph->ID != Context.Identity.Asset) return std::unexpected("Graph source identity does not match the document identity");
		if (!ProgramPath.empty() && !ProgramSourceMissing)
		{
			const auto CurrentProgram = PulseForge::DeserializeBlueprintAsset(std::as_bytes(
				std::span<const char>(ProgramBytes.data(), ProgramBytes.size())));
			const auto SourceBytes = std::as_bytes(std::span<const char>(Source->data(), Source->size()));
			const uint64_t SourceRevision = PulseForge::ComputeBlueprintSourceRevision(SourceBytes);
			if (!CurrentProgram)
				RecoveryMessage = "The compiled Blueprint program is invalid; save the graph to rebuild it: " +
					CurrentProgram.error().Message;
			else if (CurrentProgram->GetSourceRevision() != SourceRevision)
			{
				const auto Compiled = CompileBlueprintGraph(*Graph, *Schema);
				if (!Compiled)
					RecoveryMessage = "The compiled Blueprint did not match the saved graph and recovery compilation failed: " +
						Compiled.error().Message;
				else
				{
					std::vector<PulseForge::BlueprintEventProgramSource> Events;
					Events.reserve(Compiled->GetEvents().size());
					for (const PulseForge::BlueprintVerifiedEventProgram& Event : Compiled->GetEvents())
						Events.push_back({ Event.Event, Event.Program.GetSource() });
					const auto RecoveredProgram = PulseForge::SerializeBlueprintAsset(Events, SourceRevision);
					if (!RecoveredProgram)
						RecoveryMessage = "Could not rebuild the compiled Blueprint for its saved graph: " +
							RecoveredProgram.error().Message;
					else
					{
						std::string RecoveredBytes(reinterpret_cast<const char*>(RecoveredProgram->data()), RecoveredProgram->size());
						auto Published = PublishGraphSource(ProgramPath, ProgramBytes, RecoveredBytes, false);
						if (!Published)
							RecoveryMessage = "The saved Blueprint graph was recovered, but its compiled program could not be republished: " +
								Published.error();
						else
						{
							ProgramBytes = std::move(RecoveredBytes);
							if (m_BlueprintProgramPublished) m_BlueprintProgramPublished(Context.Identity.Asset);
						}
					}
				}
			}
		}
		auto State = std::make_unique<GraphDocumentState>(std::move(*Graph), std::move(*Schema), SourcePath,
			std::move(*Source), Context.ProjectRoot, std::move(ProgramPath), std::move(ProgramBytes), ProgramSourceMissing);
		State->Error = std::move(RecoveryMessage);
		if (!State->Canvas) return std::unexpected("Could not create an isolated graph canvas context");
		return std::unique_ptr<EditorDocumentEditorState>(std::move(State));
	}

	bool EditorGraphDocumentEditor::Open(EditorDocumentSession& Session, const EditorDocumentEditorContext& Context) const
	{
		return m_Registered && Session.Identity.Kind == EditorDocumentKind::Graph && m_Editors.Load(Session, Context);
	}

	bool EditorGraphDocumentEditor::Save(EditorDocumentSession& Session) const
	{
		return m_Registered && Session.Identity.Kind == EditorDocumentKind::Graph && m_Editors.Save(Session);
	}

	bool EditorGraphDocumentEditor::RequestNodeSelection(EditorDocumentSession& Session, PulseForge::UUID NodeID) const
	{
		auto* State = GetState(Session);
		if (!m_Registered || Session.Identity.Kind != EditorDocumentKind::Graph || !State || NodeID.IsNil() ||
			std::none_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[NodeID](const EditorGraphNode& Node) { return Node.ID == NodeID; })) return false;
		State->PendingSelectionNodeIDs = { NodeID };
		return true;
	}

	std::unique_ptr<EditorDocumentSession> EditorGraphDocumentEditor::CreateEmbeddedSession(
		EditorDocumentIdentity Identity, std::filesystem::path ProjectRelativePath, std::string DisplayName,
		std::string HostID, uint64_t SessionGeneration, EditorGraph Graph, EditorGraphSchema Schema) const
	{
		if (Identity.Asset.IsNil() || Identity.Project.IsNil() || Schema.Key.empty()) return {};
		auto Session = std::make_unique<EditorDocumentSession>();
		Session->Identity = Identity;
		Session->ProjectRelativePath = std::move(ProjectRelativePath);
		Session->DisplayName = std::move(DisplayName);
		Session->HostID = std::move(HostID);
		Session->SessionGeneration = SessionGeneration;
		auto State = std::make_unique<GraphDocumentState>(std::move(Graph), std::move(Schema),
			Session->ProjectRelativePath, std::string{}, std::filesystem::path{});
		State->EmbeddedTimeline = true;
		State->EmbeddedPublishedGraph = State->History.Graph();
		if (!State->Canvas) return {};
		Session->EditorState = std::move(State);
		return Session;
	}

	void EditorGraphDocumentEditor::DrawEmbeddedWorkspace(EditorDocumentSession& Session,
		std::function<bool(std::span<const EditorGraph>, std::string&)> CommitHistory,
		std::function<bool(bool)> ApplyHistoryStep)
	{
		auto* State = GetState(Session);
		if (!State || !State->EmbeddedTimeline) return;
		State->EmbeddedCommitHistory = std::move(CommitHistory);
		State->EmbeddedApplyHistoryStep = std::move(ApplyHistoryStep);
		DrawWorkspace(Session);
		State->EmbeddedCommitHistory = {};
		State->EmbeddedApplyHistoryStep = {};
	}

	bool EditorGraphDocumentEditor::SetEmbeddedGraph(EditorDocumentSession& Session, EditorGraph Graph)
	{
		auto* State = GetState(Session);
		if (!State || !State->EmbeddedTimeline) return false;
		if (State->History.Graph() == Graph) return true;
		CancelCanvasInteraction(*State);
		State->History.Reset(std::move(Graph));
		State->EmbeddedPublishedGraph = State->History.Graph();
		State->NeedsCanvasSync = true;
		State->LastHoveredPin = {};
		State->LastPinAnchors.clear();
		State->Error.clear();
		return true;
	}

	EditorGraph EditorGraphDocumentEditor::GetEmbeddedGraph(const EditorDocumentSession& Session) const
	{
		const auto* State = GetState(Session);
		return State && State->EmbeddedTimeline ? State->History.Graph() : EditorGraph{};
	}

	std::string EditorGraphDocumentEditor::GetEmbeddedErrorForTesting(const EditorDocumentSession& Session) const
	{
		const auto* State = GetState(Session);
		return State && State->EmbeddedTimeline ? State->Error : std::string{};
	}

	std::string EditorGraphDocumentEditor::GetEmbeddedLinkProbeForTesting(const EditorDocumentSession& Session) const
	{
		const auto* State = GetState(Session);
		if (!State || !State->EmbeddedTimeline) return {};
		return std::string(State->LastLinkRequestSaw ? "saw" : "no-request") + "," +
			(State->LastLinkRequestAllowed ? "allowed" : "rejected") + "," +
			(State->LastLinkRequestAccepted ? "accepted" : "not-accepted") + "," + State->LastLinkRequestReason;
	}

	PulseForge::UUID EditorGraphDocumentEditor::GetEmbeddedHoveredPinForTesting(EditorDocumentSession& Session)
	{
		auto* State = GetState(Session);
		return State && State->EmbeddedTimeline ? State->LastHoveredPin : PulseForge::UUID{};
	}

	bool EditorGraphDocumentEditor::HasEmbeddedGraphTransaction(const EditorDocumentSession& Session) const
	{
		const auto* State = GetState(Session);
		return State && State->EmbeddedTimeline && State->History.HasOpenTransaction();
	}

	void EditorGraphDocumentEditor::CaptureEmbeddedPresentationForTesting(EditorDocumentSession& Session, bool Capture)
	{
		if (auto* State = GetState(Session); State && State->EmbeddedTimeline)
			State->CapturePresentation = Capture;
	}

	std::optional<EditorGraphCanvasPoint> EditorGraphDocumentEditor::GetEmbeddedPinScreenPositionForTesting(
		const EditorDocumentSession& Session, PulseForge::UUID PinID) const
	{
		const auto* State = GetState(Session);
		if (!State || !State->EmbeddedTimeline || PinID.IsNil()) return std::nullopt;
		for (const auto& Node : State->Presentation)
			for (const auto& Pin : Node.Pins)
				if (Pin.PinID == PinID)
				{
					if (const auto Screen = State->PinScreenPositions.find(PinID);
						Screen != State->PinScreenPositions.end())
						return EditorGraphCanvasPoint{ Screen->second.X, Screen->second.Y };
				}
		return std::nullopt;
	}

	std::expected<PulseForge::UUID, std::string> EditorGraphDocumentEditor::AddNode(
		EditorDocumentSession& Session, std::string_view NodeTypeKey, double CanvasX, double CanvasY) const
	{
		auto* State = GetState(Session);
		const bool RegisteredGraphSession = m_Registered && Session.Identity.Kind == EditorDocumentKind::Graph;
		const bool ActiveEmbeddedSession = State && State->EmbeddedTimeline &&
			Session.Identity.Kind != EditorDocumentKind::Graph &&
			State->EmbeddedCommitHistory && State->EmbeddedApplyHistoryStep;
		if (!State || (!RegisteredGraphSession && !ActiveEmbeddedSession))
			return std::unexpected("The focused graph document is unavailable");
		const auto Finished = FinishPropertyEdit(*State, m_Documents, Session);
		if (!Finished.Error.empty()) return std::unexpected(Finished.Error);
		if (State->History.HasOpenTransaction()) return std::unexpected("Finish the active graph gesture before creating a node");
		const EditorGraph Before = State->History.Graph();
		if (auto Added = AddEditorGraphNode(State->History, State->Schema, NodeTypeKey, CanvasX, CanvasY); !Added)
			return std::unexpected(Added.error());
		if (State->History.Graph() == Before) return std::unexpected("The node command did not change the graph");
		const PulseForge::UUID CreatedID = State->History.Graph().Nodes.back().ID;
		State->NeedsCanvasSync = true;
		State->Error.clear();
		ReconcileDirtyState(*State, m_Documents, Session);
		return CreatedID;
	}

	std::vector<EditorDocumentWorkspaceState::GraphPinVisibility> EditorGraphDocumentEditor::CapturePinVisibility(
		const EditorDocumentSession& Session) const
	{
		const auto* State = dynamic_cast<const GraphDocumentState*>(Session.EditorState.get());
		if (!State) return {};
		std::vector<EditorDocumentWorkspaceState::GraphPinVisibility> Settings;
		for (const auto& Node : State->History.Graph().Nodes)
			for (const auto& Pin : Node.Pins)
				if (State->HiddenPins.contains(Pin.ID))
					Settings.push_back({ Session.Identity, State->History.Graph().ID, Node.ID, Pin.ID });
		std::sort(Settings.begin(), Settings.end(), [](const auto& Left, const auto& Right)
		{
			if (Left.NodeID != Right.NodeID) return Left.NodeID.ToString() < Right.NodeID.ToString();
			return Left.PinID.ToString() < Right.PinID.ToString();
		});
		return Settings;
	}

	std::vector<EditorDocumentWorkspaceState::GraphPinVisibility>
		EditorGraphDocumentEditor::CaptureWorkspacePinVisibility() const
	{
		auto Settings = m_PinVisibilitySettings;
		std::sort(Settings.begin(), Settings.end(), [](const auto& Left, const auto& Right)
		{
			if (Left.Document.Asset != Right.Document.Asset)
				return Left.Document.Asset.ToString() < Right.Document.Asset.ToString();
			if (Left.NodeID != Right.NodeID) return Left.NodeID.ToString() < Right.NodeID.ToString();
			return Left.PinID.ToString() < Right.PinID.ToString();
		});
		return Settings;
	}

	void EditorGraphDocumentEditor::SetWorkspacePinVisibility(
		std::vector<EditorDocumentWorkspaceState::GraphPinVisibility> Settings)
	{
		m_PinVisibilitySettings = std::move(Settings);
	}

	void EditorGraphDocumentEditor::RestorePinVisibility(EditorDocumentSession& Session,
		const std::vector<EditorDocumentWorkspaceState::GraphPinVisibility>& Settings)
	{
		auto* State = GetState(Session);
		if (!State) return;
		const auto PreviousVisibility = State->HiddenPins;
		State->HiddenPins.clear();
		const auto& Graph = State->History.Graph();
		for (const auto& Setting : Settings)
		{
			if (Setting.Document != Session.Identity || Setting.GraphID != Graph.ID) continue;
			const auto Node = std::find_if(Graph.Nodes.begin(), Graph.Nodes.end(), [&Setting](const auto& Value)
				{ return Value.ID == Setting.NodeID; });
			if (Node == Graph.Nodes.end()) continue;
			const auto Pin = std::find_if(Node->Pins.begin(), Node->Pins.end(), [&Setting](const auto& Value)
				{ return Value.ID == Setting.PinID; });
			if (Pin == Node->Pins.end()) continue;
			const auto* Definition = FindPinDefinition(State->Schema, Node->TypeKey, Pin->Key);
			if (Definition && Definition->Hideable && !Definition->Required) State->HiddenPins.insert(Pin->ID);
		}
		std::erase_if(m_PinVisibilitySettings, [&Session, &Graph](const auto& Setting)
			{ return Setting.Document == Session.Identity && Setting.GraphID == Graph.ID; });
		const auto Current = CapturePinVisibility(Session);
		m_PinVisibilitySettings.insert(m_PinVisibilitySettings.end(), Current.begin(), Current.end());
		if (PreviousVisibility != State->HiddenPins) ++State->PinLayoutRevision;
	}

	bool EditorGraphDocumentEditor::SaveSession(EditorDocumentSession& Session, uint64_t SavedRevision) const
	{
		auto* State = GetState(Session);
		if (!State) return false;
		const auto Finished = FinishPropertyEdit(*State, m_Documents, Session);
		if (!Finished.Error.empty() || State->History.HasOpenTransaction()) return false;
		auto Source = SerializeEditorGraph(State->History.Graph(), State->Schema);
		if (!Source) { State->Error = Source.error(); return false; }
		std::string CompiledProgramBytes;
		if (!State->ProgramPath.empty())
		{
			const auto Compiled = CompileBlueprintGraph(State->History.Graph(), State->Schema);
			if (!Compiled)
			{
				State->Error = Compiled.error().Message;
				return false;
			}
			std::vector<PulseForge::BlueprintEventProgramSource> EventSources;
			EventSources.reserve(Compiled->GetEvents().size());
			for (const PulseForge::BlueprintVerifiedEventProgram& Event : Compiled->GetEvents())
				EventSources.push_back({ Event.Event, Event.Program.GetSource() });
			const auto SourceBytes = std::as_bytes(std::span(Source->data(), Source->size()));
			auto Program = PulseForge::SerializeBlueprintAsset(
				EventSources, PulseForge::ComputeBlueprintSourceRevision(SourceBytes));
			if (!Program)
			{
				State->Error = "Could not serialize the compiled Blueprint: " + Program.error().Message;
				return false;
			}
			CompiledProgramBytes.assign(reinterpret_cast<const char*>(Program->data()), Program->size());
		}
		auto Published = PublishGraphSource(State->SourcePath, State->SavedBytes, *Source, false);
		if (!Published) { State->Error = Published.error(); return false; }
		State->SavedBytes = std::move(*Source);
		if (!State->ProgramPath.empty())
		{
			auto ProgramPublished = PublishGraphSource(State->ProgramPath, State->SavedProgramBytes,
				CompiledProgramBytes, State->ProgramSourceMissing);
			if (!ProgramPublished)
			{
				State->Error = "Blueprint graph source was saved but its matching compiled program was not published: " +
					ProgramPublished.error() + ". Save again to finish publication.";
				return false;
			}
			State->SavedProgramBytes = std::move(CompiledProgramBytes);
			State->ProgramSourceMissing = false;
		}
		State->History.MarkSaved();
		State->Error.clear();
		if (!State->ProgramPath.empty() && m_BlueprintProgramPublished)
			m_BlueprintProgramPublished(Session.Identity.Asset);
		(void)SavedRevision;
		return true;
	}

	bool EditorGraphDocumentEditor::ReloadState(EditorDocumentSession& Session) const
	{
		auto* State = GetState(Session);
		if (!State) return false;
		auto Source = ReadFile(State->SourcePath);
		if (!Source) { State->Error = Source.error(); return false; }
		auto Schema = ReadSchema(*Source, m_SchemaRegistry);
		if (!Schema) { State->Error = Schema.error(); return false; }
		auto Graph = DeserializeEditorGraph(*Source, *Schema);
		if (!Graph || Graph->ID != Session.Identity.Asset)
		{
			State->Error = Graph ? "Graph source identity does not match the open document" : Graph.error();
			return false;
		}
		std::string ProgramBytes;
		if (!State->ProgramPath.empty())
		{
			auto Program = ReadFile(State->ProgramPath);
			if (!Program) { State->Error = "Could not reload compiled Blueprint: " + Program.error(); return false; }
			const auto Verified = PulseForge::DeserializeBlueprintAsset(std::as_bytes(
				std::span<const char>(Program->data(), Program->size())));
			if (!Verified) { State->Error = "The compiled Blueprint is invalid: " + Verified.error().Message; return false; }
			ProgramBytes = std::move(*Program);
		}
		State->History.Reset(std::move(*Graph));
		State->Schema = std::move(*Schema);
		++State->SchemaRevision;
		State->PropertyEdits.Reset();
		State->NodeMoveTransaction = false;
		State->SavedBytes = std::move(*Source);
		if (!State->ProgramPath.empty()) State->SavedProgramBytes = std::move(ProgramBytes);
		State->Error.clear();
		State->NeedsCanvasSync = true;
		(void)m_Documents.MarkSaved(Session.Identity, Session.Revision);
		return true;
	}

	void EditorGraphDocumentEditor::SetGraphForTesting(EditorDocumentSession& Session,
		EditorGraph Graph, EditorGraphSchema Schema)
	{
		auto* State = GetState(Session);
		if (!State || Graph.ID != Session.Identity.Asset) return;
		State->History.Reset(std::move(Graph));
		State->Schema = std::move(Schema);
		++State->SchemaRevision;
		State->Handles.clear();
		State->Identities.clear();
		State->NodeSearch = {};
		State->RouteSearchTail.reset();
		State->RouteSearchNodePlacement.reset();
		State->RouteSearchPlacementAwaiting = false;
		State->PinVisibilityPopup.reset();
		State->ReconnectPopup.reset();
		State->ScreenPinRelease = {};
		State->PinRelease = {};
		State->NeedsCanvasSync = true;
	}

	void EditorGraphDocumentEditor::SetSchemaForTesting(EditorDocumentSession& Session, EditorGraphSchema Schema)
	{
		if (auto* State = GetState(Session))
		{
			State->Schema = std::move(Schema);
			++State->SchemaRevision;
		}
	}

	void EditorGraphDocumentEditor::CapturePresentationForTesting(EditorDocumentSession& Session, bool Capture)
	{
		if (auto* State = GetState(Session))
		{
			State->CapturePresentation = Capture;
			State->Presentation.clear();
			State->CanvasScreenBounds = {};
		}
	}

	EditorGraphCanvasRect EditorGraphDocumentEditor::GetCanvasScreenBoundsForTesting(
		const EditorDocumentSession& Session) const
	{
		const auto* State = GetState(Session);
		return State ? State->CanvasScreenBounds : EditorGraphCanvasRect{};
	}

	EditorGraphCanvasRect EditorGraphDocumentEditor::GetAddNodeButtonScreenBoundsForTesting(
		const EditorDocumentSession& Session) const
	{
		const auto* State = GetState(Session);
		return State ? State->AddNodeButtonScreenBounds : EditorGraphCanvasRect{};
	}

	void EditorGraphDocumentEditor::SetCanvasSettingsForTesting(EditorDocumentSession& Session, std::string Settings)
	{
		if (auto* State = GetState(Session))
		{
			State->CanvasSettings = std::move(Settings);
			CancelCanvasInteraction(*State);
		}
	}

	std::vector<EditorGraphCanvasNodePresentation> EditorGraphDocumentEditor::GetPresentationForTesting(
		EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->Presentation : std::vector<EditorGraphCanvasNodePresentation>{};
	}

	EditorGraphPinVisibilityPopupPresentation EditorGraphDocumentEditor::GetPinVisibilityPopupForTesting(
		EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->PinVisibilityPopupPresentation : EditorGraphPinVisibilityPopupPresentation{};
	}

	EditorGraphReconnectPopupPresentation EditorGraphDocumentEditor::GetReconnectPopupForTesting(
		EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->ReconnectPopupPresentation : EditorGraphReconnectPopupPresentation{};
	}

	EditorGraphPinMovePresentation EditorGraphDocumentEditor::GetPinMoveForTesting(EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->PinMovePresentation : EditorGraphPinMovePresentation{};
	}

	EditorGraphWireRoutePresentation EditorGraphDocumentEditor::GetWireRouteForTesting(EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		if (!State) return {};
		auto Result = State->WireRoutePresentation;
		Result.SearchActive = State->NodeSearch.Active;
		Result.SearchOpenRequested = State->NodeSearch.OpenRequested;
		if (State->NodeSearch.SourcePin) Result.SearchSourcePin = *State->NodeSearch.SourcePin;
		const auto Matches = SearchEditorGraphNodeActions(State->NodeSearch.Actions, State->NodeSearch.Search.data());
		Result.SearchActionTypeKeys.reserve(Matches.size());
		for (const auto& Action : Matches) Result.SearchActionTypeKeys.push_back(Action.NodeTypeKey);
		return Result;
	}

	void EditorGraphDocumentEditor::QueueNodeSearchForTesting(EditorDocumentSession& Session,
		std::optional<PulseForge::UUID> SourcePin, EditorGraphVector3 Placement)
	{
		if (auto* State = GetState(Session)) QueueNodeSearch(*State, Session, SourcePin, Placement);
	}

	bool EditorGraphDocumentEditor::IsCanvasInputSuppressedForTesting(EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State && State->SuppressCanvasInputUntilRelease;
	}

	PulseForge::UUID EditorGraphDocumentEditor::GetLastHoveredPinForTesting(EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->LastHoveredPin : PulseForge::UUID{};
	}

	std::string EditorGraphDocumentEditor::GetRecoveryMessageForTesting(EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->Error : std::string{};
	}

	void EditorGraphDocumentEditor::SetPinHiddenForTesting(EditorDocumentSession& Session,
		PulseForge::UUID PinID, bool Hidden)
	{
		if (auto* State = GetState(Session))
		{
			for (const auto& Node : State->History.Graph().Nodes)
				for (const auto& Pin : Node.Pins)
					if (Pin.ID == PinID)
					{
						const bool Changed = Hidden ? State->HiddenPins.insert(PinID).second :
							State->HiddenPins.erase(PinID) != 0;
						if (Changed) ++State->PinLayoutRevision;
						const auto Setting = std::find_if(m_PinVisibilitySettings.begin(), m_PinVisibilitySettings.end(),
							[&Session, &State, PinID](const auto& Candidate)
								{ return Candidate.Document == Session.Identity && Candidate.GraphID == State->History.Graph().ID &&
									Candidate.PinID == PinID; });
						if (Hidden && Setting == m_PinVisibilitySettings.end())
							m_PinVisibilitySettings.push_back({ Session.Identity, State->History.Graph().ID, Node.ID, Pin.ID });
						else if (!Hidden && Setting != m_PinVisibilitySettings.end()) m_PinVisibilitySettings.erase(Setting);
						return;
					}
		}
	}

	EditorGraph EditorGraphDocumentEditor::GetGraphForTesting(EditorDocumentSession& Session)
	{
		const auto* State = GetState(Session);
		return State ? State->History.Graph() : EditorGraph{};
	}

	void EditorGraphDocumentEditor::SetSelectedNodesForTesting(EditorDocumentSession& Session,
		const std::vector<PulseForge::UUID>& NodeIDs)
	{
		auto* State = GetState(Session);
		if (!State || !State->Canvas) return;
		NodeEditor::SetCurrentEditor(State->Canvas);
		NodeEditor::ClearSelection();
		for (const auto NodeID : NodeIDs)
			if (const auto Handle = State->Handles.find(NodeID); Handle != State->Handles.end())
				NodeEditor::SelectNode(NodeEditor::NodeId(Handle->second), true);
		NodeEditor::SetCurrentEditor(nullptr);
	}

	std::vector<PulseForge::UUID> EditorGraphDocumentEditor::GetSelectedNodesForTesting(EditorDocumentSession& Session)
	{
		auto* State = GetState(Session);
		if (!State || !State->Canvas) return {};
		NodeEditor::SetCurrentEditor(State->Canvas);
		const int Count = NodeEditor::GetSelectedObjectCount();
		std::vector<NodeEditor::NodeId> Handles(static_cast<size_t>(std::max(Count, 0)));
		const int Selected = Count > 0 ? NodeEditor::GetSelectedNodes(Handles.data(), Count) : 0;
		std::vector<PulseForge::UUID> IDs;
		for (int Index = 0; Index < Selected; ++Index)
			if (const auto Identity = State->Identities.find(Handles[static_cast<size_t>(Index)].Get());
				Identity != State->Identities.end()) IDs.push_back(Identity->second);
		NodeEditor::SetCurrentEditor(nullptr);
		return IDs;
	}

	EditorGraphCanvasPoint EditorGraphDocumentEditor::ScreenToCanvasForTesting(
		EditorDocumentSession& Session, EditorGraphScreenPoint ScreenPoint)
	{
		auto* State = GetState(Session);
		if (!State || !State->Canvas) return {};
		NodeEditor::SetCurrentEditor(State->Canvas);
		const ImVec2 CanvasPoint = NodeEditor::ScreenToCanvas(
			ImVec2(static_cast<float>(ScreenPoint.X), static_cast<float>(ScreenPoint.Y)));
		NodeEditor::SetCurrentEditor(nullptr);
		return { CanvasPoint.x, CanvasPoint.y };
	}

	EditorGraphScreenPoint EditorGraphDocumentEditor::CanvasToScreenForTesting(
		EditorDocumentSession& Session, EditorGraphCanvasPoint CanvasPoint)
	{
		auto* State = GetState(Session);
		if (!State || !State->Canvas) return {};
		NodeEditor::SetCurrentEditor(State->Canvas);
		const ImVec2 ScreenPoint = NodeEditor::CanvasToScreen(
			ImVec2(static_cast<float>(CanvasPoint.X), static_cast<float>(CanvasPoint.Y)));
		NodeEditor::SetCurrentEditor(nullptr);
		return { ScreenPoint.x, ScreenPoint.y };
	}

	PulseForge::UUID EditorGraphDocumentEditor::GetHoveredConnectionForTesting(EditorDocumentSession& Session)
	{
		auto* State = GetState(Session);
		if (!State || !State->Canvas) return {};
		NodeEditor::SetCurrentEditor(State->Canvas);
		const auto Link = NodeEditor::GetHoveredLink();
		const auto Identity = State->Identities.find(Link.Get());
		NodeEditor::SetCurrentEditor(nullptr);
		return Identity == State->Identities.end() ? PulseForge::UUID{} : Identity->second;
	}

	bool EditorGraphDocumentEditor::DiscardSession(EditorDocumentSession& Session) const
	{
		return ReloadState(Session);
	}

	bool EditorGraphDocumentEditor::HandleFocusedCommand(EditorDocumentSession& Session, EditorDocumentCommand Command) const
	{
		auto* State = GetState(Session);
		if (!State) return false;
		(void)FinishPropertyEdit(*State, m_Documents, Session);
		if (State->History.HasOpenTransaction()) return false;
		const bool Changed = ApplyHistoryStep(*State, m_Documents, Session,
			Command == EditorDocumentCommand::Redo);
		if (!Changed) return true;
		State->Error.clear();
		return true;
	}

	EditorGraphPropertyEditResult EditorGraphDocumentEditor::ProcessPropertyEditEvents(EditorDocumentSession& Session,
		const std::vector<EditorGraphPropertyEditEvent>& Events, bool CancelGesture)
	{
		auto* State = GetState(Session);
		if (!State) return { false, "Graph document state is unavailable" };
		auto Result = State->PropertyEdits.ProcessFrame(State->History, State->Schema, Events, CancelGesture);
		if (!Result.Error.empty()) State->Error = Result.Error;
		if (Result.GraphChanged)
		{
			if (Result.Error.empty()) State->Error.clear();
			ReconcileDirtyState(*State, m_Documents, Session);
		}
		Result.PropertyInteractionActive = State->PropertyEdits.HasActiveEdit();
		Result.TransactionOpen = State->History.HasOpenTransaction();
		return Result;
	}

	bool EditorGraphDocumentEditor::UpdateAssetLocation(EditorDocumentSession& Session,
		const std::filesystem::path& Path, std::string_view DisplayName) const
	{
		auto* State = GetState(Session);
		if (!State) return false;
		if (State->ProgramPath.empty())
		{
			if (Path != GetFixturePath(Session.Identity.Asset)) return false;
		}
		else
		{
			if (!PulseForge::HasAssetTypeExtension(Path, PulseForge::AssetFileType::Blueprint)) return false;
			State->ProgramPath = State->ProjectRoot / Path;
			Session.ProjectRelativePath = Path;
		}
		Session.DisplayName = std::string(DisplayName);
		return true;
	}

	std::expected<void, std::string> EditorGraphDocumentEditor::PrepareClose(const EditorDocumentCloseContext& Context) const
	{
		if (const auto* State = dynamic_cast<const GraphDocumentState*>(Context.EditorState);
			State && State->History.HasOpenTransaction() && !State->PropertyEdits.HasActiveEdit())
			return std::unexpected("Finish or cancel the active graph gesture before closing this document");
		return {};
	}

	void EditorGraphDocumentEditor::DrawWorkspace(EditorDocumentSession& Session)
	{
		auto* State = GetState(Session);
		if (!State)
		{
			ImGui::TextUnformatted("Graph document state is unavailable.");
			return;
		}
		if (State->CapturePresentation)
		{
			State->Presentation.clear();
			State->PinScreenPositions.clear();
		}
		State->PinVisibilityPopupPresentation = {};
		State->ReconnectPopupPresentation = {};
		State->WireRoutePresentation = {};
		if (State->WireRoute)
			State->WireRoutePresentation.RoutePrefixStatesValidated = State->WireRoute->ValidatedPrefixStates;
		State->WireRoutePresentation.SearchPlacementAwaitingPinAnchor = State->RouteSearchPlacementAwaiting;
		if (!State->Canvas)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.34f, 0.25f, 1.0f), "%s", State->Error.c_str());
			if (ImGui::Button("Retry Graph Canvas")) CancelCanvasInteraction(*State);
			return;
		}
		if (State->Schema.Key == "pulseforge.blueprint")
		{
			const uint64_t GraphRevision = State->History.GraphRevision();
			if (State->BlueprintCompileRevision != GraphRevision)
			{
				const auto Compiled = CompileBlueprintGraph(State->History.Graph(), State->Schema);
				State->BlueprintCompileDiagnostic = Compiled
					? std::nullopt : std::optional<BlueprintGraphDiagnostic>(Compiled.error());
				State->BlueprintCompiledEventCount = Compiled ? Compiled->GetEvents().size() : 0;
				State->BlueprintCompileRevision = GraphRevision;
			}
			ImGui::SeparatorText("Blueprint Compile Preview");
			if (State->BlueprintCompileDiagnostic)
			{
				const BlueprintGraphDiagnostic& Diagnostic = *State->BlueprintCompileDiagnostic;
				ImGui::TextColored(ImVec4(1.0f, 0.34f, 0.25f, 1.0f), "%s", Diagnostic.Message.c_str());
				if (!Diagnostic.Node.IsNil())
					ImGui::TextDisabled("Node %s", Diagnostic.Node.ToString().c_str());
				if (!Diagnostic.Pin.IsNil())
					ImGui::TextDisabled("Pin %s", Diagnostic.Pin.ToString().c_str());
			}
			else
				ImGui::TextDisabled("Valid Blueprint program: %zu event handler(s)", State->BlueprintCompiledEventCount);
		}
		const auto CanvasContext = MakeCanvasDocumentContext(Session, State->History.Graph().ID);
		const auto ContextMatches = [&CanvasContext](const EditorGraphCanvasDocumentContext& Captured)
		{
			return Captured.Document == CanvasContext.Document &&
				Captured.SessionGeneration == CanvasContext.SessionGeneration &&
				Captured.HostID == CanvasContext.HostID && Captured.GraphID == CanvasContext.GraphID;
		};
		const bool Focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
		State->PinMovePresentation = {};
		const bool ReconnectPopupOwnsFocus = State->ReconnectPopup &&
			ContextMatches(State->ReconnectPopup->Context);
		const bool ReconnectPopupEscape = State->ReconnectPopup && (Focused || ReconnectPopupOwnsFocus) &&
			State->ReconnectPopup->Context.Document == Session.Identity &&
			State->ReconnectPopup->Context.SessionGeneration == Session.SessionGeneration &&
			State->ReconnectPopup->Context.HostID == Session.HostID &&
			State->ReconnectPopup->Context.GraphID == State->History.Graph().ID &&
			ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		const bool CancelGesture = (Focused && ImGui::IsKeyPressed(ImGuiKey_Escape, false) &&
			(!ReconnectPopupEscape || State->PinMove)) ||
			(State->WasFocused && !Focused && !ReconnectPopupOwnsFocus);
		const bool CancelledWireRoute = State->WireRoute.has_value() && CancelGesture;
		if (CancelGesture)
		{
			const bool CancelledPinMove = State->PinMove.has_value();
			// Cancellation is terminal for the current pointer press, including a native
			// link drag that has not yet become an editor-owned wire route. Suppress all
			// canvas gestures until its matching release so a still-held press cannot be
			// reinterpreted by the freshly restored canvas (or after a long Escape hold).
			if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
				State->SuppressCanvasInputUntilRelease = true;
			State->WireRoute.reset();
			State->WireRouteStart.reset();
			State->RouteSearchNodePlacement.reset();
			State->RouteSearchPlacementAwaiting = false;
			State->RouteSearchTail.reset();
			State->WireRouteOwnsNativeCreateThroughRelease = false;
			State->ScreenPinRelease = {};
			State->PinRelease = {};
			if (State->History.HasOpenTransaction())
			{
				State->History.CancelTransaction();
				ReconcileDirtyState(*State, m_Documents, Session);
			}
			State->NodeMoveTransaction = false;
			State->PropertyEdits.Reset();
			State->PendingSelectionNodeIDs.clear();
			// Pin-move capture happens before the canvas drag threshold, so the native
			// canvas never owns its press. A wire route starts from a native link drag;
			// recreate that canvas on cancellation to retire its pending create request.
			if (!CancelledPinMove) CancelCanvasInteraction(*State);
			if (CancelledPinMove || CancelledWireRoute) ImGui::ClearActiveID();
		}
		State->WasFocused = Focused;
		const ImGuiIO& Input = ImGui::GetIO();
		if (State->GraphShortcutLatchedKey != ImGuiKey_None &&
			(!Input.KeyCtrl || !ImGui::IsKeyDown(State->GraphShortcutLatchedKey)))
			State->GraphShortcutLatchedKey = ImGuiKey_None;
		const ImVec2 ScreenMousePositionAtFrameStart = Input.MousePos;
		const bool LeftClickedAtFrameStart = ImGui::IsMouseClicked(ImGuiMouseButton_Left, false);
		const bool LeftReleasedAtFrameStart = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
		const bool LeftDownAtFrameStart = ImGui::IsMouseDown(ImGuiMouseButton_Left);
		const bool KeyRPressed = Focused && ImGui::IsKeyPressed(ImGuiKey_R, false) &&
			!Input.KeyCtrl && !Input.KeyAlt && !Input.KeyShift && !Input.KeySuper;
		const bool OtherInputOwner = ImGui::IsAnyItemActive();
		if (State->WireRoute && (!Focused || !ContextMatches(State->WireRoute->Context) ||
			State->WireRoute->GraphRevision != State->History.GraphRevision() ||
			(!LeftDownAtFrameStart && !LeftReleasedAtFrameStart)))
		{
			if (LeftDownAtFrameStart) State->SuppressCanvasInputUntilRelease = true;
			State->WireRoute.reset();
		}
		if (State->WireRouteStart && (!Focused || !ContextMatches(State->WireRouteStart->Context) ||
			State->WireRouteStart->GraphRevision != State->History.GraphRevision()))
			State->WireRouteStart.reset();
		// A fresh Ctrl+left press is only a candidate here. Let Begin/End resolve this
		// frame's clipped, front-to-back pin hit before assigning the gesture. A prior
		// hover is not authoritative after the pointer moves, even by one pixel.
		const bool CtrlPinMovePressCandidate = Focused && !CancelGesture && !Input.WantTextInput &&
			!OtherInputOwner && Input.KeyCtrl && !Input.KeyAlt && LeftClickedAtFrameStart &&
			!State->NodeSearch.Active && !State->PinVisibilityPopup && !State->ReconnectPopup &&
			!State->PinMove && !State->SuppressCanvasInputUntilRelease && !State->NodeMoveTransaction &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
		const uint64_t PressGraphRevision = State->History.GraphRevision();
		const bool PinVisibilityContextValid = State->PinVisibilityPopup &&
			ContextMatches(State->PinVisibilityPopup->Context) &&
			std::any_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[State](const auto& Node) { return Node.ID == State->PinVisibilityPopup->NodeID; });
		const bool PinVisibilityPopupOwnsInput = State->PinVisibilityPopup &&
			(PinVisibilityContextValid || State->PinVisibilityPopup->OpenRequested);
		const auto FindLiveConnection = [&State](PulseForge::UUID ConnectionID)
		{
			return std::find_if(State->History.Graph().Connections.begin(), State->History.Graph().Connections.end(),
				[ConnectionID](const auto& Connection) { return Connection.ID == ConnectionID; });
		};
		if (State->PinMove && (!Focused || !ContextMatches(State->PinMove->Context) ||
			State->PinMove->CapturedGraphRevision != State->History.GraphRevision()))
		{
			if (LeftDownAtFrameStart) State->SuppressCanvasInputUntilRelease = true;
			State->PinMove.reset();
		}
		const bool TargetClickAtFrameStart = State->PinMove && State->PinMove->AwaitingTargetClick &&
			LeftClickedAtFrameStart;
		const auto ReconnectConnection = State->ReconnectPopup
			? FindLiveConnection(State->ReconnectPopup->ConnectionID) : State->History.Graph().Connections.end();
		const bool ReconnectEndpointsExist = ReconnectConnection != State->History.Graph().Connections.end() &&
			ReconnectConnection->OutputPin == State->ReconnectPopup->OriginalOutputPin &&
			ReconnectConnection->InputPin == State->ReconnectPopup->OriginalInputPin &&
			std::any_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[&ReconnectConnection](const auto& Node)
				{
					return std::any_of(Node.Pins.begin(), Node.Pins.end(), [&ReconnectConnection](const auto& Pin)
						{ return Pin.ID == ReconnectConnection->OutputPin; });
				}) &&
			std::any_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[&ReconnectConnection](const auto& Node)
				{
					return std::any_of(Node.Pins.begin(), Node.Pins.end(), [&ReconnectConnection](const auto& Pin)
						{ return Pin.ID == ReconnectConnection->InputPin; });
				});
		const bool ReconnectContextValid = State->ReconnectPopup &&
			ContextMatches(State->ReconnectPopup->Context) && ReconnectEndpointsExist;
		const bool ReconnectPopupOwnsInput = State->ReconnectPopup.has_value() && ReconnectContextValid;
		if (!Focused || (State->PinRelease.Valid && !ContextMatches(State->PinRelease.Context)) ||
			(State->ScreenPinRelease.Valid && !ContextMatches(State->ScreenPinRelease.Context)))
		{
			State->ScreenPinRelease = {};
			State->PinRelease = {};
		}
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left, false))
		{
			State->ScreenPinRelease = {};
			State->PinRelease = {};
		}
		if (Focused && !CancelGesture && !PinVisibilityPopupOwnsInput && !ReconnectPopupOwnsInput && !State->PinMove &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) && ImGui::IsMouseReleased(ImGuiMouseButton_Left))
		{
			State->ScreenPinRelease = { true, CanvasContext,
				{ ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y } };
		}
		const bool SearchContextValid = State->NodeSearch.Active &&
			State->NodeSearch.Document == Session.Identity &&
			State->NodeSearch.SessionGeneration == Session.SessionGeneration &&
			State->NodeSearch.HostID == Session.HostID &&
			State->NodeSearch.GraphID == State->History.Graph().ID && IsNodeSearchSourceAvailable(*State);
		bool SearchPopupActive = State->NodeSearch.Active &&
			(State->NodeSearch.OpenRequested || State->NodeSearch.PopupOpen || ImGui::IsPopupOpen("GraphNodeSearch"));
		const bool WireRouteInputEligible = Focused && !CancelGesture && LeftDownAtFrameStart &&
			!LeftReleasedAtFrameStart && !Input.WantTextInput && !SearchPopupActive &&
			!PinVisibilityPopupOwnsInput && !ReconnectPopupOwnsInput && !State->PinMove &&
			!State->SuppressCanvasInputUntilRelease && !State->NodeMoveTransaction &&
			!State->PropertyEdits.HasActiveEdit() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
			!Input.KeyCtrl && !Input.KeyAlt && !Input.KeyShift && !Input.KeySuper;
		const bool WireRouteKeyCandidate = WireRouteInputEligible && KeyRPressed;
		State->WireRoutePresentation.KeyPressed = KeyRPressed;
		State->WireRoutePresentation.InputEligible = WireRouteInputEligible;
		State->WireRoutePresentation.Focused = Focused;
		State->WireRoutePresentation.LeftDown = LeftDownAtFrameStart;
		State->WireRoutePresentation.EscapeDown = ImGui::IsKeyDown(ImGuiKey_Escape);
		State->WireRoutePresentation.TextInputOwned = Input.WantTextInput;
		State->WireRoutePresentation.PopupOwned = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
		const bool CapturedAltPinClick = Focused && !Input.WantTextInput && !OtherInputOwner && !SearchPopupActive &&
			!PinVisibilityPopupOwnsInput && !ReconnectPopupOwnsInput &&
			!State->PinMove && !State->SuppressCanvasInputUntilRelease &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) && Input.KeyAlt &&
			ImGui::IsMouseClicked(ImGuiMouseButton_Left, false);
		if (Focused && !Input.WantTextInput && !State->PinMove && !State->SuppressCanvasInputUntilRelease &&
			!State->LastHoveredPin.IsNil() &&
			!OtherInputOwner && !State->LastPinWidgetHovered && Input.KeyAlt &&
			ImGui::IsMouseDown(ImGuiMouseButton_Left))
			// The pin is an invisible item created at canvas End(), so claim its
			// gesture through ImGui's input-owner API before the canvas processes it.
			ImGui::SetKeyOwner(ImGuiKey_MouseLeft, ImGuiKeyOwner_Any, ImGuiInputFlags_LockUntilRelease);

		const auto CaptureSelectedNodeIDs = [&]()
		{
			NodeEditor::SetCurrentEditor(State->Canvas);
			const int Count = NodeEditor::GetSelectedObjectCount();
			std::vector<NodeEditor::NodeId> Handles(static_cast<size_t>(std::max(Count, 0)));
			const int Selected = Count > 0 ? NodeEditor::GetSelectedNodes(Handles.data(), Count) : 0;
			std::vector<PulseForge::UUID> IDs;
			IDs.reserve(static_cast<size_t>(std::max(Selected, 0)));
			for (int Index = 0; Index < Selected; ++Index)
				if (const auto Identity = State->Identities.find(Handles[static_cast<size_t>(Index)].Get());
					Identity != State->Identities.end()) IDs.push_back(Identity->second);
			// Keep this document's canvas current; later post-traversal queries still use its handles.
			return IDs;
		};
		const auto PublishGraphClipboard = [&](const std::vector<PulseForge::UUID>& NodeIDs)
		{
			if (NodeIDs.empty()) return false;
			auto Payload = SerializeEditorGraphClipboard(CopyEditorGraphSubgraph(State->History.Graph(), NodeIDs));
			if (!Payload) { State->Error = Payload.error(); return false; }
			const auto& Platform = ImGui::GetPlatformIO();
			if (!Platform.Platform_SetClipboardTextFn || !Platform.Platform_GetClipboardTextFn)
			{
				State->Error = "The operating-system clipboard is unavailable";
				return false;
			}
			ImGui::SetClipboardText(Payload->c_str());
			const char* Published = ImGui::GetClipboardText();
			if (!Published || *Payload != Published)
			{
				State->Error = "The graph selection could not be published to the clipboard";
				return false;
			}
			State->Error.clear();
			return true;
		};
		State->AddNodeButtonScreenBounds = {};
		const bool AddNodeButtonPressed = ImGui::Button("Add Node");
		const ImVec2 AddNodeButtonMinimum = ImGui::GetItemRectMin();
		const ImVec2 AddNodeButtonMaximum = ImGui::GetItemRectMax();
		State->AddNodeButtonScreenBounds = { { AddNodeButtonMinimum.x, AddNodeButtonMinimum.y },
			{ AddNodeButtonMaximum.x, AddNodeButtonMaximum.y } };
		const bool RequestSearchFromToolbar = AddNodeButtonPressed && Focused &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
		bool RequestPasteFromToolbar = false;
		ImGui::SameLine();
		if (ImGui::Button("Undo"))
		{
			(void)FinishPropertyEdit(*State, m_Documents, Session);
			(void)ApplyHistoryStep(*State, m_Documents, Session, false);
		}
		ImGui::SameLine();
		if (ImGui::Button("Redo"))
		{
			(void)FinishPropertyEdit(*State, m_Documents, Session);
			(void)ApplyHistoryStep(*State, m_Documents, Session, true);
		}
		ImGui::SameLine();
		if (ImGui::Button("Copy Selection"))
			(void)PublishGraphClipboard(CaptureSelectedNodeIDs());
		ImGui::SameLine();
		RequestPasteFromToolbar = ImGui::Button("Paste Subgraph") && Focused &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
		ImGui::TextDisabled(State->EmbeddedTimeline ? "%s · saved Material source" :
			"%s · authoring fixture; no compilation or execution", State->Schema.Key.c_str());
		if (!State->Error.empty()) ImGui::TextColored(ImVec4(1.0f, 0.34f, 0.25f, 1.0f), "%s", State->Error.c_str());

		NodeEditor::SetCurrentEditor(State->Canvas);
		NodeEditor::EnableShortcuts(Focused && !Input.WantTextInput && !OtherInputOwner &&
			!PinVisibilityPopupOwnsInput && !ReconnectPopupOwnsInput && !State->PinMove && !SearchPopupActive &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
			!State->SuppressCanvasInputUntilRelease && !State->NodeMoveTransaction &&
			State->GraphShortcutLatchedKey == ImGuiKey_None);
		auto& CanvasStyle = NodeEditor::GetStyle();
		CanvasStyle.Colors[NodeEditor::StyleColor_NodeBg] = ImGui::GetStyleColorVec4(ImGuiCol_ChildBg);
		CanvasStyle.Colors[NodeEditor::StyleColor_NodeBorder] = ImGui::GetStyleColorVec4(ImGuiCol_Border);
		CanvasStyle.Colors[NodeEditor::StyleColor_HovNodeBorder] = ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered);
		CanvasStyle.Colors[NodeEditor::StyleColor_SelNodeBorder] = ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive);
		std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> LiveIDs;
		const auto RegisterHandle = [State, &LiveIDs](PulseForge::UUID ID) -> uintptr_t
		{
			LiveIDs.insert(ID);
			if (const auto It = State->Handles.find(ID); It != State->Handles.end()) return It->second;
			if (State->Handles.size() >= MaximumCanvasHandles || State->NextHandle > std::numeric_limits<uintptr_t>::max()) return 0;
			const uintptr_t Handle = static_cast<uintptr_t>(State->NextHandle++);
			if (Handle == 0 || Handle == std::numeric_limits<uintptr_t>::max()) return 0;
			State->Handles.emplace(ID, Handle);
			State->Identities.emplace(Handle, ID);
			return Handle;
		};
		std::vector<EditorGraphPropertyEditEvent> PropertyEvents;
		std::vector<PinAnchorMeasurement> PinAnchorCanvasPositions;
		std::unordered_map<PulseForge::UUID, EditorGraphCanvasPoint, PulseForge::UUIDHash> CurrentNodeCanvasPositions;
		std::unordered_map<PulseForge::UUID, EditorGraphCanvasPoint, PulseForge::UUIDHash> CurrentNodeCanvasSizes;
		struct CanvasPinHitRegion final
		{
			PulseForge::UUID NodeID;
			PulseForge::UUID PinID;
			EditorGraphCanvasPoint Minimum;
			EditorGraphCanvasPoint Maximum;
		};
		std::vector<CanvasPinHitRegion> CurrentPinHitRegions;
		struct PinVisibilityChange { PulseForge::UUID NodeID; PulseForge::UUID PinID; bool Hidden = false; };
		std::vector<PinVisibilityChange> PendingVisibilityChanges;
		bool PropertyWidgetHovered = false;
		std::unordered_map<PulseForge::UUID, size_t, PulseForge::UUIDHash> IncidentConnections;
		for (const auto& Connection : State->History.Graph().Connections)
		{
			++IncidentConnections[Connection.OutputPin];
			++IncidentConnections[Connection.InputPin];
		}
		const auto ConnectionCount = [&IncidentConnections](PulseForge::UUID PinID)
		{
			const auto Found = IncidentConnections.find(PinID);
			return Found == IncidentConnections.end() ? size_t{} : Found->second;
		};
		std::unordered_map<PulseForge::UUID, std::pair<const EditorGraphNode*, const EditorGraphPin*>, PulseForge::UUIDHash> GraphPinOwners;
		for (const auto& Node : State->History.Graph().Nodes)
			for (const auto& Pin : Node.Pins) GraphPinOwners.emplace(Pin.ID, std::pair{ &Node, &Pin });
		const auto FindGraphPinOwner = [&GraphPinOwners](PulseForge::UUID PinID)
			-> std::pair<const EditorGraphNode*, const EditorGraphPin*>
		{
			const auto Owner = GraphPinOwners.find(PinID);
			return Owner == GraphPinOwners.end() ? std::pair<const EditorGraphNode*, const EditorGraphPin*>{} : Owner->second;
		};
		const auto EstimateGraphPinAnchor = [&](PulseForge::UUID PinID)
		{
			const auto [Owner, Pin] = FindGraphPinOwner(PinID);
			if (!Owner || !Pin) return ImVec2{};
			if (IsEditorGraphRerouteType(Owner->TypeKey))
				return ImVec2(static_cast<float>(Owner->X), static_cast<float>(Owner->Y));
			const auto Size = State->LastAnchorNodeSizes.find(Owner->ID);
			const float Width = Size == State->LastAnchorNodeSizes.end() ? 176.0f :
				static_cast<float>(Size->second.X);
			const float Height = Size == State->LastAnchorNodeSizes.end() ? 56.0f :
				static_cast<float>(Size->second.Y);
			const float X = static_cast<float>(Owner->X) +
				(Pin->Direction == EditorGraphPinDirection::Output ? Width : 0.0f);
			return ImVec2(X, static_cast<float>(Owner->Y) + Height * 0.5f);
		};
		std::unordered_map<PulseForge::UUID, ImVec2, PulseForge::UUIDHash> RerouteDirections;
		for (const auto& Node : State->History.Graph().Nodes)
		{
			if (!IsEditorGraphRerouteType(Node.TypeKey)) continue;
			const auto Input = std::find_if(Node.Pins.begin(), Node.Pins.end(),
				[](const auto& Pin) { return Pin.Key == "in"; });
			const auto Output = std::find_if(Node.Pins.begin(), Node.Pins.end(),
				[](const auto& Pin) { return Pin.Key == "out"; });
			if (Input == Node.Pins.end() || Output == Node.Pins.end()) continue;
			const auto Incoming = std::find_if(State->History.Graph().Connections.begin(),
				State->History.Graph().Connections.end(), [&Input](const auto& Link) { return Link.InputPin == Input->ID; });
			if (Incoming != State->History.Graph().Connections.end())
			{
				const ImVec2 Source = EstimateGraphPinAnchor(Incoming->OutputPin);
				const float DeltaX = Source.x - static_cast<float>(Node.X);
				const float DeltaY = Source.y - static_cast<float>(Node.Y);
				const bool Vertical = std::abs(DeltaX) <= 28.0f && std::abs(DeltaY) > 24.0f;
				RerouteDirections.emplace(Input->ID, Vertical
					? ImVec2(0.0f, DeltaY < 0.0f ? -1.0f : 1.0f)
					: ImVec2(DeltaX < 0.0f ? -1.0f : 1.0f, 0.0f));
			}
			else RerouteDirections.emplace(Input->ID, ImVec2(-1.0f, 0.0f));

			std::vector<std::pair<PulseForge::UUID, ImVec2>> Targets;
			for (const auto& Link : State->History.Graph().Connections)
				if (Link.OutputPin == Output->ID) Targets.emplace_back(Link.InputPin, EstimateGraphPinAnchor(Link.InputPin));
			if (Targets.empty())
			{
				RerouteDirections.emplace(Output->ID, ImVec2(1.0f, 0.0f));
				continue;
			}
			std::sort(Targets.begin(), Targets.end(), [](const auto& Left, const auto& Right)
				{ return Left.first < Right.first; });
			bool AllVertical = true;
			int VerticalSign = 0;
			float HorizontalSum = 0.0f;
			for (const auto& TargetEntry : Targets)
			{
				const auto& Target = TargetEntry.second;
				const float DeltaX = Target.x - static_cast<float>(Node.X);
				const float DeltaY = Target.y - static_cast<float>(Node.Y);
				const bool Vertical = std::abs(DeltaX) <= 28.0f && std::abs(DeltaY) > 24.0f;
				AllVertical &= Vertical;
				if (Vertical)
				{
					const int Sign = DeltaY < 0.0f ? -1 : 1;
					if (VerticalSign && VerticalSign != Sign) AllVertical = false;
					VerticalSign = Sign;
				}
				HorizontalSum += DeltaX;
			}
			RerouteDirections.emplace(Output->ID, AllVertical
				? ImVec2(0.0f, static_cast<float>(VerticalSign))
				: ImVec2(HorizontalSum < 0.0f ? -1.0f : 1.0f, 0.0f));
		}
		if (const auto ActivePin = State->PropertyEdits.ActivePin(); ActivePin && State->PropertyEdits.HasActiveEdit())
		{
			for (const auto& Node : State->History.Graph().Nodes)
			{
				const auto Pin = std::find_if(Node.Pins.begin(), Node.Pins.end(), [ActivePin](const auto& Candidate)
					{ return Candidate.ID == *ActivePin; });
				if (Pin == Node.Pins.end()) continue;
				const auto* Definition = FindPinDefinition(State->Schema, Node.TypeKey, Pin->Key);
				if (Definition && (!ShouldShowEditorGraphPinDefault(*Pin, *Definition, ConnectionCount(Pin->ID)) ||
					(State->HiddenPins.contains(Pin->ID) && ConnectionCount(Pin->ID) == 0)))
				{
					(void)FinishPropertyEdit(*State, m_Documents, Session);
				}
				break;
			}
		}
		for (const auto& Node : State->History.Graph().Nodes)
		{
			LiveIDs.insert(Node.ID);
			for (const auto& Pin : Node.Pins) LiveIDs.insert(Pin.ID);
		}
		for (const auto& Link : State->History.Graph().Connections) LiveIDs.insert(Link.ID);
		for (auto It = State->Handles.begin(); It != State->Handles.end();)
			if (!LiveIDs.contains(It->first))
			{
				State->Identities.erase(It->second);
				It = State->Handles.erase(It);
			}
			else ++It;

		const ImVec2 CanvasScreenOrigin = ImGui::GetCursorScreenPos();
		const ImVec2 CanvasScreenSize = ImGui::GetContentRegionAvail();
		if (State->CapturePresentation)
			State->CanvasScreenBounds = { { CanvasScreenOrigin.x, CanvasScreenOrigin.y },
				{ CanvasScreenOrigin.x + CanvasScreenSize.x, CanvasScreenOrigin.y + CanvasScreenSize.y } };
		const auto CapturedScreenPoint = EditorGraphScreenPoint{
			ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y };
		std::optional<CanvasMouseInputMask> CanvasInputMask;
		if (State->PinMove || State->RouteSearchNodePlacement ||
			(State->WireRoute && !LeftReleasedAtFrameStart) ||
			State->SuppressCanvasInputUntilRelease)
			CanvasInputMask.emplace();
		NodeEditor::Begin("##PulseForgeGraphCanvas", ImVec2(0.0f, 0.0f));
		const ImVec2 WireDoubleClickCanvasPosition = NodeEditor::ScreenToCanvas(ScreenMousePositionAtFrameStart);
		const bool PinMovePreviewFrame = State->PinMove && State->PinMove->CtrlDrag &&
			(State->PinMove->Dragging ||
				(std::pow(ScreenMousePositionAtFrameStart.x - State->PinMove->PressPosition.X, 2.0) +
				 std::pow(ScreenMousePositionAtFrameStart.y - State->PinMove->PressPosition.Y, 2.0) >=
				 std::pow(static_cast<double>(Input.MouseDragThreshold), 2.0)));
		std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> MovingConnectionIDs;
		State->PinMovePresentation.PreviewSubmittedOnCanvasUnderlay = false;
		if (PinMovePreviewFrame && ContextMatches(CanvasContext) &&
			State->LastAnchorCanvas == State->Canvas &&
			State->History.GraphRevision() == State->PinMove->CapturedGraphRevision &&
			State->LastAnchorGraphRevision == State->PinMove->CapturedGraphRevision &&
			State->LastAnchorLayoutRevision == State->PinLayoutRevision &&
			State->LastAnchorContext.Document == CanvasContext.Document &&
			State->LastAnchorContext.SessionGeneration == CanvasContext.SessionGeneration &&
			State->LastAnchorContext.HostID == CanvasContext.HostID &&
			State->LastAnchorContext.GraphID == CanvasContext.GraphID)
		{
			std::unordered_map<PulseForge::UUID, ImVec2, PulseForge::UUIDHash> AnchorByPin;
			std::unordered_map<PulseForge::UUID, PulseForge::UUID, PulseForge::UUIDHash> AnchorNodeByPin;
			AnchorByPin.reserve(State->LastPinAnchors.size());
			AnchorNodeByPin.reserve(State->LastPinAnchors.size());
			for (const auto& Anchor : State->LastPinAnchors)
			{
				AnchorByPin.emplace(Anchor.PinID, ImVec2(static_cast<float>(Anchor.Position.X),
					static_cast<float>(Anchor.Position.Y)));
				AnchorNodeByPin.emplace(Anchor.PinID, Anchor.NodeID);
			}
			std::unordered_map<PulseForge::UUID, const EditorGraphConnection*, PulseForge::UUIDHash> CurrentConnections;
			CurrentConnections.reserve(State->History.Graph().Connections.size());
			for (const auto& Connection : State->History.Graph().Connections)
				CurrentConnections.emplace(Connection.ID, &Connection);
			bool Ready = !State->PinMove->CapturedConnections.empty();
			for (const auto& Connection : State->PinMove->CapturedConnections)
			{
				const auto Live = CurrentConnections.find(Connection.ID);
				const auto FixedPin = State->PinMove->Direction == EditorGraphPinDirection::Output
					? Connection.InputPin : Connection.OutputPin;
				const auto AnchorNode = AnchorNodeByPin.find(FixedPin);
				const auto OwnerPosition = AnchorNode == AnchorNodeByPin.end()
					? State->LastAnchorNodePositions.end() : State->LastAnchorNodePositions.find(AnchorNode->second);
				const auto OwnerSize = AnchorNode == AnchorNodeByPin.end()
					? State->LastAnchorNodeSizes.end() : State->LastAnchorNodeSizes.find(AnchorNode->second);
				const auto OwnerHandle = AnchorNode == AnchorNodeByPin.end()
					? State->Handles.end() : State->Handles.find(AnchorNode->second);
				const bool OwnerGeometryCurrent = OwnerPosition != State->LastAnchorNodePositions.end() &&
					OwnerSize != State->LastAnchorNodeSizes.end() &&
					OwnerHandle != State->Handles.end() &&
					[&]()
					{
						const ImVec2 CurrentPosition = NodeEditor::GetNodePosition(NodeEditor::NodeId(OwnerHandle->second));
						const ImVec2 CurrentSize = NodeEditor::GetNodeSize(NodeEditor::NodeId(OwnerHandle->second));
						return std::abs(CurrentPosition.x - OwnerPosition->second.X) < 0.01 &&
							std::abs(CurrentPosition.y - OwnerPosition->second.Y) < 0.01 &&
							std::abs(CurrentSize.x - OwnerSize->second.X) < 0.01 &&
							std::abs(CurrentSize.y - OwnerSize->second.Y) < 0.01;
					}();
				if (Live == CurrentConnections.end() || *Live->second != Connection || !AnchorByPin.contains(FixedPin) ||
					!OwnerGeometryCurrent)
				{
					Ready = false;
					break;
				}
				MovingConnectionIDs.insert(Connection.ID);
			}
			if (Ready)
			{
				const ImVec2 PointerCanvas = NodeEditor::ScreenToCanvas(ScreenMousePositionAtFrameStart);
				ImVec2 LooseEnd = PointerCanvas;
				if (State->StagedPreviewTarget == State->PinMove->PreviewTarget &&
					State->StagedPreviewRevision == State->History.GraphRevision() &&
					State->StagedPreviewContext.Document == CanvasContext.Document &&
					State->StagedPreviewContext.SessionGeneration == CanvasContext.SessionGeneration &&
					State->StagedPreviewContext.HostID == CanvasContext.HostID &&
					State->StagedPreviewContext.GraphID == CanvasContext.GraphID &&
					std::abs(ScreenMousePositionAtFrameStart.x - State->StagedPreviewPointer.X) < 0.5 &&
					std::abs(ScreenMousePositionAtFrameStart.y - State->StagedPreviewPointer.Y) < 0.5 &&
					State->PinMove->Preview.Allowed && !State->PinMove->Preview.NoOp)
					if (const auto Snap = AnchorByPin.find(State->StagedPreviewTarget); Snap != AnchorByPin.end())
						LooseEnd = Snap->second;

				const ImU32 Color = State->PinMove->Preview.Allowed ? IM_COL32(120, 230, 150, 240) :
					IM_COL32(255, 190, 90, 235);
				auto* DrawList = ImGui::GetWindowDrawList();
				State->PinMovePresentation.PreviewCurves.clear();
				for (const auto& Connection : State->PinMove->CapturedConnections)
				{
					const PulseForge::UUID FixedPin = State->PinMove->Direction == EditorGraphPinDirection::Output
						? Connection.InputPin : Connection.OutputPin;
					const ImVec2 Fixed = AnchorByPin.at(FixedPin);
					const ImVec2 Start = State->PinMove->Direction == EditorGraphPinDirection::Output ? LooseEnd : Fixed;
					const ImVec2 End = State->PinMove->Direction == EditorGraphPinDirection::Output ? Fixed : LooseEnd;
					const float Tangent = (std::max)(24.0f, std::abs(End.x - Start.x) * 0.5f);
					DrawList->AddBezierCubic(Start, ImVec2(Start.x + Tangent, Start.y),
						ImVec2(End.x - Tangent, End.y), End, Color, 2.5f);
					State->PinMovePresentation.PreviewSubmittedOnCanvasUnderlay = true;
					const ImVec2 ScreenStart = NodeEditor::CanvasToScreen(Start);
					const ImVec2 ScreenEnd = NodeEditor::CanvasToScreen(End);
					State->PinMovePresentation.PreviewCurves.push_back({ Connection.ID,
						{ ScreenStart.x, ScreenStart.y }, { ScreenEnd.x, ScreenEnd.y } });
				}
			}
			else MovingConnectionIDs.clear();
		}
		else State->PinMovePresentation.PreviewCurves.clear();
		if (State->WireRoute && ContextMatches(State->WireRoute->Context) &&
			State->WireRoute->GraphRevision == State->History.GraphRevision() &&
			State->LastAnchorCanvas == State->Canvas &&
			State->LastAnchorGraphRevision == State->WireRoute->GraphRevision &&
			State->LastAnchorLayoutRevision == State->PinLayoutRevision &&
			State->LastAnchorContext.Document == CanvasContext.Document &&
			State->LastAnchorContext.SessionGeneration == CanvasContext.SessionGeneration &&
			State->LastAnchorContext.HostID == CanvasContext.HostID &&
			State->LastAnchorContext.GraphID == CanvasContext.GraphID)
		{
			const auto SourceAnchor = std::find_if(State->LastPinAnchors.begin(), State->LastPinAnchors.end(),
				[&](const auto& Anchor) { return Anchor.PinID == State->WireRoute->SourcePin; });
			const auto SourceOwner = std::find_if(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[&](const auto& Node) { return std::any_of(Node.Pins.begin(), Node.Pins.end(),
					[&](const auto& Pin) { return Pin.ID == State->WireRoute->SourcePin; }); });
			const auto CachedPosition = SourceOwner == State->History.Graph().Nodes.end()
				? State->LastAnchorNodePositions.end() : State->LastAnchorNodePositions.find(SourceOwner->ID);
			const auto CachedSize = SourceOwner == State->History.Graph().Nodes.end()
				? State->LastAnchorNodeSizes.end() : State->LastAnchorNodeSizes.find(SourceOwner->ID);
			const auto SourceHandle = SourceOwner == State->History.Graph().Nodes.end()
				? State->Handles.end() : State->Handles.find(SourceOwner->ID);
			const bool SourceGeometryCurrent = CachedPosition != State->LastAnchorNodePositions.end() &&
				CachedSize != State->LastAnchorNodeSizes.end() && SourceHandle != State->Handles.end() &&
				[&]()
				{
					const ImVec2 Position = NodeEditor::GetNodePosition(NodeEditor::NodeId(SourceHandle->second));
					const ImVec2 Size = NodeEditor::GetNodeSize(NodeEditor::NodeId(SourceHandle->second));
					return std::abs(Position.x - CachedPosition->second.X) < 0.01 &&
						std::abs(Position.y - CachedPosition->second.Y) < 0.01 &&
						std::abs(Size.x - CachedSize->second.X) < 0.01 &&
						std::abs(Size.y - CachedSize->second.Y) < 0.01;
				}();
			if (SourceAnchor != State->LastPinAnchors.end() && SourceGeometryCurrent)
			{
				std::vector<ImVec2> RoutePoints;
				RoutePoints.reserve(State->WireRoute->Knots.size() + 2);
				const ImVec2 Source(static_cast<float>(SourceAnchor->Position.X),
					static_cast<float>(SourceAnchor->Position.Y));
				const ImVec2 Pointer = NodeEditor::ScreenToCanvas(ScreenMousePositionAtFrameStart);
				if (State->WireRoute->Direction == EditorGraphPinDirection::Output)
				{
					RoutePoints.push_back(Source);
					for (const auto& Knot : State->WireRoute->Knots)
						RoutePoints.emplace_back(static_cast<float>(Knot.X), static_cast<float>(Knot.Y));
					RoutePoints.push_back(Pointer);
				}
				else
				{
					RoutePoints.push_back(Pointer);
					for (auto It = State->WireRoute->Knots.rbegin(); It != State->WireRoute->Knots.rend(); ++It)
						RoutePoints.emplace_back(static_cast<float>(It->X), static_cast<float>(It->Y));
					RoutePoints.push_back(Source);
				}
				auto* DrawList = ImGui::GetWindowDrawList();
				const ImU32 RouteColor = IM_COL32(220, 205, 160, 245);
				State->WireRoutePresentation.Active = true;
				State->WireRoutePresentation.SourcePin = State->WireRoute->SourcePin;
				State->WireRoutePresentation.KnotPositions = State->WireRoute->Knots;
				for (size_t Index = 1; Index < RoutePoints.size(); ++Index)
				{
					const ImVec2 Start = RoutePoints[Index - 1];
					const ImVec2 End = RoutePoints[Index];
					const bool Vertical = std::abs(End.y - Start.y) > std::abs(End.x - Start.x) * 1.6f;
					const float Distance = Vertical ? std::abs(End.y - Start.y) : std::abs(End.x - Start.x);
					const float Handle = (std::max)(18.0f, Distance * 0.5f);
					const float Sign = Vertical ? (End.y < Start.y ? -1.0f : 1.0f) :
						(End.x < Start.x ? -1.0f : 1.0f);
					const ImVec2 ControlStart = Vertical ? ImVec2(Start.x, Start.y + Sign * Handle) :
						ImVec2(Start.x + Sign * Handle, Start.y);
					const ImVec2 ControlEnd = Vertical ? ImVec2(End.x, End.y - Sign * Handle) :
						ImVec2(End.x - Sign * Handle, End.y);
					DrawList->AddBezierCubic(Start, ControlStart, ControlEnd, End, RouteColor, 2.0f);
					State->WireRoutePresentation.PreviewEndpoints.push_back({ Start.x, Start.y });
					State->WireRoutePresentation.PreviewEndpoints.push_back({ End.x, End.y });
				}
				for (const auto& Knot : State->WireRoute->Knots)
					DrawList->AddCircleFilled(ImVec2(static_cast<float>(Knot.X), static_cast<float>(Knot.Y)),
						4.0f, IM_COL32(230, 218, 184, 255), 16);
			}
		}
		if (State->RouteSearchTail && ContextMatches(State->RouteSearchTail->Context) &&
			(State->NodeSearch.Active || State->RouteSearchNodePlacement))
		{
			const auto& Tail = *State->RouteSearchTail;
			const EditorGraphPin* FreePin = nullptr;
			const EditorGraphNode* Owner = nullptr;
			for (const auto& Node : State->History.Graph().Nodes)
				for (const auto& Pin : Node.Pins)
					if (Pin.ID == Tail.FreePin) { FreePin = &Pin; Owner = &Node; break; }
			if (FreePin && Owner && IsEditorGraphRerouteType(Owner->TypeKey))
			{
				ImVec2 Start(static_cast<float>(Owner->X), static_cast<float>(Owner->Y));
				ImVec2 End(static_cast<float>(Tail.DropPoint.X), static_cast<float>(Tail.DropPoint.Y));
				if (FreePin->Direction == EditorGraphPinDirection::Input) std::swap(Start, End);
				const bool Vertical = std::abs(End.y - Start.y) > std::abs(End.x - Start.x) * 1.6f;
				const float Distance = Vertical ? std::abs(End.y - Start.y) : std::abs(End.x - Start.x);
				const float Handle = (std::max)(18.0f, Distance * 0.5f);
				const float Sign = Vertical ? (End.y < Start.y ? -1.0f : 1.0f) :
					(End.x < Start.x ? -1.0f : 1.0f);
				const ImVec2 ControlStart = Vertical ? ImVec2(Start.x, Start.y + Sign * Handle) :
					ImVec2(Start.x + Sign * Handle, Start.y);
				const ImVec2 ControlEnd = Vertical ? ImVec2(End.x, End.y - Sign * Handle) :
					ImVec2(End.x - Sign * Handle, End.y);
				ImGui::GetWindowDrawList()->AddBezierCubic(Start, ControlStart, ControlEnd, End,
					IM_COL32(220, 205, 160, 245), 2.0f);
				State->WireRoutePresentation.OpenEnded = true;
				State->WireRoutePresentation.PreviewEndpoints = {
					{ Start.x, Start.y }, { End.x, End.y } };
			}
		}
		if (State->ScreenPinRelease.Valid)
		{
			const auto& ScreenRelease = State->ScreenPinRelease.Position;
			const bool InsideCanvas = ScreenRelease.X >= CanvasScreenOrigin.x &&
				ScreenRelease.X <= CanvasScreenOrigin.x + CanvasScreenSize.x &&
				ScreenRelease.Y >= CanvasScreenOrigin.y &&
				ScreenRelease.Y <= CanvasScreenOrigin.y + CanvasScreenSize.y;
			if (InsideCanvas)
			{
				const auto CanvasRelease = GraphCanvasDetail::ConvertEditorGraphScreenPoint(ScreenRelease,
					[](EditorGraphScreenPoint Screen)
					{
						const ImVec2 Position = NodeEditor::ScreenToCanvas(
							ImVec2(static_cast<float>(Screen.X), static_cast<float>(Screen.Y)));
						return EditorGraphCanvasPoint{ Position.x, Position.y };
					});
				if (std::isfinite(CanvasRelease.X) && std::isfinite(CanvasRelease.Y))
					State->PinRelease = { true, State->ScreenPinRelease.Context, {}, CanvasRelease };
				else State->PinRelease = {};
			}
			else State->PinRelease = {};
			State->ScreenPinRelease = {};
		}
		if (RequestSearchFromToolbar)
		{
			const ImVec2 CanvasCenterScreen(CanvasScreenOrigin.x + CanvasScreenSize.x * 0.5f,
				CanvasScreenOrigin.y + CanvasScreenSize.y * 0.5f);
			const auto CanvasCenter = GraphCanvasDetail::ConvertEditorGraphScreenPoint(
				{ CanvasCenterScreen.x, CanvasCenterScreen.y }, [](EditorGraphScreenPoint Screen)
				{
					const ImVec2 Position = NodeEditor::ScreenToCanvas(
						ImVec2(static_cast<float>(Screen.X), static_cast<float>(Screen.Y)));
					return EditorGraphCanvasPoint{ Position.x, Position.y };
				});
			QueueNodeSearch(*State, Session, std::nullopt,
				GraphCanvasDetail::ToEditorGraphPosition(CanvasCenter));
		}
		for (const auto& Node : State->History.Graph().Nodes)
		{
			const uintptr_t NodeHandle = RegisterHandle(Node.ID);
			if (!NodeHandle)
			{
				State->Error = "Graph canvas identity handle limit reached";
				continue;
			}
			const NodeEditor::NodeId CanvasNode(NodeHandle);
			const bool IsRerouteNode = IsEditorGraphRerouteType(Node.TypeKey);
			if (IsRerouteNode)
			{
				NodeEditor::PushStyleColor(NodeEditor::StyleColor_NodeBg, ImVec4(0, 0, 0, 0));
				NodeEditor::PushStyleColor(NodeEditor::StyleColor_NodeBorder, ImVec4(0, 0, 0, 0));
				NodeEditor::PushStyleColor(NodeEditor::StyleColor_HovNodeBorder, ImVec4(0, 0, 0, 0));
				NodeEditor::PushStyleColor(NodeEditor::StyleColor_SelNodeBorder, ImVec4(0, 0, 0, 0));
				NodeEditor::PushStyleVar(NodeEditor::StyleVar_NodePadding, ImVec4(0, 0, 0, 0));
				NodeEditor::PushStyleVar(NodeEditor::StyleVar_NodeBorderWidth, 0.0f);
			}
			if (State->NeedsCanvasSync)
			{
				const float Offset = IsRerouteNode ? GraphRerouteWidth * 0.5f : 0.0f;
				const float VerticalOffset = IsRerouteNode ? GraphRerouteHeight * 0.5f : 0.0f;
				NodeEditor::SetNodePosition(CanvasNode,
					ImVec2(static_cast<float>(Node.X) - Offset, static_cast<float>(Node.Y) - VerticalOffset));
			}
			NodeEditor::BeginNode(CanvasNode);
			EditorGraphCanvasNodePresentation Presentation;
			Presentation.NodeID = Node.ID;
			Presentation.IsReroute = IsRerouteNode;
			const std::string NodeLabel = ReadableNodeLabel(State->Schema, Node.TypeKey);
			if (IsRerouteNode)
			{
				const ImVec2 KnotNodeCursor = ImGui::GetCursorPos();
				const ImVec2 KnotNodeOrigin = ImGui::GetCursorScreenPos();
				const ImVec2 KnotCenter(KnotNodeOrigin.x + GraphRerouteWidth * 0.5f,
					KnotNodeOrigin.y + GraphRerouteHeight * 0.5f);
				Presentation.HiddenPinCount = 0;
				const auto InputPin = std::find_if(Node.Pins.begin(), Node.Pins.end(),
					[](const auto& Pin) { return Pin.Key == "in"; });
				const auto OutputPin = std::find_if(Node.Pins.begin(), Node.Pins.end(),
					[](const auto& Pin) { return Pin.Key == "out"; });
				if (InputPin != Node.Pins.end() && OutputPin != Node.Pins.end())
				{
					const auto DrawKnotPin = [&](const EditorGraphPin& Pin, float HitMinimumX,
						std::string_view DirectionLabel)
					{
						const uintptr_t PinHandle = RegisterHandle(Pin.ID);
						if (!PinHandle) return EditorGraphCanvasRect{};
						const bool IsInput = Pin.Direction == EditorGraphPinDirection::Input;
						const float HitWidth = (GraphRerouteWidth - 8.0f) * 0.5f;
						const auto DirectionIt = RerouteDirections.find(Pin.ID);
						const ImVec2 Direction = DirectionIt == RerouteDirections.end()
							? (IsInput ? ImVec2(-1.0f, 0.0f) : ImVec2(1.0f, 0.0f)) : DirectionIt->second;
						const EditorGraphCanvasPoint LinkDirection{ Direction.x, Direction.y };
						NodeEditor::PushStyleVar(IsInput ? NodeEditor::StyleVar_TargetDirection : NodeEditor::StyleVar_SourceDirection,
							Direction);
						NodeEditor::BeginPin(NodeEditor::PinId(PinHandle), IsInput
							? NodeEditor::PinKind::Input : NodeEditor::PinKind::Output);
						ImGui::SetCursorPos(ImVec2(KnotNodeCursor.x + HitMinimumX, KnotNodeCursor.y));
						ImGui::Dummy(ImVec2(HitWidth, GraphRerouteHeight));
						const ImVec2 HitMinimum = ImGui::GetItemRectMin();
						const ImVec2 HitMaximum = ImGui::GetItemRectMax();
						// BeginPin adds a zero-sized item before this custom hit region. The
						// group's default bounds would therefore span both direction halves;
						// publish the precise region so the output pin cannot mask the input.
						NodeEditor::PinRect(HitMinimum, HitMaximum);
						NodeEditor::PinPivotRect(KnotCenter, KnotCenter);
						CurrentPinHitRegions.push_back({ Node.ID, Pin.ID,
							{ HitMinimum.x, HitMinimum.y },
							{ HitMaximum.x, HitMaximum.y } });
						if (State->CapturePresentation)
						{
							const ImVec2 Screen = NodeEditor::CanvasToScreen(KnotCenter);
						State->PinScreenPositions.insert_or_assign(Pin.ID, EditorGraphScreenPoint{ Screen.x, Screen.y });
						}
						const std::string Tooltip = std::string(DirectionLabel) + " · " + PinTypeLabel(Pin.Type) + " · " +
							std::to_string(ConnectionCount(Pin.ID)) + " connection(s)";
						if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", Tooltip.c_str());
						NodeEditor::EndPin();
						NodeEditor::PopStyleVar();
						EditorGraphCanvasPinPresentation PinPresentation;
						PinPresentation.PinID = Pin.ID;
						PinPresentation.Direction = Pin.Direction;
						PinPresentation.Connected = ConnectionCount(Pin.ID) != 0;
						PinPresentation.LinkDirection = LinkDirection;
						PinPresentation.Marker = GraphCanvasDetail::MakePinMarkerGeometry(
							{ KnotCenter.x, KnotCenter.y }, 8.0, 8.0);
						PinPresentation.HitBounds = EditorGraphCanvasRect{
							{ HitMinimum.x, HitMinimum.y }, { HitMaximum.x, HitMaximum.y } };
						if (State->CapturePresentation) Presentation.Pins.push_back(PinPresentation);
						PinAnchorCanvasPositions.push_back({ Node.ID, Pin.ID,
							{ KnotCenter.x, KnotCenter.y } });
						return *PinPresentation.HitBounds;
					};
					const float HitWidth = (GraphRerouteWidth - 8.0f) * 0.5f;
					const EditorGraphCanvasRect InputHit = DrawKnotPin(*InputPin, 0.0f, "Input");
					const EditorGraphCanvasRect OutputHit = DrawKnotPin(*OutputPin,
						GraphRerouteWidth - HitWidth, "Output");
					ImGui::SetCursorPos(KnotNodeCursor);
					ImGui::Dummy(ImVec2(GraphRerouteWidth, GraphRerouteHeight));
					const bool Connected = ConnectionCount(InputPin->ID) || ConnectionCount(OutputPin->ID);
					const ImU32 KnotColor = ImGui::GetColorU32(Connected ? ImGuiCol_Text : ImGuiCol_TextDisabled);
					auto* DrawList = ImGui::GetWindowDrawList();
					DrawList->AddCircleFilled(KnotCenter, 4.0f, KnotColor, 16);
					if (NodeEditor::IsNodeSelected(CanvasNode))
						DrawList->AddCircle(KnotCenter, 6.0f, ImGui::GetColorU32(ImGuiCol_HeaderActive), 16, 1.5f);
					else if (ImGui::IsItemHovered())
						DrawList->AddCircle(KnotCenter, 6.0f, ImGui::GetColorU32(ImGuiCol_HeaderHovered), 16, 1.5f);
					Presentation.Position = { Node.X - GraphRerouteWidth * 0.5, Node.Y - GraphRerouteHeight * 0.5 };
					Presentation.Size = { GraphRerouteWidth, GraphRerouteHeight };
					Presentation.Zoom = NodeEditor::GetCurrentZoom();
					Presentation.InputColumnWidth = 0.0;
					Presentation.OutputColumnWidth = 0.0;
					(void)InputHit;
					(void)OutputHit;
				}
				NodeEditor::EndNode();
				const ImVec2 NodeCanvasPosition = NodeEditor::GetNodePosition(CanvasNode);
				const ImVec2 NodeCanvasSize = NodeEditor::GetNodeSize(CanvasNode);
				CurrentNodeCanvasPositions.emplace(Node.ID,
					EditorGraphCanvasPoint{ NodeCanvasPosition.x, NodeCanvasPosition.y });
				CurrentNodeCanvasSizes.emplace(Node.ID,
					EditorGraphCanvasPoint{ NodeCanvasSize.x, NodeCanvasSize.y });
				Presentation.Position = { NodeCanvasPosition.x, NodeCanvasPosition.y };
				Presentation.Size = { NodeCanvasSize.x, NodeCanvasSize.y };
				if (State->CapturePresentation) State->Presentation.push_back(std::move(Presentation));
				NodeEditor::PopStyleVar(2);
				NodeEditor::PopStyleColor(4);
				continue;
			}
			const std::string HeaderDisplay = FitGraphPresentationText(NodeLabel, 420.0f);
			ImGui::TextUnformatted(HeaderDisplay.c_str());
			if (HeaderDisplay != NodeLabel && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", NodeLabel.c_str());
			ImGui::SameLine();
			const bool NodeConnected = IsEditorGraphNodeConnected(State->History.Graph(), Node.ID);
			size_t HiddenCount = 0;
			for (const auto& Pin : Node.Pins)
				if (NodeConnected && State->HiddenPins.contains(Pin.ID) && ConnectionCount(Pin.ID) == 0)
					++HiddenCount;
			Presentation.HiddenPinCount = HiddenCount;
			const std::string VisibilityLabel = HiddenCount ? "Pins +" + std::to_string(HiddenCount) : "Pins";
		const std::string PinsButtonLabel = VisibilityLabel + "##" + Node.ID.ToString();
		const ImGuiID PinsButtonID = ImGui::GetID(PinsButtonLabel.c_str());
		const bool PinsButtonWasActive = ImGui::GetActiveID() == PinsButtonID;
		const bool PinsButtonActivated = ImGui::SmallButton(PinsButtonLabel.c_str());
		const ImVec2 PinsButtonMinimum = ImGui::GetItemRectMin();
		const ImVec2 PinsButtonMaximum = ImGui::GetItemRectMax();
		if (State->CapturePresentation)
		{
			Presentation.PinsButtonScreenBounds = ToScreenRect(PinsButtonMinimum, PinsButtonMaximum);
			Presentation.PinsButtonHovered = ImGui::IsItemHovered();
			Presentation.PinsButtonActivated = PinsButtonActivated;
		}
		if (PinsButtonActivated && Focused && !Input.WantTextInput && (!OtherInputOwner || PinsButtonWasActive) &&
			!PinVisibilityPopupOwnsInput && !ReconnectPopupOwnsInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup))
		{
			const auto Trigger = ToScreenRect(PinsButtonMinimum, PinsButtonMaximum);
			State->PinVisibilityPopup = PendingPinVisibilityPopup{ CanvasContext, Node.ID,
				MakePinVisibilityPopupID(CanvasContext, Node.ID), Trigger, true };
			State->PinVisibilityPopupPresentation.NodeID = Node.ID;
			State->PinVisibilityPopupPresentation.TriggerScreenBounds = Trigger;
			State->ScreenPinRelease = {};
			State->PinRelease = {};
			NodeEditor::EnableShortcuts(false);
		}
			const ImVec2 PinRowsOrigin = ImGui::GetCursorPos();
			struct PinRow final
			{
				const EditorGraphPin* Pin = nullptr;
				const EditorGraphPinDefinition* Definition = nullptr;
				std::string Label;
				float LabelWidth = 0.0f;
				float ControlWidth = 0.0f;
				bool Connected = false;
				bool ShowDefault = false;
			};
			std::vector<PinRow> Inputs;
			std::vector<PinRow> Outputs;
			float InputContentWidth = 0.0f;
			float OutputContentWidth = 0.0f;
			constexpr float MarkerSize = 14.0f;
			constexpr float MarkerGap = 8.0f;
			constexpr float SidePadding = 12.0f;
			constexpr float CenterGap = 18.0f;
			constexpr float MaxInputLabelWidth = 190.0f;
			constexpr float MaxOutputLabelWidth = 260.0f;
			const auto MeasureLabel = [](std::string_view Text, float Limit)
				{ return std::min(ImGui::CalcTextSize(Text.data(), Text.data() + Text.size()).x, Limit); };
			const auto* NodeDefinition = FindNodeDefinition(State->Schema, Node.TypeKey);
			if (!NodeDefinition) continue;
			if (!NodeDefinition->CustomDataLabel.empty())
			{
				std::array<char, 4097> Buffer{};
				std::copy_n(Node.CustomData.data(), std::min(Node.CustomData.size(), Buffer.size() - 1), Buffer.data());
				const std::string Widget = std::string(NodeDefinition->CustomDataLabel) + "##customData:" + Node.ID.ToString();
				ImGui::SetNextItemWidth(196.0f);
				const bool Changed = ImGui::InputText(Widget.c_str(), Buffer.data(), Buffer.size());
				PropertyWidgetHovered |= ImGui::IsItemHovered();
				EditorGraphPropertyEditEvent Event;
				Event.Activated = ImGui::IsItemActivated();
				Event.Changed = Changed;
				Event.Deactivated = ImGui::IsItemDeactivated();
				Event.NodeID = Node.ID;
				Event.CustomData = Buffer.data();
				Event.EditsNodeCustomData = true;
				PropertyEvents.push_back(std::move(Event));
			}
			for (const auto& PinDefinition : NodeDefinition->Pins)
			{
				const auto PinIt = std::find_if(Node.Pins.begin(), Node.Pins.end(), [&PinDefinition](const auto& Candidate)
					{ return Candidate.Key == PinDefinition.Key; });
				if (PinIt == Node.Pins.end()) continue;
				const auto& Pin = *PinIt;
				const auto* Definition = &PinDefinition;
				const size_t Incidents = ConnectionCount(Pin.ID);
				const bool Connected = Incidents != 0;
				const bool Visible = !NodeConnected || Connected || Definition->Required || !Definition->Hideable ||
					!State->HiddenPins.contains(Pin.ID);
				if (!Visible) continue;
				PinRow Row;
				Row.Pin = &Pin;
				Row.Definition = Definition;
				Row.Connected = Connected;
				Row.ShowDefault = Pin.Direction == EditorGraphPinDirection::Input
					? Pin.Type != EditorGraphPinType::Execution && ShouldShowEditorGraphPinDefault(Pin, *Definition, Incidents)
					: Definition->DefaultControl == EditorGraphPinDefaultControl::Always;
				const std::string_view Label = Definition->Label.empty() ? std::string_view(Pin.Key) :
					std::string_view(Definition->Label);
				Row.Label = IsRerouteNode ? std::string(Label) :
					std::string(Label) + "  [" + PinTypeLabel(Pin.Type) + "]";
				Row.LabelWidth = MeasureLabel(Row.Label, Pin.Direction == EditorGraphPinDirection::Input
					? MaxInputLabelWidth : MaxOutputLabelWidth);
				if (Row.ShowDefault)
				{
					switch (Pin.Type)
					{
					case EditorGraphPinType::Float: Row.ControlWidth = 128.0f; break;
					case EditorGraphPinType::Vector3:
					case EditorGraphPinType::Color: Row.ControlWidth = 204.0f; break;
				case EditorGraphPinType::Boolean: Row.ControlWidth = ImGui::GetFrameHeight(); break;
				case EditorGraphPinType::String: Row.ControlWidth = 168.0f; break;
				case EditorGraphPinType::Execution: break;
				}
			}
			if (Pin.Direction == EditorGraphPinDirection::Input)
			{
				InputContentWidth = std::max(InputContentWidth, MarkerSize + MarkerGap + Row.LabelWidth +
					(Row.ShowDefault ? MarkerGap + Row.ControlWidth : 0.0f));
				Inputs.push_back(std::move(Row));
			}
			else
			{
				OutputContentWidth = std::max(OutputContentWidth, Row.LabelWidth + MarkerGap + MarkerSize +
					(Row.ShowDefault ? MarkerGap + Row.ControlWidth : 0.0f));
				Outputs.push_back(std::move(Row));
			}
			}
			const float TitleWidth = MeasureLabel(NodeLabel, 420.0f) + (HiddenCount ? 84.0f : 44.0f);
			const float InputColumnWidth = Inputs.empty() ? 0.0f : InputContentWidth;
			const float OutputColumnWidth = Outputs.empty() ? 0.0f : OutputContentWidth;
			const float ColumnsWidth = InputColumnWidth + OutputColumnWidth +
				(!Inputs.empty() && !Outputs.empty() ? CenterGap : 0.0f);
			const float NodeContentWidth = (std::max)({ 176.0f, TitleWidth + SidePadding * 2.0f,
				ColumnsWidth + SidePadding * 2.0f });
			Presentation.InputColumnWidth = InputColumnWidth;
			Presentation.OutputColumnWidth = OutputColumnWidth;
			const float RowHeight = (std::max)(ImGui::GetFrameHeight(), MarkerSize + 6.0f);
			const float RowSpacing = ImGui::GetStyle().ItemSpacing.y;
			const float RowsHeight = static_cast<float>(std::max(Inputs.size(), Outputs.size())) * (RowHeight + RowSpacing);
			const float LeftMarkerX = PinRowsOrigin.x + SidePadding;
			const float InputLabelX = LeftMarkerX + MarkerSize + MarkerGap;
			const float RightMarkerX = PinRowsOrigin.x + NodeContentWidth - SidePadding - MarkerSize;
			const auto DrawLabel = [](const std::string& Label, float X, float Y, float Width)
			{
				const std::string Display = FitGraphPresentationText(Label, Width);
				ImGui::SetCursorPos(ImVec2(X, Y));
				const ImVec2 Minimum = ImGui::GetCursorScreenPos();
				ImGui::PushClipRect(Minimum, ImVec2(Minimum.x + Width, Minimum.y + ImGui::GetFrameHeight()), true);
				ImGui::TextUnformatted(Display.c_str());
				ImGui::PopClipRect();
				if (ImGui::IsItemHovered() && Display != Label)
					ImGui::SetTooltip("%s", Label.c_str());
				return EditorGraphCanvasRect{
					{ Minimum.x, Minimum.y }, { Minimum.x + Width, Minimum.y + ImGui::GetFrameHeight() } };
			};
			const auto DrawDefaultControl = [&](const PinRow& Row, float X, float Y,
				EditorGraphCanvasPinPresentation& PinPresentation)
			{
				const auto& Pin = *Row.Pin;
				ImGui::SetCursorPos(ImVec2(X, Y));
				ImGui::SetNextItemWidth(Row.ControlWidth);
				EditorGraphValue Value = ReadPinValue(Pin);
				bool Changed = false;
				const std::string Widget = "##" + Pin.ID.ToString();
				if (Pin.Type == EditorGraphPinType::Float)
				{
					double Number = std::get<double>(Value);
					const auto& NumericEdit = Row.Definition->NumericEdit;
					const double Step = NumericEdit ? NumericEdit->Step : 0.1;
					const double FastStep = NumericEdit ? NumericEdit->FastStep : 1.0;
					Changed = ImGui::InputDouble(Widget.c_str(), &Number, Step, FastStep, "%.3f");
					if (Changed)
					{
						Number = NormalizeNumericEditValue(Number, std::get<double>(Value), NumericEdit);
						Value = Number;
					}
				}
				else if (Pin.Type == EditorGraphPinType::Vector3 || Pin.Type == EditorGraphPinType::Color)
				{
					auto Vector = std::get<EditorGraphVector3>(Value);
					std::array<double, 3> Components{ Vector.X, Vector.Y, Vector.Z };
					const std::array<double, 3> OriginalComponents = Components;
					Changed = ImGui::InputScalarN(Widget.c_str(), ImGuiDataType_Double, Components.data(),
						static_cast<int>(Components.size()), nullptr, nullptr, "%.3f");
					if (Changed)
					{
						if (const auto& NumericEdit = Row.Definition->NumericEdit)
						{
							if (std::any_of(Components.begin(), Components.end(),
								[](double Component) { return !std::isfinite(Component); }))
								Changed = false;
							else
							{
								for (size_t Component = 0; Component < Components.size(); ++Component)
									if (Components[Component] != OriginalComponents[Component])
										Components[Component] = NormalizeNumericEditValue(Components[Component],
											OriginalComponents[Component], NumericEdit);
								Changed = Components != OriginalComponents;
							}
						}
						if (Changed) Value = EditorGraphVector3{ Components[0], Components[1], Components[2] };
					}
				}
				else if (Pin.Type == EditorGraphPinType::Boolean)
				{
					bool Boolean = std::get<bool>(Value);
					Changed = ImGui::Checkbox(Widget.c_str(), &Boolean);
					if (Changed) Value = Boolean;
				}
				else if (Pin.Type == EditorGraphPinType::String)
				{
					std::array<char, 4097> Buffer{};
					const std::string& Text = std::get<std::string>(Value);
					std::copy_n(Text.data(), std::min(Text.size(), Buffer.size() - 1), Buffer.data());
					Changed = ImGui::InputText(Widget.c_str(), Buffer.data(), Buffer.size());
					if (Changed) Value = std::string(Buffer.data());
				}
				const bool Activated = ImGui::IsItemActivated();
				const bool Deactivated = ImGui::IsItemDeactivated();
				PropertyWidgetHovered |= ImGui::IsItemHovered();
				if (State->CapturePresentation)
				{
					const ImVec2 Minimum = ImGui::GetItemRectMin();
					const ImVec2 Maximum = ImGui::GetItemRectMax();
					PinPresentation.PropertyControl = EditorGraphCanvasRect{
						{ Minimum.x, Minimum.y }, { Maximum.x, Maximum.y } };
				}
				PropertyEvents.push_back({ Pin.ID, std::move(Value), Activated, Changed, Deactivated });
			};
			const auto DrawRow = [&](const PinRow& Row, size_t Index)
			{
				const auto& Pin = *Row.Pin;
				const bool IsInput = Pin.Direction == EditorGraphPinDirection::Input;
				const float Y = PinRowsOrigin.y + static_cast<float>(Index) * (RowHeight + RowSpacing);
				const float MarkerX = IsInput ? LeftMarkerX : RightMarkerX;
				const uintptr_t PinHandle = RegisterHandle(Pin.ID);
				if (!PinHandle) return;
				const std::string Direction = IsInput ? "Input" : "Output";
				const std::string Tooltip = (Row.Definition->Label.empty() ? Pin.Key : Row.Definition->Label) +
					" (" + Pin.Key + ") · " + Direction + " · " + PinTypeLabel(Pin.Type) + " · " +
					std::to_string(ConnectionCount(Pin.ID)) + " connection(s)";
				ImGui::SetCursorPos(ImVec2(MarkerX, Y + (RowHeight - ImGui::GetFrameHeight()) * 0.5f));
				NodeEditor::BeginPin(NodeEditor::PinId(PinHandle), IsInput
					? NodeEditor::PinKind::Input : NodeEditor::PinKind::Output);
				const auto Marker = DrawGraphPinMarker(Pin, Row.Connected, Tooltip);
				NodeEditor::EndPin();
				if (State->CapturePresentation)
				{
					const ImVec2 Minimum = NodeEditor::CanvasToScreen(ImVec2(
						static_cast<float>(Marker.Minimum.X), static_cast<float>(Marker.Minimum.Y)));
					const ImVec2 Maximum = NodeEditor::CanvasToScreen(ImVec2(
						static_cast<float>(Marker.Maximum.X), static_cast<float>(Marker.Maximum.Y)));
					State->PinScreenPositions.insert_or_assign(Pin.ID, EditorGraphScreenPoint{
						(Minimum.x + Maximum.x) * 0.5f, (Minimum.y + Maximum.y) * 0.5f });
				}
				CurrentPinHitRegions.push_back({ Node.ID, Pin.ID,
					{ Marker.Minimum.X, Marker.Minimum.Y },
					{ Marker.Maximum.X, Marker.Maximum.Y } });
				if (std::isfinite(Marker.Anchor.X) && std::isfinite(Marker.Anchor.Y))
					PinAnchorCanvasPositions.push_back({ Node.ID, Pin.ID, Marker.Anchor });
				EditorGraphCanvasPinPresentation PinPresentation;
				PinPresentation.PinID = Pin.ID;
				PinPresentation.Direction = Pin.Direction;
				PinPresentation.Connected = Row.Connected;
				PinPresentation.Marker = Marker;
				PinPresentation.HitBounds = EditorGraphCanvasRect{
					{ Marker.Minimum.X, Marker.Minimum.Y }, { Marker.Maximum.X, Marker.Maximum.Y } };
				if (IsInput)
				{
					const float AvailableLabelWidth = Row.ShowDefault
						? (std::max)(Row.LabelWidth, InputContentWidth - MarkerSize - MarkerGap - MarkerGap - Row.ControlWidth)
						: Row.LabelWidth;
					PinPresentation.Label = DrawLabel(Row.Label, InputLabelX,
						Y + (RowHeight - ImGui::GetFrameHeight()) * 0.5f, AvailableLabelWidth);
					if (Row.ShowDefault)
					{
						const float ControlX = InputLabelX + AvailableLabelWidth + MarkerGap;
						DrawDefaultControl(Row, ControlX, Y, PinPresentation);
					}
				}
				else
				{
					const float ControlX = RightMarkerX - MarkerGap - Row.ControlWidth;
					const float LabelX = Row.ShowDefault ? ControlX - MarkerGap - Row.LabelWidth :
						RightMarkerX - MarkerGap - Row.LabelWidth;
					PinPresentation.Label = DrawLabel(Row.Label, LabelX,
						Y + (RowHeight - ImGui::GetFrameHeight()) * 0.5f, Row.LabelWidth);
					if (Row.ShowDefault) DrawDefaultControl(Row, ControlX, Y, PinPresentation);
				}
				if (State->CapturePresentation) Presentation.Pins.push_back(std::move(PinPresentation));
			};
			for (size_t Index = 0; Index < Inputs.size(); ++Index) DrawRow(Inputs[Index], Index);
			for (size_t Index = 0; Index < Outputs.size(); ++Index)
				DrawRow(Outputs[Index], Index);
			ImGui::SetCursorPos(PinRowsOrigin);
			ImGui::Dummy(ImVec2(NodeContentWidth, RowsHeight));
			NodeEditor::EndNode();
			const ImVec2 NodeCanvasPosition = NodeEditor::GetNodePosition(CanvasNode);
			const ImVec2 NodeCanvasSize = NodeEditor::GetNodeSize(CanvasNode);
			CurrentNodeCanvasPositions.emplace(Node.ID,
				EditorGraphCanvasPoint{ NodeCanvasPosition.x, NodeCanvasPosition.y });
			CurrentNodeCanvasSizes.emplace(Node.ID,
				EditorGraphCanvasPoint{ NodeCanvasSize.x, NodeCanvasSize.y });
			if (State->CapturePresentation)
			{
				const ImVec2 Position = NodeCanvasPosition;
				const ImVec2 ScreenSize = NodeEditor::GetNodeSize(CanvasNode);
				const float Zoom = NodeEditor::GetCurrentZoom();
				Presentation.Position = { Position.x, Position.y };
				Presentation.Size = { ScreenSize.x, ScreenSize.y };
				Presentation.Zoom = Zoom;
				State->Presentation.push_back(std::move(Presentation));
			}
		}
		// Decide whether an R press can take over the native create gesture before
		// QueryNewLink/QueryNewNode consumes that frame's request. R over a node or
		// pin must leave the canvas request path untouched. The geometry collected
		// above is from this canvas traversal and uses canvas-local coordinates.
		const ImVec2 RouteKeyCanvasPointer = NodeEditor::ScreenToCanvas(ScreenMousePositionAtFrameStart);
		const ImVec2 CanvasScreenMaximumForRouteKey(CanvasScreenOrigin.x + CanvasScreenSize.x,
			CanvasScreenOrigin.y + CanvasScreenSize.y);
		// ImGui's mouse position is canvas-local between Begin() and End(). The
		// clip rectangle here is screen-space, so use the screen position captured
		// before Begin() instead of asking IsMouseHoveringRect to compare mixed
		// coordinate spaces.
		const bool RouteKeyPointerInsideCanvas = ScreenMousePositionAtFrameStart.x >= CanvasScreenOrigin.x &&
			ScreenMousePositionAtFrameStart.y >= CanvasScreenOrigin.y &&
			ScreenMousePositionAtFrameStart.x <= CanvasScreenMaximumForRouteKey.x &&
			ScreenMousePositionAtFrameStart.y <= CanvasScreenMaximumForRouteKey.y;
		bool RouteKeyOverNode = false;
		for (const auto& [NodeID, Position] : CurrentNodeCanvasPositions)
			if (const auto Size = CurrentNodeCanvasSizes.find(NodeID); Size != CurrentNodeCanvasSizes.end() &&
				RouteKeyCanvasPointer.x >= Position.X && RouteKeyCanvasPointer.y >= Position.Y &&
				RouteKeyCanvasPointer.x <= Position.X + Size->second.X &&
				RouteKeyCanvasPointer.y <= Position.Y + Size->second.Y)
			{
				RouteKeyOverNode = true;
				break;
			}
		const bool RouteKeyOverPin = std::any_of(CurrentPinHitRegions.begin(), CurrentPinHitRegions.end(),
			[&](const auto& Region)
			{
				return RouteKeyCanvasPointer.x >= Region.Minimum.X && RouteKeyCanvasPointer.y >= Region.Minimum.Y &&
					RouteKeyCanvasPointer.x <= Region.Maximum.X && RouteKeyCanvasPointer.y <= Region.Maximum.Y;
			});
		const bool WireRouteBackgroundKeyCandidate = WireRouteKeyCandidate &&
			ImGui::IsMouseDragging(ImGuiMouseButton_Left) && RouteKeyPointerInsideCanvas &&
			!RouteKeyOverNode && !RouteKeyOverPin;
		const bool WireRouteTakesBackgroundRequest = State->WireRoute.has_value() ||
			WireRouteBackgroundKeyCandidate;
		for (const auto& Connection : State->History.Graph().Connections)
		{
			// Do not submit captured links to the canvas while their loose ends are moving.
			// This removes both their original curves and their native link hit targets.
			if (MovingConnectionIDs.contains(Connection.ID)) continue;
			const uintptr_t LinkHandle = RegisterHandle(Connection.ID);
			const uintptr_t OutputHandle = RegisterHandle(Connection.OutputPin);
			const uintptr_t InputHandle = RegisterHandle(Connection.InputPin);
			if (LinkHandle && OutputHandle && InputHandle)
			{
				const bool IsMoving = State->PinMove && std::any_of(State->PinMove->CapturedConnections.begin(),
					State->PinMove->CapturedConnections.end(), [&Connection](const auto& Captured)
						{ return Captured.ID == Connection.ID; });
				NodeEditor::Link(NodeEditor::LinkId(LinkHandle), NodeEditor::PinId(OutputHandle), NodeEditor::PinId(InputHandle),
					IsMoving ? ImVec4(1.0f, 0.73f, 0.20f, 1.0f) : ImVec4(1.0f, 1.0f, 1.0f, 1.0f),
					IsMoving ? 3.0f : 1.0f);
			}
		}
		if (!State->PendingSelectionNodeIDs.empty())
		{
			NodeEditor::ClearSelection();
			for (const auto NodeID : State->PendingSelectionNodeIDs)
				if (const auto Handle = State->Handles.find(NodeID); Handle != State->Handles.end())
					NodeEditor::SelectNode(NodeEditor::NodeId(Handle->second), true);
			State->PendingSelectionNodeIDs.clear();
		}

		std::optional<std::pair<PulseForge::UUID, PulseForge::UUID>> CreatedLink;
		const bool BlockCanvasRequests = CtrlPinMovePressCandidate || PinVisibilityPopupOwnsInput || ReconnectPopupOwnsInput || State->PinMove.has_value() ||
			State->SuppressCanvasInputUntilRelease ||
			State->PinVisibilityPopup.has_value() || State->ReconnectPopup.has_value() || State->WireRoute.has_value() ||
			State->RouteSearchNodePlacement.has_value() ||
			State->WireRouteOwnsNativeCreateThroughRelease ||
			ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
		const bool CancelNativeCreateRequest = CtrlPinMovePressCandidate || State->PinMove.has_value() ||
			State->SuppressCanvasInputUntilRelease || State->WireRoute.has_value() ||
			State->WireRouteOwnsNativeCreateThroughRelease;
		const bool RouteOwnsNativeGesture = State->WireRoute.has_value();
		const bool ObserveRouteRequests = RouteOwnsNativeGesture || WireRouteTakesBackgroundRequest;
		std::optional<EditorGraphCanvasLinkRequest> QueriedNativeLink;
		const auto CreateRequest = GraphCanvasDetail::ProcessEditorGraphCanvasCreateRequestFrame(
			[State] { return NodeEditor::BeginCreate(State->WireRoute ? ImVec4(0, 0, 0, 0) : ImVec4(1, 1, 1, 1),
				State->WireRoute ? 0.0f : 1.0f); },
			[] { NodeEditor::EndCreate(); },
			[State, BlockCanvasRequests, CancelNativeCreateRequest, RouteOwnsNativeGesture,
				&QueriedNativeLink]() -> std::optional<EditorGraphCanvasLinkRequest>
			{
				NodeEditor::PinId StartPin;
				NodeEditor::PinId EndPin;
				if (BlockCanvasRequests && !RouteOwnsNativeGesture)
				{
					// Query once so a native preview left by the original press can be
					// explicitly rejected. EndCreate balances any Suspend performed by
					// QueryNewLink. This prevents it resurfacing after cancel/focus loss.
					if (CancelNativeCreateRequest && NodeEditor::QueryNewLink(&StartPin, &EndPin))
						NodeEditor::RejectNewItem();
					return std::nullopt;
				}
				if (!NodeEditor::QueryNewLink(&StartPin, &EndPin)) return std::nullopt;
				QueriedNativeLink = EditorGraphCanvasLinkRequest{ StartPin.Get(), EndPin.Get() };
				return QueriedNativeLink;
			},
			[State](const EditorGraphCanvasLinkRequest& Request)
			{
				const auto Start = State->Identities.find(Request.StartPin);
				const auto End = State->Identities.find(Request.EndPin);
				if (Start == State->Identities.end() || End == State->Identities.end())
					return EditorGraphConnectionDecision{ false, "The dragged pin no longer exists", {}, {} };
				if (State->WireRoute)
				{
					auto& Route = *State->WireRoute;
					const PulseForge::UUID Target = Route.Direction == EditorGraphPinDirection::Output ?
						End->second : Start->second;
					if (Route.PreviewTarget != Target || Route.PreviewGraphRevision != State->History.GraphRevision() ||
						Route.PreviewSchemaRevision != State->SchemaRevision || Route.PreviewKnots != Route.Knots)
					{
						Route.PreviewTarget = Target;
						Route.PreviewGraphRevision = State->History.GraphRevision();
						Route.PreviewSchemaRevision = State->SchemaRevision;
						Route.PreviewKnots = Route.Knots;
						Route.PreviewDecision = CanCreateEditorGraphWireRoute(State->History.Graph(), State->Schema,
							Route.SourcePin, Route.Knots, Target, nullptr, nullptr, nullptr, &State->History);
					}
					const auto& Decision = Route.PreviewDecision;
					return EditorGraphConnectionDecision{ Decision.Allowed, Decision.Reason,
						Route.Direction == EditorGraphPinDirection::Output ? Start->second : End->second,
						Route.Direction == EditorGraphPinDirection::Output ? End->second : Start->second,
						Decision.DisplacedConnectionIDs };
				}
				return CanConnectEditorGraphPins(State->History.Graph(), State->Schema, Start->second, End->second);
			},
			[State] { if (State->WireRoute) { NodeEditor::RejectNewItem(); return false; } return NodeEditor::AcceptNewItem(); },
			[] { NodeEditor::RejectNewItem(); },
			[BlockCanvasRequests, CancelNativeCreateRequest, RouteOwnsNativeGesture]() -> std::optional<uintptr_t>
			{
				NodeEditor::PinId SourcePin;
				if (BlockCanvasRequests && !RouteOwnsNativeGesture)
				{
					if (CancelNativeCreateRequest && NodeEditor::QueryNewNode(&SourcePin))
						NodeEditor::RejectNewItem();
					return std::nullopt;
				}
				if (!NodeEditor::QueryNewNode(&SourcePin)) return std::nullopt;
				return SourcePin.Get();
			},
			[State](uintptr_t SourceHandle)
			{
				const auto Identity = State->Identities.find(SourceHandle);
				if (Identity == State->Identities.end()) return false;
				for (const auto& Node : State->History.Graph().Nodes)
					if (std::any_of(Node.Pins.begin(), Node.Pins.end(), [&Identity](const auto& Pin)
						{ return Pin.ID == Identity->second; })) return true;
				return false;
			},
			[RouteOwnsNativeGesture, WireRouteTakesBackgroundRequest]()
			{
				if (RouteOwnsNativeGesture || WireRouteTakesBackgroundRequest)
				{
					NodeEditor::RejectNewItem();
					return false;
				}
				return NodeEditor::AcceptNewItem();
			},
			[] { NodeEditor::RejectNewItem(); }, ObserveRouteRequests,
			RouteOwnsNativeGesture || WireRouteBackgroundKeyCandidate);
		if (State->EmbeddedTimeline && CreateRequest.SawLinkRequest)
		{
			State->LastLinkRequestSaw = true;
			State->LastLinkRequestAllowed = CreateRequest.LinkDecision.Allowed;
			State->LastLinkRequestAccepted = CreateRequest.AcceptedLink;
			State->LastLinkRequestReason = CreateRequest.LinkDecision.Reason;
		}
		if (CreateRequest.SawLinkRequest) State->Error = CreateRequest.LinkDecision.Reason;
		if (CreateRequest.AcceptedLink)
			CreatedLink = std::pair{ CreateRequest.LinkDecision.OutputPin, CreateRequest.LinkDecision.InputPin };
		if (CreateRequest.SawNodeRequest && State->PinRelease.Valid && State->PinRelease.SourcePin.IsNil())
		{
			if (const auto Identity = State->Identities.find(CreateRequest.SourcePin); Identity != State->Identities.end())
				State->PinRelease.SourcePin = Identity->second;
			else
			{
				State->Error = "The source pin for node creation is no longer available";
				State->ScreenPinRelease = {};
				State->PinRelease = {};
			}
		}
		if (CreateRequest.SawLinkRequest)
		{
			State->ScreenPinRelease = {};
			State->PinRelease = {};
		}
		if (CreateRequest.SawNodeRequest && !CreateRequest.AcceptedNode && CreateRequest.SourcePin != 0 &&
			!State->Identities.contains(CreateRequest.SourcePin))
		{
			State->Error = "The source pin for node creation is no longer available";
			State->ScreenPinRelease = {};
			State->PinRelease = {};
		}
		std::optional<PulseForge::UUID> AcceptedNodeSource;
		std::optional<EditorGraphVector3> AcceptedNodePlacement;
		if (CreateRequest.AcceptedNode)
		{
			if (const auto Identity = State->Identities.find(CreateRequest.SourcePin); Identity != State->Identities.end())
			{
				const auto CapturedPlacement = GraphCanvasDetail::ConsumePinRelease(
					State->PinRelease, CanvasContext, Identity->second);
				if (CapturedPlacement && std::isfinite(CapturedPlacement->Position.X) &&
					std::isfinite(CapturedPlacement->Position.Y))
				{
					AcceptedNodeSource = Identity->second;
					AcceptedNodePlacement = GraphCanvasDetail::ToEditorGraphPosition(CapturedPlacement->Position);
				}
				else State->Error = "The pin-drop release point is unavailable for this graph session";
			}
			else State->Error = "The source pin for node creation is no longer available";
			State->ScreenPinRelease = {};
			State->PinRelease = {};
		}


		struct CompletedWireRoute final
		{
			PendingWireRoute Draft;
			std::optional<PulseForge::UUID> EndPin;
			EditorGraphVector3 DropPoint;
			EditorGraphScreenPoint DropScreen;
			bool OpenSearch = false;
		};
		std::optional<CompletedWireRoute> RouteCommit;
		bool WireRouteGestureEnded = false;

		std::vector<PulseForge::UUID> DeletedLinks;
		std::vector<PulseForge::UUID> DeletedNodes;
		if (!BlockCanvasRequests)
		{
			const std::vector<PulseForge::UUID> SelectionAtDelete = CaptureSelectedNodeIDs();
			std::optional<std::string> SelectionDeleteError;
			if (!SelectionAtDelete.empty())
				if (auto CanDelete = CanDeleteEditorGraphNodes(State->History.Graph(), State->Schema, SelectionAtDelete);
					!CanDelete) SelectionDeleteError = CanDelete.error();
			NodeEditor::BeginDelete();
			NodeEditor::LinkId DeletedLink;
			while (NodeEditor::QueryDeletedLink(&DeletedLink))
			{
				if (auto It = State->Identities.find(DeletedLink.Get()); It != State->Identities.end())
				{
					if (SelectionDeleteError)
					{
						// Reject links reported as part of a protected-node selection too. Otherwise
						// the output could remain while its incident wires disappear for one frame.
						State->Error = *SelectionDeleteError;
						NodeEditor::RejectDeletedItem();
					}
					else
					{
						DeletedLinks.push_back(It->second);
						NodeEditor::AcceptDeletedItem();
					}
				}
				else NodeEditor::RejectDeletedItem();
			}
			NodeEditor::NodeId DeletedNode;
			while (NodeEditor::QueryDeletedNode(&DeletedNode))
			{
				if (auto It = State->Identities.find(DeletedNode.Get()); It != State->Identities.end())
				{
					std::vector<PulseForge::UUID> DeleteCandidate = SelectionAtDelete;
					if (std::find(DeleteCandidate.begin(), DeleteCandidate.end(), It->second) == DeleteCandidate.end())
						DeleteCandidate.push_back(It->second);
					auto CanDelete = SelectionDeleteError
						? std::expected<void, std::string>(std::unexpected(*SelectionDeleteError))
						: CanDeleteEditorGraphNodes(State->History.Graph(), State->Schema, DeleteCandidate);
					if (!CanDelete)
					{
						State->Error = CanDelete.error();
						NodeEditor::RejectDeletedItem();
					}
					else
					{
						DeletedNodes.push_back(It->second);
						NodeEditor::AcceptDeletedItem();
					}
				}
				else NodeEditor::RejectDeletedItem();
			}
			NodeEditor::EndDelete();
		}

		bool GraphChanged = false;
		if (CreatedLink)
		{
			auto Result = ConnectEditorGraphPins(State->History, State->Schema,
				CreatedLink->first, CreatedLink->second);
			if (!Result) State->Error = Result.error();
			else GraphChanged = true;
		}
		if (!DeletedNodes.empty() || !DeletedLinks.empty())
		{
			const std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> Nodes(DeletedNodes.begin(), DeletedNodes.end());
			const std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> Links(DeletedLinks.begin(), DeletedLinks.end());
			const EditorGraph Before = State->History.Graph();
			std::string Error;
			const bool Changed = State->History.Execute(State->Schema, [&Nodes, &Links](EditorGraph& Graph) -> std::expected<void, std::string>
			{
				std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> RemovedPins;
				Graph.Nodes.erase(std::remove_if(Graph.Nodes.begin(), Graph.Nodes.end(), [&Nodes, &RemovedPins](const auto& Node)
					{ if (!Nodes.contains(Node.ID)) return false; for (const auto& Pin : Node.Pins) RemovedPins.insert(Pin.ID); return true; }), Graph.Nodes.end());
				Graph.Connections.erase(std::remove_if(Graph.Connections.begin(), Graph.Connections.end(), [&Links, &RemovedPins](const auto& Link)
					{ return Links.contains(Link.ID) || RemovedPins.contains(Link.OutputPin) || RemovedPins.contains(Link.InputPin); }), Graph.Connections.end());
				return {};
			}, Error);
			if (!Changed) State->Error = std::move(Error);
			else GraphChanged |= State->History.Graph() != Before;
		}
		if (GraphChanged)
		{
			State->Error.clear();
			ReconcileDirtyState(*State, m_Documents, Session);
		}

		if (State->NeedsCanvasSync) State->NeedsCanvasSync = false;
		std::vector<std::pair<PulseForge::UUID, EditorGraphVector3>> Positions;
		for (const auto& Node : State->History.Graph().Nodes)
		{
			const auto It = State->Handles.find(Node.ID);
			if (It == State->Handles.end()) continue;
			const auto Position = NodeEditor::GetNodePosition(NodeEditor::NodeId(It->second));
			const double RerouteOffsetX = IsEditorGraphRerouteType(Node.TypeKey) ? GraphRerouteWidth * 0.5 : 0.0;
			const double RerouteOffsetY = IsEditorGraphRerouteType(Node.TypeKey) ? GraphRerouteHeight * 0.5 : 0.0;
			const double CanvasX = std::floor(Node.X - RerouteOffsetX);
			const double CanvasY = std::floor(Node.Y - RerouteOffsetY);
			if (std::isfinite(Position.x) && std::isfinite(Position.y) &&
				(std::abs(static_cast<double>(Position.x) - CanvasX) > 0.01 ||
					std::abs(static_cast<double>(Position.y) - CanvasY) > 0.01))
				Positions.emplace_back(Node.ID, EditorGraphVector3{ Position.x + RerouteOffsetX,
					Position.y + RerouteOffsetY, 0.0 });
		}
		if (!Positions.empty())
		{
			const EditorGraph BeforeMove = State->History.Graph();
			if (!State->History.HasOpenTransaction())
			{
				(void)State->History.BeginTransaction();
				State->NodeMoveTransaction = true;
			}
			auto Moved = MoveEditorGraphNodes(State->History, State->Schema, Positions);
			if (!Moved) State->Error = Moved.error();
			else if (State->History.Graph() != BeforeMove)
				ReconcileDirtyState(*State, m_Documents, Session);
		}
		if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && State->NodeMoveTransaction && State->History.HasOpenTransaction())
		{
			std::string Error;
			if (!State->History.CommitTransaction(State->Schema, Error)) State->Error = std::move(Error);
			ReconcileDirtyState(*State, m_Documents, Session, false);
			State->NodeMoveTransaction = false;
		}

		if (AcceptedNodeSource && AcceptedNodePlacement)
		{
			QueueNodeSearch(*State, Session, AcceptedNodeSource, *AcceptedNodePlacement);
			SearchPopupActive = true;
		}

		bool BackgroundSearchRequested = false;
		std::optional<PendingPinMove> BeginPinMoveSelection;
		NodeEditor::LinkId RequestedReconnectLink;
		const bool LinkContextRequested = Focused && !Input.WantTextInput && !OtherInputOwner &&
			!SearchPopupActive && !State->PinVisibilityPopup && !State->ReconnectPopup && !State->PinMove &&
			!State->SuppressCanvasInputUntilRelease &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
			NodeEditor::ShowLinkContextMenu(&RequestedReconnectLink);
		if (State->CapturePresentation)
			State->ReconnectPopupPresentation.LinkContextRequestSeen = LinkContextRequested;
		if (LinkContextRequested)
		{
			const auto LinkIdentity = State->Identities.find(RequestedReconnectLink.Get());
			NodeEditor::PinId CanvasOutput;
			NodeEditor::PinId CanvasInput;
			if (LinkIdentity == State->Identities.end() ||
				!NodeEditor::GetLinkPins(RequestedReconnectLink, &CanvasOutput, &CanvasInput))
				State->Error = "The selected canvas connection is no longer available";
			else
			{
				const auto Connection = FindLiveConnection(LinkIdentity->second);
				const auto OutputIdentity = State->Identities.find(CanvasOutput.Get());
				const auto InputIdentity = State->Identities.find(CanvasInput.Get());
				if (Connection == State->History.Graph().Connections.end() ||
					OutputIdentity == State->Identities.end() || InputIdentity == State->Identities.end() ||
					Connection->OutputPin != OutputIdentity->second || Connection->InputPin != InputIdentity->second)
					State->Error = "The selected canvas wire no longer matches the graph connection";
				else
				{
					State->ReconnectPopup = PendingReconnectPopup{
						CanvasContext, Connection->ID, Connection->OutputPin, Connection->InputPin,
						MakeReconnectPopupID(CanvasContext, Connection->ID),
						{ ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y } };
					State->Error.clear();
				}
			}
		}
		NodeEditor::Suspend();
		if (Focused && !Input.WantTextInput && !SearchPopupActive && !OtherInputOwner && !State->PinMove &&
			!State->SuppressCanvasInputUntilRelease &&
			!State->PinVisibilityPopup && !State->ReconnectPopup && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup))
			BackgroundSearchRequested = NodeEditor::ShowBackgroundContextMenu();
		if (State->PinVisibilityPopup)
		{
			auto& Request = *State->PinVisibilityPopup;
			const bool ContextValid = ContextMatches(Request.Context) &&
				std::any_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
					[&Request](const auto& Node) { return Node.ID == Request.NodeID; });
			State->PinVisibilityPopupPresentation.NodeID = Request.NodeID;
			State->PinVisibilityPopupPresentation.TriggerScreenBounds = Request.TriggerScreenBounds;
			State->PinVisibilityPopupPresentation.ContextValid = ContextValid;
			if (Request.OpenRequested)
			{
				if (ContextValid)
				{
					// Suspend restored screen-space mouse input. Open once here, after node traversal,
					// so ImGui anchors and hit-tests this popup in the owning host's screen space.
					ImGui::OpenPopup(Request.PopupID.c_str());
					State->PinVisibilityPopupPresentation.OpenSubmitted = true;
				}
				Request.OpenRequested = false;
			}
			constexpr ImGuiWindowFlags PinPopupFlags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
			const bool PopupVisible = ImGui::BeginPopup(Request.PopupID.c_str(), PinPopupFlags);
			State->PinVisibilityPopupPresentation.PopupVisible = PopupVisible;
			if (PopupVisible)
			{
				if (!ContextValid)
				{
					ImGui::TextDisabled("This graph node is no longer available.");
					ImGui::CloseCurrentPopup();
				}
				else
				{
					const auto TargetNode = std::find_if(State->History.Graph().Nodes.begin(),
						State->History.Graph().Nodes.end(), [&Request](const auto& Node)
						{ return Node.ID == Request.NodeID; });
					const auto CaptureMenuItem = [&State](std::optional<EditorGraphCanvasRect>& Destination)
					{
						if (State->CapturePresentation) Destination = CurrentImGuiScreenRect();
					};
					if (State->CapturePresentation)
					{
						const ImVec2 PopupMinimum = ImGui::GetWindowPos();
						const ImVec2 PopupSize = ImGui::GetWindowSize();
						State->PinVisibilityPopupPresentation.PopupScreenBounds = EditorGraphCanvasRect{
							{ PopupMinimum.x, PopupMinimum.y },
							{ PopupMinimum.x + PopupSize.x, PopupMinimum.y + PopupSize.y } };
						State->PinVisibilityPopupPresentation.NoMove =
							(ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_NoMove) != 0;
						State->PinVisibilityPopupPresentation.PopupWindowHovered =
							ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
					}
					if (TargetNode != State->History.Graph().Nodes.end())
					{
						const bool TargetNodeConnected = IsEditorGraphNodeConnected(
							State->History.Graph(), TargetNode->ID);
						const bool ShowAllActivated = ImGui::MenuItem("Show All Pins");
						State->PinVisibilityPopupPresentation.ShowAllActivated = ShowAllActivated;
						State->PinVisibilityPopupPresentation.ShowAllHovered = ImGui::IsItemHovered();
						if (ShowAllActivated)
							for (const auto& Pin : TargetNode->Pins)
								PendingVisibilityChanges.push_back({ TargetNode->ID, Pin.ID, false });
						CaptureMenuItem(State->PinVisibilityPopupPresentation.ShowAllScreenBounds);

						const bool HideUnusedActivated = ImGui::MenuItem("Hide Unused Pins", nullptr, false, TargetNodeConnected);
						State->PinVisibilityPopupPresentation.HideUnusedActivated = HideUnusedActivated;
						State->PinVisibilityPopupPresentation.HideUnusedHovered = ImGui::IsItemHovered();
						State->PinVisibilityPopupPresentation.HideUnusedEnabled = TargetNodeConnected;
						if (!TargetNodeConnected && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
							ImGui::SetTooltip("Connect a pin before hiding unused pins.");
						if (HideUnusedActivated)
							for (const auto& Pin : TargetNode->Pins)
								if (const auto* Definition = FindPinDefinition(State->Schema, TargetNode->TypeKey, Pin.Key);
								Definition && CanAutoHideEditorGraphPin(Pin, *Definition, ConnectionCount(Pin.ID), TargetNodeConnected))
									PendingVisibilityChanges.push_back({ TargetNode->ID, Pin.ID, true });
						CaptureMenuItem(State->PinVisibilityPopupPresentation.HideUnusedScreenBounds);

						const bool ResetVisibilityActivated = ImGui::MenuItem("Reset Pin Visibility");
						State->PinVisibilityPopupPresentation.ResetVisibilityActivated = ResetVisibilityActivated;
						State->PinVisibilityPopupPresentation.ResetVisibilityHovered = ImGui::IsItemHovered();
						if (ResetVisibilityActivated)
							for (const auto& Pin : TargetNode->Pins)
								PendingVisibilityChanges.push_back({ TargetNode->ID, Pin.ID, false });
						CaptureMenuItem(State->PinVisibilityPopupPresentation.ResetVisibilityScreenBounds);

						const bool PinsMenuOpen = ImGui::BeginMenu("Pins");
						State->PinVisibilityPopupPresentation.PinsSubmenuHovered = ImGui::IsItemHovered();
						CaptureMenuItem(State->PinVisibilityPopupPresentation.PinsSubmenuScreenBounds);
						if (PinsMenuOpen)
						{
							for (const auto& Pin : TargetNode->Pins)
							{
								const auto* Definition = FindPinDefinition(State->Schema, TargetNode->TypeKey, Pin.Key);
								if (!Definition) continue;
								const bool Connected = ConnectionCount(Pin.ID) != 0;
								const bool Visible = !TargetNodeConnected || Connected || Definition->Required || !Definition->Hideable ||
									!State->HiddenPins.contains(Pin.ID);
								const bool CanToggle = TargetNodeConnected && CanHideEditorGraphPin(*Definition) && !Connected;
								const std::string StateLabel = Connected ? " — connected; always visible" :
									Definition->Required ? " — required" : Definition->Hideable ? "" : " — fixed visible";
								const std::string Label = (Definition->Label.empty() ? Pin.Key : Definition->Label) +
									"  [" + PinTypeLabel(Pin.Type) + "]" + StateLabel + "##" + Pin.ID.ToString();
								const bool Activated = ImGui::MenuItem(Label.c_str(), nullptr, Visible, CanToggle);
								if (State->CapturePresentation)
									State->PinVisibilityPopupPresentation.PinItems.push_back(
										{ Pin.ID, CurrentImGuiScreenRect(), Visible, CanToggle });
								if (Activated) PendingVisibilityChanges.push_back({ TargetNode->ID, Pin.ID, Visible });
								if (!CanToggle && !Connected && !Definition->Required && Definition->Hideable &&
									ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
									ImGui::SetTooltip(TargetNodeConnected ? "This pin cannot be hidden." :
										"Connect a pin before hiding unused pins.");
							}
							ImGui::EndMenu();
						}
					}
					if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
			State->PinVisibilityPopupPresentation.PopupOpenAfterSubmit = ImGui::IsPopupOpen(Request.PopupID.c_str());
			if (!State->PinVisibilityPopupPresentation.PopupOpenAfterSubmit) State->PinVisibilityPopup.reset();
		}
		const auto DrawReconnectPopup = [&]()
		{
			if (!State->ReconnectPopup) return;
			auto& Request = *State->ReconnectPopup;
			const auto Connection = FindLiveConnection(Request.ConnectionID);
			const bool ContextValid = ContextMatches(Request.Context) &&
				Connection != State->History.Graph().Connections.end() &&
				Connection->OutputPin == Request.OriginalOutputPin &&
				Connection->InputPin == Request.OriginalInputPin &&
				std::any_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
					[&Connection](const auto& Node)
					{
						return std::any_of(Node.Pins.begin(), Node.Pins.end(), [&Connection](const auto& Pin)
							{ return Pin.ID == Connection->OutputPin; });
					}) &&
				std::any_of(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
					[&Connection](const auto& Node)
					{
						return std::any_of(Node.Pins.begin(), Node.Pins.end(), [&Connection](const auto& Pin)
							{ return Pin.ID == Connection->InputPin; });
					});
			State->ReconnectPopupPresentation.ConnectionID = Request.ConnectionID;
			State->ReconnectPopupPresentation.ContextValid = ContextValid;
			if (Request.OpenRequested && ContextValid)
			{
				// NodeEditor::End restored host-screen input; anchor once at the wire invocation.
				ImGui::SetNextWindowPos(ImVec2(static_cast<float>(Request.ScreenAnchor.X),
					static_cast<float>(Request.ScreenAnchor.Y)), ImGuiCond_Appearing);
				ImGui::OpenPopup(Request.PopupID.c_str());
				Request.OpenRequested = false;
			}
			constexpr ImGuiWindowFlags ReconnectPopupFlags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
			const bool PopupVisible = ContextValid && ImGui::BeginPopup(Request.PopupID.c_str(), ReconnectPopupFlags);
			State->ReconnectPopupPresentation.PopupVisible = PopupVisible;
			if (PopupVisible)
			{
				const auto FindPin = [&State](PulseForge::UUID PinID)
				{
					for (const auto& Node : State->History.Graph().Nodes)
						for (const auto& Pin : Node.Pins)
							if (Pin.ID == PinID) return std::pair{ &Node, &Pin };
					return std::pair<const EditorGraphNode*, const EditorGraphPin*>{ nullptr, nullptr };
				};
				const auto DescribePin = [&State](const EditorGraphNode& Node, const EditorGraphPin& Pin)
				{
					const auto* Definition = FindPinDefinition(State->Schema, Node.TypeKey, Pin.Key);
					const std::string PinLabel = Definition && !Definition->Label.empty() ? Definition->Label : Pin.Key;
					return ReadableNodeLabel(State->Schema, Node.TypeKey) + " / " + PinLabel +
						" [" + PinTypeLabel(Pin.Type) + "]";
				};
				const auto DrawTargetMenu = [&](EditorGraphPinDirection TargetDirection, const char* MenuLabel,
					std::optional<EditorGraphCanvasRect>& MenuBounds)
				{
					const auto FixedEndpoint = FindPin(TargetDirection == EditorGraphPinDirection::Input
						? Connection->OutputPin : Connection->InputPin);
					if (!FixedEndpoint.first || !FixedEndpoint.second)
					{
						ImGui::TextDisabled("%s (fixed endpoint unavailable)", MenuLabel);
						return;
					}
					ImGui::TextDisabled("Fixed endpoint: %s", DescribePin(*FixedEndpoint.first, *FixedEndpoint.second).c_str());
					const bool Activated = ImGui::MenuItem(MenuLabel);
					const bool MenuHovered = ImGui::IsItemHovered();
					if (State->CapturePresentation)
					{
						if (TargetDirection == EditorGraphPinDirection::Input)
							State->ReconnectPopupPresentation.ReconnectInputHovered = MenuHovered;
						else State->ReconnectPopupPresentation.ReconnectOutputHovered = MenuHovered;
					}
					if (State->CapturePresentation) MenuBounds = CurrentImGuiScreenRect();
					if (Activated)
					{
						const PulseForge::UUID MovingPin = TargetDirection == EditorGraphPinDirection::Input
							? Connection->InputPin : Connection->OutputPin;
						BeginPinMoveSelection = PendingPinMove{ Request.Context, MovingPin, TargetDirection,
							{ *Connection }, State->History.GraphRevision(),
							{ ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y }, false, false, true };
						BeginPinMoveSelection->RequireCompleteSourceSet = false;
						ImGui::CloseCurrentPopup();
					}
				};

				if (State->CapturePresentation)
				{
					const ImVec2 Minimum = ImGui::GetWindowPos();
					const ImVec2 Size = ImGui::GetWindowSize();
					State->ReconnectPopupPresentation.PopupScreenBounds = EditorGraphCanvasRect{
						{ Minimum.x, Minimum.y }, { Minimum.x + Size.x, Minimum.y + Size.y } };
					const ImGuiWindowFlags Flags = ImGui::GetCurrentWindow()->Flags;
					State->ReconnectPopupPresentation.NoMove = (Flags & ImGuiWindowFlags_NoMove) != 0;
					State->ReconnectPopupPresentation.NoResize = (Flags & ImGuiWindowFlags_NoResize) != 0;
				}
				DrawTargetMenu(EditorGraphPinDirection::Input, "Reconnect Input",
					State->ReconnectPopupPresentation.ReconnectInputBounds);
				DrawTargetMenu(EditorGraphPinDirection::Output, "Reconnect Output",
					State->ReconnectPopupPresentation.ReconnectOutputBounds);
				if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
				ImGui::EndPopup();
			}
			State->ReconnectPopupPresentation.PopupOpenAfterSubmit = ImGui::IsPopupOpen(Request.PopupID.c_str());
			if (!State->ReconnectPopupPresentation.PopupOpenAfterSubmit || !ContextValid)
				State->ReconnectPopup.reset();
		};
		NodeEditor::Resume();
		if (BackgroundSearchRequested)
		{
			// Resume() has re-entered canvas-local space, including for MouseClickedPos.
			const ImVec2 LocalPlacement = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Right];
			const auto Placement = GraphCanvasDetail::MakeEditorGraphCanvasPoint(LocalPlacement.x, LocalPlacement.y);
			if (std::isfinite(Placement.X) && std::isfinite(Placement.Y))
			{
				QueueNodeSearch(*State, Session, std::nullopt,
					GraphCanvasDetail::ToEditorGraphPosition(Placement));
				SearchPopupActive = true;
			}
			else State->Error = "The node placement point could not be resolved";
		}

		struct PendingCreation
		{
			EditorGraphNodeCreationAction Action;
			std::optional<PulseForge::UUID> SourcePin;
			EditorGraphVector3 Placement;
			bool PlacementIsConnectedPinAnchor = false;
		};
		std::optional<PendingCreation> PendingNodeCreation;
		if (State->NodeSearch.Active)
		{
			const bool ContextValid = State->NodeSearch.Document == Session.Identity &&
				State->NodeSearch.SessionGeneration == Session.SessionGeneration &&
				State->NodeSearch.HostID == Session.HostID &&
				State->NodeSearch.GraphID == State->History.Graph().ID && IsNodeSearchSourceAvailable(*State);
			NodeEditor::Suspend();
			if (ContextValid && State->NodeSearch.OpenRequested)
			{
				ImGui::OpenPopup("GraphNodeSearch");
				State->NodeSearch.OpenRequested = false;
				State->NodeSearch.PopupOpen = true;
			}
			State->WireRoutePresentation.ContextualSearchOpen = State->NodeSearch.Active &&
				State->NodeSearch.SourcePin.has_value();
			if (State->NodeSearch.PlacementIsConnectedPinAnchor)
			{
				State->WireRoutePresentation.SearchDropPoint = State->NodeSearch.Placement;
				if (State->NodeSearch.PopupScreenAnchor)
					State->WireRoutePresentation.SearchDropScreen = *State->NodeSearch.PopupScreenAnchor;
			}
			if (ContextValid && State->NodeSearch.PopupScreenAnchor)
			{
				const auto* Viewport = ImGui::GetWindowViewport();
				if (Viewport)
				{
					const ImVec2 Anchor(static_cast<float>(State->NodeSearch.PopupScreenAnchor->X),
						static_cast<float>(State->NodeSearch.PopupScreenAnchor->Y));
					const ImRect WorkArea(Viewport->WorkPos, ImVec2(Viewport->WorkPos.x + Viewport->WorkSize.x,
						Viewport->WorkPos.y + Viewport->WorkSize.y));
					ImGuiDir LastDirection = ImGuiDir_None;
					const ImVec2 PopupPosition = ImGui::FindBestWindowPosForPopupEx(Anchor,
						ImVec2(390.0f, 440.0f), &LastDirection, WorkArea, ImRect(Anchor, Anchor),
						ImGuiPopupPositionPolicy_Default);
					ImGui::SetNextWindowSizeConstraints(ImVec2(360.0f, 0.0f), ImVec2(390.0f, 440.0f));
					ImGui::SetNextWindowPos(PopupPosition, ImGuiCond_Appearing);
				}
			}
			const bool PopupVisible = ImGui::BeginPopup("GraphNodeSearch");
			if (PopupVisible)
			{
				if (!ContextValid)
				{
					ImGui::TextUnformatted("This graph context is no longer available.");
					ImGui::CloseCurrentPopup();
					State->NodeSearch = {};
					State->RouteSearchTail.reset();
				}
				else
				{
					if (State->NodeSearch.FocusSearch) ImGui::SetKeyboardFocusHere();
					ImGui::SetNextItemWidth(340.0f);
					const bool SearchChanged = ImGui::InputText("##GraphNodeSearchInput",
						State->NodeSearch.Search.data(), State->NodeSearch.Search.size());
					if (SearchChanged) State->NodeSearch.SelectedResult = 0;
					State->NodeSearch.FocusSearch = false;

					if (State->NodeSearch.DiscoveryRevision != State->History.GraphRevision() ||
						State->NodeSearch.DiscoveryGraphID != State->History.Graph().ID ||
						State->NodeSearch.DiscoverySourcePin != State->NodeSearch.SourcePin ||
						State->NodeSearch.DiscoverySchemaKey != State->Schema.Key ||
						State->NodeSearch.DiscoverySchemaVersion != State->Schema.Version)
					{
						State->NodeSearch.Actions = DiscoverEditorGraphNodeActions(State->History.Graph(), State->Schema,
							State->NodeSearch.SourcePin);
						State->NodeSearch.DiscoveryRevision = State->History.GraphRevision();
						State->NodeSearch.DiscoveryGraphID = State->History.Graph().ID;
						State->NodeSearch.DiscoverySourcePin = State->NodeSearch.SourcePin;
						State->NodeSearch.DiscoverySchemaKey = State->Schema.Key;
						State->NodeSearch.DiscoverySchemaVersion = State->Schema.Version;
					}
					const auto& Actions = State->NodeSearch.Actions;
					const auto Matches = SearchEditorGraphNodeActions(Actions, State->NodeSearch.Search.data());
					const auto Navigation = GraphCanvasDetail::ResolveNodeSearchNavigation({ Matches.size(),
						State->NodeSearch.SelectedResult, SearchChanged,
						ImGui::IsKeyPressed(ImGuiKey_UpArrow, false),
						ImGui::IsKeyPressed(ImGuiKey_DownArrow, false),
						ImGui::IsKeyPressed(ImGuiKey_Enter, false),
						ImGui::IsKeyPressed(ImGuiKey_Escape, false) });
					State->NodeSearch.SelectedResult = Navigation.SelectedResult;

					std::optional<EditorGraphNodeCreationAction> ChosenAction;
					if (Navigation.ActivateResult) ChosenAction = Matches[*Navigation.ActivateResult];
					if (Actions.empty() && State->History.Graph().Nodes.size() >= EditorGraphMaximumNodes)
						ImGui::TextDisabled("Graph has reached its node limit");
					else if (Actions.empty() && State->NodeSearch.SourcePin &&
						State->History.Graph().Connections.size() >= EditorGraphMaximumConnections)
						ImGui::TextDisabled("Graph has reached its connection limit");
					else if (Actions.empty() && State->NodeSearch.SourcePin)
						ImGui::TextDisabled("No compatible nodes");
					else if (Matches.empty())
						ImGui::TextDisabled("No matching nodes");
					else
					{
						for (size_t Index = 0; Index < Matches.size(); ++Index)
						{
							const auto& Action = Matches[Index];
							std::string Label = Action.NodeLabel;
							if (Action.ConnectPinKey)
								Label += "  →  " + Action.ConnectPinLabel + "  [" + Action.NodeTypeKey + " · " +
									*Action.ConnectPinKey + "]";
							else Label += "  [" + Action.NodeTypeKey + "]";
							const bool Selected = static_cast<int>(Index) == State->NodeSearch.SelectedResult;
							if (ImGui::Selectable(Label.c_str(), Selected))
							{
								State->NodeSearch.SelectedResult = static_cast<int>(Index);
								ChosenAction = Action;
							}
							if (Index == 0)
							{
								const ImVec2 Minimum = ImGui::GetItemRectMin();
								const ImVec2 Maximum = ImGui::GetItemRectMax();
								State->WireRoutePresentation.FirstSearchResultBounds =
									{ { Minimum.x, Minimum.y }, { Maximum.x, Maximum.y } };
							}
			if (ImGui::IsItemHovered()) State->NodeSearch.SelectedResult = static_cast<int>(Index);
						}
					}
					if (Navigation.Cancelled)
					{
						ImGui::CloseCurrentPopup();
						State->NodeSearch = {};
						State->RouteSearchTail.reset();
					}
					else if (ChosenAction)
					{
						PendingNodeCreation = PendingCreation{ *ChosenAction, State->NodeSearch.SourcePin,
							State->NodeSearch.Placement, State->NodeSearch.PlacementIsConnectedPinAnchor };
						ImGui::CloseCurrentPopup();
						State->NodeSearch = {};
					}
				}
				ImGui::EndPopup();
			}
			NodeEditor::Resume();
			if (State->NodeSearch.Active && !State->NodeSearch.OpenRequested && !ImGui::IsPopupOpen("GraphNodeSearch"))
			{
				State->NodeSearch = {};
				State->RouteSearchTail.reset();
			}
		}
		SearchPopupActive = SearchPopupActive || State->NodeSearch.Active || ImGui::IsPopupOpen("GraphNodeSearch");
		const bool ShortcutOwnerEligible = Focused && !Input.WantTextInput && !OtherInputOwner &&
			!ImGui::IsAnyItemActive() && !PropertyWidgetHovered && !SearchPopupActive &&
			!PinVisibilityPopupOwnsInput && !ReconnectPopupOwnsInput && !State->PinMove &&
			!State->SuppressCanvasInputUntilRelease && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
			!State->NodeMoveTransaction && !State->History.HasOpenTransaction() &&
			State->GraphShortcutLatchedKey == ImGuiKey_None;
		NodeEditor::EnableShortcuts(ShortcutOwnerEligible);
		NodeEditor::End();
		State->LastPinAnchors = PinAnchorCanvasPositions;
		State->LastAnchorNodePositions = CurrentNodeCanvasPositions;
		State->LastAnchorNodeSizes = CurrentNodeCanvasSizes;
		State->LastAnchorContext = CanvasContext;
		State->LastAnchorCanvas = State->Canvas;
		State->LastAnchorGraphRevision = State->History.GraphRevision();
		State->LastAnchorLayoutRevision = State->PinLayoutRevision;
		if (State->RouteSearchNodePlacement)
		{
			const auto Pending = *State->RouteSearchNodePlacement;
			const auto PinAnchor = std::find_if(PinAnchorCanvasPositions.begin(), PinAnchorCanvasPositions.end(),
				[&](const auto& Anchor) { return Anchor.PinID == Pending.ConnectedPinID; });
			auto Node = std::find_if(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[&](const auto& Candidate) { return Candidate.ID == Pending.NodeID; });
			if (Focused && ContextMatches(Pending.Context) && State->History.HasOpenTransaction() &&
				PinAnchor != PinAnchorCanvasPositions.end() && Node != State->History.Graph().Nodes.end())
			{
				const EditorGraphVector3 AlignedPosition{ Node->X + Pending.PinAnchor.X - PinAnchor->Position.X,
					Node->Y + Pending.PinAnchor.Y - PinAnchor->Position.Y, 0.0 };
				std::string Error;
				const std::vector<std::pair<PulseForge::UUID, EditorGraphVector3>> PositionEdit{
					{ Pending.NodeID, AlignedPosition } };
				const auto Moved = MoveEditorGraphNodes(State->History, State->Schema, PositionEdit);
				const bool Committed = Moved && State->History.CommitTransaction(State->Schema, Error);
				if (Committed)
				{
					State->NeedsCanvasSync = true;
					State->WireRoutePresentation.SearchPlacementAwaitingPinAnchor = false;
					ReconcileDirtyState(*State, m_Documents, Session);
					State->Error.clear();
				}
				else
				{
					if (State->History.HasOpenTransaction()) State->History.CancelTransaction();
					State->Error = Moved ? Error : Moved.error();
				}
			}
			else
			{
				if (State->History.HasOpenTransaction()) State->History.CancelTransaction();
				State->Error = "The routed node placement context or pin anchor became unavailable";
			}
			State->RouteSearchNodePlacement.reset();
			State->RouteSearchPlacementAwaiting = false;
			State->RouteSearchTail.reset();
		}
		const auto DoubleClickedCanvasLink = NodeEditor::GetDoubleClickedLink();
		if (!State->PinMove && !State->ReconnectPopup && !SearchPopupActive &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) && !State->PropertyEdits.HasActiveEdit() &&
			!State->NodeMoveTransaction && Input.WantTextInput == false)
		{
			const auto ClickedLink = DoubleClickedCanvasLink;
			if (ClickedLink.Get() != 0)
			{
				const auto LinkIdentity = State->Identities.find(ClickedLink.Get());
				NodeEditor::PinId NativeOutput;
				NodeEditor::PinId NativeInput;
				if (LinkIdentity != State->Identities.end() &&
					NodeEditor::GetLinkPins(ClickedLink, &NativeOutput, &NativeInput))
				{
					const auto OutputIdentity = State->Identities.find(NativeOutput.Get());
					const auto InputIdentity = State->Identities.find(NativeInput.Get());
					const auto Connection = std::find_if(State->History.Graph().Connections.begin(),
						State->History.Graph().Connections.end(), [&LinkIdentity](const auto& Candidate)
						{ return Candidate.ID == LinkIdentity->second; });
					if (OutputIdentity != State->Identities.end() && InputIdentity != State->Identities.end() &&
						Connection != State->History.Graph().Connections.end() &&
						Connection->OutputPin == OutputIdentity->second && Connection->InputPin == InputIdentity->second)
					{
						auto Inserted = InsertEditorGraphReroute(State->History, State->Schema, Connection->ID,
							WireDoubleClickCanvasPosition.x, WireDoubleClickCanvasPosition.y);
						if (Inserted)
						{
							State->NeedsCanvasSync = true;
							ReconcileDirtyState(*State, m_Documents, Session);
							State->Error.clear();
						}
						else State->Error = Inserted.error();
					}
				}
			}
		}
		if (CanvasInputMask) CanvasInputMask->Restore();
		if (State->SuppressCanvasInputUntilRelease && LeftReleasedAtFrameStart)
			State->SuppressCanvasInputUntilRelease = false;
		NodeEditor::EnableShortcuts(true);
		DrawReconnectPopup();
		if (BeginPinMoveSelection && ContextMatches(BeginPinMoveSelection->Context))
		{
			State->ReconnectPopup.reset();
			State->PinMove = std::move(BeginPinMoveSelection);
			State->Error.clear();
		}
		struct CanvasHit final { PulseForge::UUID NodeID; PulseForge::UUID PinID; };
		CanvasHit CurrentCanvasHit;
		const auto NativeHitNode = NodeEditor::GetCurrentHitNode();
		if (NativeHitNode.Get() != 0)
			if (const auto Identity = State->Identities.find(NativeHitNode.Get()); Identity != State->Identities.end())
				CurrentCanvasHit.NodeID = Identity->second;
		const auto NativeHitPin = NodeEditor::GetCurrentHitPin();
		if (NativeHitPin.Get() != 0)
			if (const auto Identity = State->Identities.find(NativeHitPin.Get()); Identity != State->Identities.end())
				CurrentCanvasHit.PinID = Identity->second;
			const ImDrawList* CurrentDrawList = ImGui::GetWindowDrawList();
			const bool PointerInsideCurrentClip = CurrentDrawList && !CurrentDrawList->_ClipRectStack.empty() &&
				ScreenMousePositionAtFrameStart.x >= CurrentDrawList->_ClipRectStack.back().x &&
				ScreenMousePositionAtFrameStart.y >= CurrentDrawList->_ClipRectStack.back().y &&
				ScreenMousePositionAtFrameStart.x < CurrentDrawList->_ClipRectStack.back().z &&
				ScreenMousePositionAtFrameStart.y < CurrentDrawList->_ClipRectStack.back().w;
		if (State->PinMove && CurrentCanvasHit.PinID.IsNil() &&
			PointerInsideCurrentClip &&
			ScreenMousePositionAtFrameStart.x >= CanvasScreenOrigin.x &&
			ScreenMousePositionAtFrameStart.y >= CanvasScreenOrigin.y &&
			ScreenMousePositionAtFrameStart.x <= CanvasScreenOrigin.x + CanvasScreenSize.x &&
			ScreenMousePositionAtFrameStart.y <= CanvasScreenOrigin.y + CanvasScreenSize.y)
		{
			for (auto Region = CurrentPinHitRegions.rbegin(); Region != CurrentPinHitRegions.rend(); ++Region)
			{
				const ImVec2 Minimum = NodeEditor::CanvasToScreen(ImVec2(
					static_cast<float>(Region->Minimum.X), static_cast<float>(Region->Minimum.Y)));
				const ImVec2 Maximum = NodeEditor::CanvasToScreen(ImVec2(
					static_cast<float>(Region->Maximum.X), static_cast<float>(Region->Maximum.Y)));
				if ((CurrentCanvasHit.NodeID.IsNil() || CurrentCanvasHit.NodeID == Region->NodeID) &&
					ScreenMousePositionAtFrameStart.x >= Minimum.x && ScreenMousePositionAtFrameStart.x <= Maximum.x &&
					ScreenMousePositionAtFrameStart.y >= Minimum.y && ScreenMousePositionAtFrameStart.y <= Maximum.y)
				{
					CurrentCanvasHit.NodeID = Region->NodeID;
					CurrentCanvasHit.PinID = Region->PinID;
					break;
				}
			}
		}
		const bool RouteStartClickOwnsHit = LeftClickedAtFrameStart && Focused && !Input.WantTextInput &&
			!State->NodeSearch.Active && !State->PinVisibilityPopup && !State->ReconnectPopup &&
			!State->PinMove && !State->SuppressCanvasInputUntilRelease && !State->NodeMoveTransaction &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
			!Input.KeyCtrl && !Input.KeyAlt && !Input.KeyShift && !Input.KeySuper;
		const bool RouteOwnsHitTest = State->WireRoute.has_value() || State->PinMove.has_value() || WireRouteKeyCandidate ||
			RouteStartClickOwnsHit || (LeftDownAtFrameStart && State->WireRouteStart.has_value());
		PulseForge::UUID HoveredPinID;
		uintptr_t HoveredNodeHandle = 0;
		if (RouteOwnsHitTest)
		{
			// Both values come from the same clipped, front-to-back control pass.
			// The ordinary hover APIs intentionally return empty during native actions.
			HoveredPinID = CurrentCanvasHit.PinID;
			if (const auto Handle = State->Handles.find(CurrentCanvasHit.NodeID); Handle != State->Handles.end())
				HoveredNodeHandle = Handle->second;
		}
		else
		{
			const auto CanvasPin = NodeEditor::GetHoveredPin();
			if (CanvasPin.Get() != 0)
				if (const auto Identity = State->Identities.find(CanvasPin.Get()); Identity != State->Identities.end())
					HoveredPinID = Identity->second;
			HoveredNodeHandle = NodeEditor::GetHoveredNode().Get();
		}
		State->WireRoutePresentation.MouseDragging = ImGui::IsMouseDragging(ImGuiMouseButton_Left);
		State->WireRoutePresentation.HoveredPin = RouteOwnsHitTest ?
			(State->Handles.contains(HoveredPinID) ? State->Handles.at(HoveredPinID) : 0) : NodeEditor::GetHoveredPin().Get();
		State->WireRoutePresentation.HoveredNode = RouteOwnsHitTest ? HoveredNodeHandle : NodeEditor::GetHoveredNode().Get();
		const ImVec2 CanvasScreenMaximum(CanvasScreenOrigin.x + CanvasScreenSize.x,
			CanvasScreenOrigin.y + CanvasScreenSize.y);
		const bool PointerInsideCanvas = ImGui::IsMouseHoveringRect(CanvasScreenOrigin,
			CanvasScreenMaximum, true);
		const bool PointerInCanvasBackground = PointerInsideCanvas &&
			(RouteOwnsHitTest ? CurrentCanvasHit.NodeID.IsNil() :
				HoveredPinID.IsNil() && NodeEditor::GetHoveredNode().Get() == 0);
		State->WireRoutePresentation.PointerInCanvasBackground = PointerInCanvasBackground;
		State->WireRoutePresentation.ReleaseTargetPin = LeftReleasedAtFrameStart ? HoveredPinID : PulseForge::UUID{};
		if (State->WireRoute && LeftReleasedAtFrameStart)
		{
			WireRouteGestureEnded = true;
			const PendingWireRoute Draft = *State->WireRoute;
			if (ContextMatches(Draft.Context) && Draft.GraphRevision == State->History.GraphRevision())
			{
				if (QueriedNativeLink)
				{
					const auto Start = State->Identities.find(QueriedNativeLink->StartPin);
					const auto End = State->Identities.find(QueriedNativeLink->EndPin);
					if (PointerInsideCanvas && !HoveredPinID.IsNil() &&
						Start != State->Identities.end() && End != State->Identities.end())
					{
						const auto Target = Start->second == Draft.SourcePin ? End->second :
							End->second == Draft.SourcePin ? Start->second : PulseForge::UUID{};
						if (Target == HoveredPinID)
						{
							State->WireRoutePresentation.ReleaseTargetPin = Target;
							RouteCommit = CompletedWireRoute{ Draft, Target,
								{ WireDoubleClickCanvasPosition.x, WireDoubleClickCanvasPosition.y, 0.0 }, CapturedScreenPoint, false };
						}
					}
				}
				if (!RouteCommit && QueriedNativeLink == std::nullopt)
				{
					if (!HoveredPinID.IsNil()) RouteCommit = CompletedWireRoute{ Draft, HoveredPinID,
						{ WireDoubleClickCanvasPosition.x, WireDoubleClickCanvasPosition.y, 0.0 }, CapturedScreenPoint, false };
					// The current geometry hit resolver distinguishes a genuinely empty canvas
					// from a pin or node body even while the native create action suppresses
					// its public hovered-object result.
					else if (PointerInCanvasBackground)
						RouteCommit = CompletedWireRoute{ Draft, std::nullopt,
							{ WireDoubleClickCanvasPosition.x, WireDoubleClickCanvasPosition.y, 0.0 }, CapturedScreenPoint, true };
					else if (PointerInsideCanvas && HoveredPinID.IsNil() &&
						!CurrentCanvasHit.NodeID.IsNil() && !Draft.Knots.empty())
						RouteCommit = CompletedWireRoute{ Draft, std::nullopt,
							{ WireDoubleClickCanvasPosition.x, WireDoubleClickCanvasPosition.y, 0.0 }, CapturedScreenPoint, false };
				}
			}
			else State->Error = "The graph changed before the wire route was completed";
			State->WireRoute.reset();
			State->WireRouteStart.reset();
			// The underlay for this frame was submitted before the release decision.
			// Clear staged presentation immediately; a rejected pin target must not
			// leave the just-ended draft visible until the next frame.
			State->WireRoutePresentation.Active = false;
			State->WireRoutePresentation.KnotPositions.clear();
			State->WireRoutePresentation.PreviewEndpoints.clear();
			State->WireRoutePresentation.ReleaseCommitRequested = RouteCommit.has_value();
		}
		if (RouteCommit)
		{
			const auto Finished = FinishPropertyEdit(*State, m_Documents, Session);
			if (!Finished.Error.empty()) State->Error = Finished.Error;
			else if (State->History.HasOpenTransaction())
				State->Error = "Finish the active graph edit before completing the wire route";
			else
			{
				auto Created = CreateEditorGraphWireRoute(State->History, State->Schema,
					RouteCommit->Draft.SourcePin, RouteCommit->Draft.Knots, RouteCommit->EndPin);
				if (!Created) State->Error = Created.error();
				else
				{
					State->WireRoutePresentation.ReleaseCommitSucceeded = true;
					GraphChanged = true;
					State->NeedsCanvasSync = true;
					State->Error.clear();
					State->WireRoutePresentation.Active = false;
					State->WireRoutePresentation.KnotPositions.clear();
					State->WireRoutePresentation.PreviewEndpoints.clear();
					if (!RouteCommit->EndPin && RouteCommit->OpenSearch && !Created->RerouteNodeIDs.empty())
					{
						const PulseForge::UUID LastKnotID = Created->RerouteNodeIDs.back();
						const auto LastKnot = std::find_if(State->History.Graph().Nodes.begin(),
							State->History.Graph().Nodes.end(), [LastKnotID](const auto& Node) { return Node.ID == LastKnotID; });
						const std::string_view FreePinKey = RouteCommit->Draft.Direction == EditorGraphPinDirection::Output
							? "out" : "in";
						if (LastKnot != State->History.Graph().Nodes.end())
						{
							const auto FreePin = std::find_if(LastKnot->Pins.begin(), LastKnot->Pins.end(),
								[FreePinKey](const auto& Pin) { return Pin.Key == FreePinKey; });
							if (FreePin != LastKnot->Pins.end())
							{
								QueueNodeSearch(*State, Session, FreePin->ID, RouteCommit->DropPoint, true,
									RouteCommit->DropScreen);
								State->RouteSearchTail = PendingRouteSearchTail{ CanvasContext, FreePin->ID,
									RouteCommit->DropPoint };
							}
						}
					}
					ReconcileDirtyState(*State, m_Documents, Session);
				}
			}
			State->WireRoutePresentation.Feedback = State->Error;
		}
		const bool HasValidPendingRouteSource = State->WireRouteStart &&
			ContextMatches(State->WireRouteStart->Context) &&
			State->WireRouteStart->GraphRevision == State->History.GraphRevision();
		const auto NativeRouteSource = CreateRequest.SawNodeRequest ?
			State->Identities.find(CreateRequest.SourcePin) : State->Identities.end();
		const bool HasValidNativeRouteSource = WireRouteKeyCandidate && CreateRequest.SawNodeRequest &&
			CreateRequest.SourcePin != 0 && NativeRouteSource != State->Identities.end();
		const bool HasValidRouteSource = State->WireRoute ?
			ContextMatches(State->WireRoute->Context) &&
			State->WireRoute->GraphRevision == State->History.GraphRevision() :
			(HasValidPendingRouteSource || HasValidNativeRouteSource);
		if (WireRouteKeyCandidate && HasValidRouteSource && ImGui::IsMouseDragging(ImGuiMouseButton_Left) &&
			PointerInCanvasBackground)
		{
			const auto SourceID = State->WireRoute ? State->WireRoute->SourcePin : HasValidPendingRouteSource ?
				State->WireRouteStart->SourcePin : NativeRouteSource->second;
			const EditorGraphPin* SourcePin = nullptr;
			for (const auto& Node : State->History.Graph().Nodes)
				if (const auto Pin = std::find_if(Node.Pins.begin(), Node.Pins.end(),
					[SourceID](const auto& Candidate) { return Candidate.ID == SourceID; }); Pin != Node.Pins.end())
				{
					SourcePin = &*Pin;
					break;
				}
			if (SourcePin && (!State->WireRoute || State->WireRoute->SourcePin == SourceID))
			{
				const ImVec2 PointerCanvas = NodeEditor::ScreenToCanvas(ScreenMousePositionAtFrameStart);
				const EditorGraphVector3 NewKnot{ PointerCanvas.x, PointerCanvas.y, 0.0 };
				EditorGraph PlannedGraph;
				EditorGraphWorkStats RouteWork;
				const bool ReusingPrefix = State->WireRoute &&
					State->WireRoute->ValidatedSchemaKey == State->Schema.Key &&
					State->WireRoute->ValidatedSchemaVersion == State->Schema.Version &&
					State->WireRoute->ValidatedSchemaRevision == State->SchemaRevision &&
					State->WireRoute->Admission.Steps == State->WireRoute->Knots.size() &&
					!State->WireRoute->ValidatedFreePin.IsNil();
				const EditorGraph& PlanningGraph = ReusingPrefix ?
					State->WireRoute->ValidatedPrefixGraph : State->History.Graph();
				const PulseForge::UUID PlanningSourcePin = ReusingPrefix ?
					State->WireRoute->ValidatedFreePin : SourceID;
				EditorGraphWireRouteAdmission NextAdmission = ReusingPrefix ?
					State->WireRoute->Admission : EditorGraphWireRouteAdmission{};
				std::vector<EditorGraphVector3> ProposedKnots;
				if (ReusingPrefix) ProposedKnots.push_back(NewKnot);
				else
				{
					if (State->WireRoute) ProposedKnots = State->WireRoute->Knots;
					ProposedKnots.push_back(NewKnot);
				}
				const auto RoutePreview = CanCreateEditorGraphWireRoute(PlanningGraph, State->Schema,
					PlanningSourcePin, ProposedKnots, std::nullopt, &PlannedGraph, &RouteWork,
					&NextAdmission, &State->History);
				State->WireRoutePresentation.RoutePrefixStatesValidatedThisAttempt =
					RouteWork.RoutePrefixStatesValidated;
				if (RoutePreview.Allowed)
				{
					if (!State->WireRoute)
					{
						State->WireRoute = PendingWireRoute{ CanvasContext, SourceID, SourcePin->Direction,
							State->History.GraphRevision(),
							{ ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y }, {}};
						State->WireRouteOwnsNativeCreateThroughRelease = true;
					}
					State->WireRoute->Knots.push_back(NewKnot);
					State->WireRoute->ValidatedPrefixGraph = std::move(PlannedGraph);
					State->WireRoute->ValidatedSchemaKey = State->Schema.Key;
					State->WireRoute->ValidatedSchemaVersion = State->Schema.Version;
					State->WireRoute->ValidatedSchemaRevision = State->SchemaRevision;
					State->WireRoute->Admission = NextAdmission;
					State->WireRoute->ValidatedPrefixStates += RouteWork.RoutePrefixStatesValidated;
					const auto NewLastNode = std::find_if(State->WireRoute->ValidatedPrefixGraph.Nodes.begin(),
						State->WireRoute->ValidatedPrefixGraph.Nodes.end(), [&RoutePreview](const auto& Node)
						{ return Node.ID == RoutePreview.RerouteNodeIDs.back(); });
					if (NewLastNode != State->WireRoute->ValidatedPrefixGraph.Nodes.end())
					{
						const std::string_view FreePinKey = SourcePin->Direction == EditorGraphPinDirection::Output ? "out" : "in";
						const auto FreePin = std::find_if(NewLastNode->Pins.begin(), NewLastNode->Pins.end(),
							[FreePinKey](const auto& Pin) { return Pin.Key == FreePinKey; });
						if (FreePin != NewLastNode->Pins.end()) State->WireRoute->ValidatedFreePin = FreePin->ID;
					}
					State->WireRoutePresentation.RoutePrefixStatesValidated =
						State->WireRoute->ValidatedPrefixStates;
					State->WireRoutePresentation.Active = true;
					State->WireRoutePresentation.SourcePin = SourceID;
					State->WireRoutePresentation.KnotPositions = State->WireRoute->Knots;
					State->Error.clear();
				}
				else if (!RoutePreview.Reason.empty()) State->Error = RoutePreview.Reason;
			}
		}
		State->WireRoutePresentation.Feedback = State->Error;
		const bool WireRouteStartInputEligible = Focused && !CancelGesture && !Input.WantTextInput &&
			!State->WireRoute && !State->PinMove && !State->SuppressCanvasInputUntilRelease &&
			!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
			!Input.KeyCtrl && !Input.KeyAlt && !Input.KeyShift && !Input.KeySuper;
		if (!LeftDownAtFrameStart)
		{
			if (WireRouteStartInputEligible && !HoveredPinID.IsNil())
				State->WireRouteStart = PendingWireRouteStart{ CanvasContext, HoveredPinID,
					State->History.GraphRevision(),
					{ ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y }, false };
			else State->WireRouteStart.reset();
		}
		else if (WireRouteStartInputEligible)
		{
			if (!HoveredPinID.IsNil())
				State->WireRouteStart = PendingWireRouteStart{ CanvasContext, HoveredPinID,
					State->History.GraphRevision(),
					{ ScreenMousePositionAtFrameStart.x, ScreenMousePositionAtFrameStart.y }, true };
			else if (State->WireRouteStart && !State->WireRouteStart->Pressed)
			{
				const double DeltaX = ScreenMousePositionAtFrameStart.x - State->WireRouteStart->ScreenPosition.X;
				const double DeltaY = ScreenMousePositionAtFrameStart.y - State->WireRouteStart->ScreenPosition.Y;
				if (DeltaX * DeltaX + DeltaY * DeltaY <= 0.5 * 0.5)
					State->WireRouteStart->Pressed = true;
				else State->WireRouteStart.reset();
			}
		}
		else State->WireRouteStart.reset();
		State->WireRoutePresentation.HasPendingStart = State->WireRouteStart.has_value();
		if (CtrlPinMovePressCandidate && !State->PinMove)
		{
			// The pinned canvas publishes its hit only after End() has run the current
			// clipped/front-to-back control pass. The fresh press therefore belongs to
			// the move gesture only if that pass identifies a connected live pin.
			const auto CanvasPin = NodeEditor::GetHoveredPin();
			if (CanvasPin.Get() != 0)
			{
				const auto Identity = State->Identities.find(CanvasPin.Get());
				const EditorGraphPin* SourcePin = nullptr;
				if (Identity != State->Identities.end())
					for (const auto& Node : State->History.Graph().Nodes)
						if (const auto Pin = std::find_if(Node.Pins.begin(), Node.Pins.end(), [&Identity](const auto& Candidate)
							{ return Candidate.ID == Identity->second; }); Pin != Node.Pins.end())
						{ SourcePin = &*Pin; break; }

				std::vector<EditorGraphConnection> CapturedConnections;
				if (SourcePin)
					for (const auto& Connection : State->History.Graph().Connections)
						if (Connection.OutputPin == SourcePin->ID || Connection.InputPin == SourcePin->ID)
							CapturedConnections.push_back(Connection);

				if (Identity == State->Identities.end() || !SourcePin)
				{
					// A canvas-owned pin handle without a live model identity cannot safely
					// fall through to the native link/node-creation gesture.
					State->SuppressCanvasInputUntilRelease = LeftDownAtFrameStart;
				}
				else if (!CapturedConnections.empty())
				{
					if (ContextMatches(CanvasContext) && State->History.GraphRevision() == PressGraphRevision &&
						LeftDownAtFrameStart)
					{
						State->PinMove = PendingPinMove{ CanvasContext, SourcePin->ID, SourcePin->Direction,
							std::move(CapturedConnections), PressGraphRevision, CapturedScreenPoint, true };
						// BuildControl used an ImGui invisible pin item to resolve this fresh press.
						// Transfer ownership to the latched graph gesture so that item's ActiveID
						// cannot leak into another click or keep the native create action alive.
						ImGui::ClearActiveID();
						State->Error.clear();
					}
					else State->SuppressCanvasInputUntilRelease = LeftDownAtFrameStart;
				}
			}
		}
		if (State->PinMove && Focused && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
		{
			if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
				State->SuppressCanvasInputUntilRelease = true;
			State->PinMove.reset();
			State->PinMovePresentation = {};
		}
		std::optional<PendingPinMove> PendingPinMoveCommit;
		const auto ResolvePinMovePreview = [&](PulseForge::UUID TargetPin)
		{
			if (!State->PinMove || TargetPin.IsNil()) return;
			auto& Move = *State->PinMove;
			if (Move.PreviewTarget != TargetPin || Move.PreviewRevision != State->History.GraphRevision())
			{
				Move.PreviewTarget = TargetPin;
				Move.PreviewRevision = State->History.GraphRevision();
				Move.Preview = CanMoveEditorGraphPinConnections(State->History.Graph(), State->Schema,
					Move.SourcePin, TargetPin, Move.CapturedConnections, nullptr, Move.RequireCompleteSourceSet);
				++Move.PreviewDecisionEvaluations;
			}
		};
		if (State->PinMove)
		{
			auto& Move = *State->PinMove;
			if (Move.CtrlDrag)
			{
				const double DeltaX = ScreenMousePositionAtFrameStart.x - Move.PressPosition.X;
				const double DeltaY = ScreenMousePositionAtFrameStart.y - Move.PressPosition.Y;
				const double DragThreshold = Input.MouseDragThreshold;
				Move.Dragging |= DeltaX * DeltaX + DeltaY * DeltaY >= DragThreshold * DragThreshold;
			}
			if (Move.AwaitingTargetClick && TargetClickAtFrameStart)
			{
				Move.TargetPressActive = true;
				Move.PressedTarget = HoveredPinID;
			}
			if ((Move.CtrlDrag && Move.Dragging) || Move.AwaitingTargetClick)
			{
				if (HoveredPinID.IsNil())
				{
					Move.PreviewTarget = {};
					Move.Preview = {};
				}
				else ResolvePinMovePreview(HoveredPinID);
			}
			State->PinMovePresentation.Active = true;
			State->PinMovePresentation.CtrlDrag = Move.CtrlDrag;
			State->PinMovePresentation.Dragging = Move.Dragging;
			State->PinMovePresentation.AwaitingTargetClick = Move.AwaitingTargetClick;
			State->PinMovePresentation.SourcePin = Move.SourcePin;
			State->PinMovePresentation.TargetPin = Move.PreviewTarget;
			State->PinMovePresentation.Direction = Move.Direction;
			State->PinMovePresentation.MovingConnectionCount = Move.CapturedConnections.size();
			State->PinMovePresentation.DisplacedConnectionCount = Move.Preview.DisplacedConnectionIDs.size();
			State->PinMovePresentation.TargetAllowed = Move.Preview.Allowed;
			State->PinMovePresentation.TargetNoOp = Move.Preview.NoOp;
			State->PinMovePresentation.PreviewDecisionEvaluations = Move.PreviewDecisionEvaluations;
			State->PinMovePresentation.Feedback = Move.PreviewTarget == HoveredPinID && !HoveredPinID.IsNil()
				? "Moving " + std::to_string(Move.CapturedConnections.size()) + " connection(s): " + Move.Preview.Reason
				: (Move.AwaitingTargetClick ? "Click a destination pin; Escape cancels" :
					(Move.Dragging ? "Move " + std::to_string(Move.CapturedConnections.size()) +
						" connections to a compatible pin" : "Drag to move all connected wires"));
			if (Move.Preview.DisplacedConnectionIDs.size() != 0)
				State->PinMovePresentation.Feedback += "; replaces " +
					std::to_string(Move.Preview.DisplacedConnectionIDs.size()) + " occupied connection(s)";

			const bool CompleteCtrlDrag = Move.CtrlDrag && LeftReleasedAtFrameStart;
			const bool CompleteCanvasSelection = Move.AwaitingTargetClick && Move.TargetPressActive && LeftReleasedAtFrameStart;
			if (CompleteCtrlDrag || CompleteCanvasSelection)
			{
				const bool SameTargetClick = CompleteCanvasSelection && !Move.PressedTarget.IsNil() &&
					Move.PressedTarget == HoveredPinID;
				const bool TargetMatches = CompleteCtrlDrag ? Move.Dragging && !HoveredPinID.IsNil() : SameTargetClick;
				if (TargetMatches) ResolvePinMovePreview(HoveredPinID);
				if (TargetMatches && Move.Preview.Allowed && !Move.Preview.NoOp && ContextMatches(Move.Context))
				{
					PendingPinMoveCommit = Move;
					State->PinMove.reset();
					State->PinMovePresentation.Active = false;
				}
				else if (CompleteCtrlDrag || (CompleteCanvasSelection && Move.PressedTarget.IsNil()))
				{
					if (TargetMatches && !Move.Preview.Reason.empty()) State->Error = Move.Preview.Reason;
					State->PinMove.reset();
					State->PinMovePresentation.Active = false;
				}
				else
				{
					Move.TargetPressActive = false;
					Move.PressedTarget = {};
				}
			}
		}
		if (State->PinMovePresentation.Active)
		{
			auto* DrawList = ImGui::GetForegroundDrawList();
			const ImVec2 Position(ScreenMousePositionAtFrameStart.x + 16.0f,
				ScreenMousePositionAtFrameStart.y + 18.0f);
			const ImVec2 TextSize = ImGui::CalcTextSize(State->PinMovePresentation.Feedback.c_str());
			DrawList->AddRectFilled(ImVec2(Position.x - 6.0f, Position.y - 4.0f),
				ImVec2(Position.x + TextSize.x + 6.0f, Position.y + TextSize.y + 4.0f),
				IM_COL32(25, 29, 36, 236), 4.0f);
			DrawList->AddText(Position, State->PinMovePresentation.TargetAllowed ?
				IM_COL32(120, 230, 150, 255) : IM_COL32(255, 190, 90, 255),
				State->PinMovePresentation.Feedback.c_str());
		}
		if (PendingPinMoveCommit)
		{
			const bool ContextStillValid = ContextMatches(PendingPinMoveCommit->Context) &&
				State->History.GraphRevision() == PendingPinMoveCommit->CapturedGraphRevision;
			if (!ContextStillValid) State->Error = "The graph changed or its host was replaced before moving the connections";
			else
			{
				const auto Finished = FinishPropertyEdit(*State, m_Documents, Session);
				if (!Finished.Error.empty()) State->Error = Finished.Error;
				else if (State->History.HasOpenTransaction()) State->Error = "Finish the active graph edit before moving connections";
				else
				{
					const EditorGraph BeforeMove = State->History.Graph();
					auto Moved = MoveEditorGraphPinConnections(State->History, State->Schema,
						PendingPinMoveCommit->SourcePin, PendingPinMoveCommit->PreviewTarget,
						PendingPinMoveCommit->CapturedConnections, PendingPinMoveCommit->RequireCompleteSourceSet);
					if (!Moved) State->Error = Moved.error();
					else if (State->History.Graph() != BeforeMove)
					{
						State->Error.clear();
						ReconcileDirtyState(*State, m_Documents, Session);
						State->NeedsCanvasSync = true;
						State->PinMovePresentation.CommitCount = PendingPinMoveCommit->CapturedConnections.size();
					}
				}
			}
		}
		(void)ProcessPropertyEditEvents(Session, PropertyEvents, CancelGesture);
		const auto CapturedPointerCanvasPosition = [&]() -> std::expected<EditorGraphCanvasPoint, std::string>
		{
			const ImVec2 Screen = ScreenMousePositionAtFrameStart;
			const bool PointerInsideCanvas = Screen.x >= CanvasScreenOrigin.x &&
				Screen.x <= CanvasScreenOrigin.x + CanvasScreenSize.x &&
				Screen.y >= CanvasScreenOrigin.y &&
				Screen.y <= CanvasScreenOrigin.y + CanvasScreenSize.y;
			if (!PointerInsideCanvas)
				return std::unexpected("Move the pointer over this graph canvas to place nodes");
			// The command-frame pointer was captured before the canvas changed ImGui input to local space.
			// Convert that screen-space value once while this document's canvas context is current.
			const ImVec2 Canvas = NodeEditor::ScreenToCanvas(Screen);
			if (!std::isfinite(Canvas.x) || !std::isfinite(Canvas.y))
				return std::unexpected("The graph pointer position is invalid");
			return EditorGraphCanvasPoint{ Canvas.x, Canvas.y };
		};

		bool ShortcutCut = false;
		bool ShortcutCopy = false;
		bool ShortcutPaste = false;
		bool ShortcutDuplicate = false;
		if (NodeEditor::BeginShortcut())
		{
			ShortcutCut = NodeEditor::AcceptCut();
			ShortcutCopy = NodeEditor::AcceptCopy();
			ShortcutPaste = NodeEditor::AcceptPaste();
			ShortcutDuplicate = NodeEditor::AcceptDuplicate();
			NodeEditor::EndShortcut();
		}
		if (ShortcutCut || ShortcutCopy || ShortcutPaste || ShortcutDuplicate || RequestPasteFromToolbar)
		{
			if (ShortcutCut || ShortcutCopy || ShortcutPaste || ShortcutDuplicate)
			{
				const ImGuiKey TriggerKey = ShortcutCut ? ImGuiKey_X : ShortcutCopy ? ImGuiKey_C :
					ShortcutPaste ? ImGuiKey_V : ImGuiKey_D;
				State->GraphShortcutLatchedKey = TriggerKey;
			}
			const auto SelectedNodeIDs = CaptureSelectedNodeIDs();
			if (ShortcutCopy)
			{
				(void)PublishGraphClipboard(SelectedNodeIDs);
			}
			else if (ShortcutCut || ShortcutPaste || ShortcutDuplicate || RequestPasteFromToolbar)
			{
				const auto Finished = FinishPropertyEdit(*State, m_Documents, Session);
				if (!Finished.Error.empty()) State->Error = Finished.Error;
				else if (State->History.HasOpenTransaction()) State->Error = "Finish the active graph edit before using this shortcut";
				else if (ShortcutCut && !SelectedNodeIDs.empty())
				{
					auto CanDelete = CanDeleteEditorGraphNodes(State->History.Graph(), State->Schema, SelectedNodeIDs);
					if (!CanDelete) State->Error = CanDelete.error();
					else if (PublishGraphClipboard(SelectedNodeIDs))
					{
						auto Deleted = DeleteEditorGraphNodes(State->History, State->Schema, SelectedNodeIDs);
						if (!Deleted) State->Error = Deleted.error();
						else
						{
							State->Error.clear();
							ReconcileDirtyState(*State, m_Documents, Session);
							State->NeedsCanvasSync = true;
							NodeEditor::SetCurrentEditor(State->Canvas);
							NodeEditor::ClearSelection();
							State->PendingSelectionNodeIDs.clear();
						}
					}
				}
				else if (ShortcutPaste || ShortcutDuplicate || RequestPasteFromToolbar)
				{
					std::expected<std::vector<PulseForge::UUID>, std::string> Pasted = std::unexpected("No graph paste was requested");
					if (ShortcutDuplicate)
					{
						if (auto Placement = CapturedPointerCanvasPosition())
							Pasted = DuplicateEditorGraphSubgraph(State->History, State->Schema, SelectedNodeIDs,
								Placement->X, Placement->Y);
						else Pasted = std::unexpected(Placement.error());
					}
					else if (RequestPasteFromToolbar)
					{
						const ImVec2 ScreenCenter(CanvasScreenOrigin.x + CanvasScreenSize.x * 0.5f,
							CanvasScreenOrigin.y + CanvasScreenSize.y * 0.5f);
						const ImVec2 CanvasCenter = NodeEditor::ScreenToCanvas(ScreenCenter);
						if (const char* Clipboard = ImGui::GetClipboardText())
							Pasted = PasteEditorGraphClipboard(State->History, State->Schema, Clipboard,
								CanvasCenter.x, CanvasCenter.y);
						else Pasted = std::unexpected("The graph clipboard is empty or unavailable");
					}
					else
					{
						if (auto Placement = CapturedPointerCanvasPosition())
						{
							if (const char* Clipboard = ImGui::GetClipboardText())
								Pasted = PasteEditorGraphClipboard(State->History, State->Schema, Clipboard,
									Placement->X, Placement->Y);
							else Pasted = std::unexpected("The graph clipboard is empty or unavailable");
						}
						else Pasted = std::unexpected(Placement.error());
					}
					if (!Pasted) State->Error = Pasted.error();
					else if (!Pasted->empty())
					{
						State->Error.clear();
						ReconcileDirtyState(*State, m_Documents, Session);
						State->NeedsCanvasSync = true;
						NodeEditor::SetCurrentEditor(State->Canvas);
						NodeEditor::ClearSelection();
						State->PendingSelectionNodeIDs = std::move(*Pasted);
					}
				}
			}
		}

		if (PendingNodeCreation)
		{
			std::expected<void, std::string> Added;
			bool DirtyStateReconciled = false;
			if (PendingNodeCreation->Action.ConnectPinKey && PendingNodeCreation->SourcePin)
			{
				const bool AnchorPlacement = PendingNodeCreation->PlacementIsConnectedPinAnchor &&
					State->RouteSearchTail && State->RouteSearchTail->FreePin == *PendingNodeCreation->SourcePin;
				if (AnchorPlacement && !State->History.BeginTransaction())
					Added = std::unexpected("Could not begin the routed node placement transaction");
				else
				{
					auto Created = CreateEditorGraphNodeAndConnect(State->History, State->Schema,
						PendingNodeCreation->Action.NodeTypeKey, *PendingNodeCreation->Action.ConnectPinKey,
						*PendingNodeCreation->SourcePin, PendingNodeCreation->Placement.X, PendingNodeCreation->Placement.Y);
					if (!Created)
					{
						if (AnchorPlacement) State->History.CancelTransaction();
						Added = std::unexpected(Created.error());
					}
					else
					{
						Added = {};
						if (AnchorPlacement && Created->ConnectedPinID)
						{
							State->RouteSearchNodePlacement = PendingRouteSearchNodePlacement{
								CanvasContext, Created->NodeID, *Created->ConnectedPinID, PendingNodeCreation->Placement };
							State->RouteSearchPlacementAwaiting = true;
							State->WireRoutePresentation.SearchPlacementAwaitingPinAnchor = true;
							DirtyStateReconciled = true;
						}
						else if (AnchorPlacement)
						{
							State->History.CancelTransaction();
							Added = std::unexpected("The routed node action did not expose its connected pin");
						}
					}
				}
			}
			else
			{
				auto Created = AddNode(Session, PendingNodeCreation->Action.NodeTypeKey,
					PendingNodeCreation->Placement.X, PendingNodeCreation->Placement.Y);
				if (!Created) Added = std::unexpected(Created.error());
				else { Added = {}; DirtyStateReconciled = true; }
			}
			if (!Added) State->Error = Added.error();
			else
			{
				State->Error.clear();
				if (!DirtyStateReconciled) ReconcileDirtyState(*State, m_Documents, Session);
				State->NeedsCanvasSync = true;
			}
		}
		const auto UnlinkPin = GraphCanvasDetail::ResolveAltPinUnlink({ HoveredPinID,
			Focused && !State->PinMove && !State->SuppressCanvasInputUntilRelease,
			Input.KeyAlt, CapturedAltPinClick, Input.WantTextInput || OtherInputOwner,
			ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup), PropertyWidgetHovered });
		if (UnlinkPin)
		{
			const EditorGraph BeforeUnlink = State->History.Graph();
			auto Unlinked = DisconnectEditorGraphPin(State->History, State->Schema, *UnlinkPin);
			if (!Unlinked) State->Error = Unlinked.error();
			else if (State->History.Graph() != BeforeUnlink)
			{
				State->Error.clear();
				ReconcileDirtyState(*State, m_Documents, Session);
			}
		}
		if (State->PinMove && State->PinMove->Dragging && State->PinMove->Preview.Allowed &&
			!State->PinMove->Preview.NoOp && State->PinMove->PreviewTarget == HoveredPinID)
		{
			const auto TargetAnchor = std::find_if(PinAnchorCanvasPositions.begin(), PinAnchorCanvasPositions.end(),
				[&](const auto& Candidate) { return Candidate.PinID == HoveredPinID; });
			if (TargetAnchor != PinAnchorCanvasPositions.end())
			{
				State->StagedPreviewTarget = HoveredPinID;
				State->StagedPreviewTargetAnchor = TargetAnchor->Position;
				State->StagedPreviewPointer = CapturedScreenPoint;
				State->StagedPreviewContext = CanvasContext;
				State->StagedPreviewRevision = State->History.GraphRevision();
			}
			else State->StagedPreviewTarget = {};
		}
		else State->StagedPreviewTarget = {};
		State->LastHoveredPin = HoveredPinID;
		State->LastPinWidgetHovered = PropertyWidgetHovered;

		if (GraphCanvasDetail::ShouldStraightenSelection({ Focused, NodeEditor::IsActive(),
			ImGui::IsKeyPressed(ImGuiKey_Q, false), Input.WantTextInput, OtherInputOwner,
			SearchPopupActive || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup), ImGui::IsMouseDown(ImGuiMouseButton_Left),
			State->NodeMoveTransaction, State->History.HasOpenTransaction(),
			State->PropertyEdits.HasActiveEdit(), PropertyWidgetHovered }))
		{
			const int Count = NodeEditor::GetSelectedObjectCount();
			std::vector<NodeEditor::NodeId> SelectedHandles(static_cast<size_t>(std::max(Count, 0)));
			const int SelectedCount = Count > 0 ? NodeEditor::GetSelectedNodes(SelectedHandles.data(), Count) : 0;
			std::vector<PulseForge::UUID> SelectedNodeIDs;
			for (int Index = 0; Index < SelectedCount; ++Index)
				if (const auto It = State->Identities.find(SelectedHandles[static_cast<size_t>(Index)].Get());
					It != State->Identities.end()) SelectedNodeIDs.push_back(It->second);

			std::vector<EditorGraphLayoutNode> LayoutNodes;
			LayoutNodes.reserve(State->History.Graph().Nodes.size());
			std::unordered_map<PulseForge::UUID, double, PulseForge::UUIDHash> NodeCanvasY;
			for (const auto& Node : State->History.Graph().Nodes)
				if (const auto It = State->Handles.find(Node.ID); It != State->Handles.end())
				{
					const auto Position = NodeEditor::GetNodePosition(NodeEditor::NodeId(It->second));
					if (std::isfinite(Position.x) && std::isfinite(Position.y))
					{
						LayoutNodes.push_back({ Node.ID, { Position.x, Position.y, 0.0 } });
						NodeCanvasY.emplace(Node.ID, Position.y);
					}
				}
			std::vector<EditorGraphPinAnchor> Anchors;
			for (const auto& Measurement : PinAnchorCanvasPositions)
				if (const auto It = NodeCanvasY.find(Measurement.NodeID); It != NodeCanvasY.end())
					Anchors.push_back({ Measurement.NodeID, Measurement.PinID,
						Measurement.Position.Y - It->second });
			const auto Positions = CalculateEditorGraphStraightenedLayout(LayoutNodes, Anchors,
				State->History.Graph().Connections, SelectedNodeIDs);
			if (!Positions.empty())
			{
				auto CanvasPositions = Positions;
				for (auto& [NodeID, Position] : CanvasPositions)
				{
					Position.X = std::floor(Position.X);
					Position.Y = std::floor(Position.Y);
					const auto Node = std::find_if(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
						[NodeID](const auto& Candidate) { return Candidate.ID == NodeID; });
					if (Node != State->History.Graph().Nodes.end() && IsEditorGraphRerouteType(Node->TypeKey))
					{
						Position.X += GraphRerouteWidth * 0.5;
						Position.Y += GraphRerouteHeight * 0.5;
					}
					Position.X = std::floor(Position.X);
					Position.Y = std::floor(Position.Y);
				}
				const EditorGraph BeforeLayout = State->History.Graph();
				auto Moved = MoveEditorGraphNodes(State->History, State->Schema, CanvasPositions);
				if (!Moved) State->Error = Moved.error();
				else if (State->History.Graph() != BeforeLayout)
				{
					State->Error.clear();
					ReconcileDirtyState(*State, m_Documents, Session);
					State->NeedsCanvasSync = true;
				}
			}
		}
		NodeEditor::SetCurrentEditor(nullptr);
		bool PresentationChanged = false;
		for (const auto& Change : PendingVisibilityChanges)
		{
			const auto Node = std::find_if(State->History.Graph().Nodes.begin(), State->History.Graph().Nodes.end(),
				[&Change](const auto& Candidate) { return Candidate.ID == Change.NodeID; });
			if (Node == State->History.Graph().Nodes.end()) continue;
			const auto Pin = std::find_if(Node->Pins.begin(), Node->Pins.end(), [&Change](const auto& Candidate)
				{ return Candidate.ID == Change.PinID; });
			if (Pin == Node->Pins.end()) continue;
			const auto* Definition = FindPinDefinition(State->Schema, Node->TypeKey, Pin->Key);
			if (!Definition || !CanHideEditorGraphPin(*Definition)) continue;
			if (Change.Hidden) PresentationChanged |= State->HiddenPins.insert(Pin->ID).second;
			else PresentationChanged |= State->HiddenPins.erase(Pin->ID) != 0;
			const auto ExistingSetting = std::find_if(m_PinVisibilitySettings.begin(), m_PinVisibilitySettings.end(),
				[&Session, &State, &Change](const auto& Setting)
					{ return Setting.Document == Session.Identity && Setting.GraphID == State->History.Graph().ID &&
						Setting.PinID == Change.PinID; });
			if (Change.Hidden && ExistingSetting == m_PinVisibilitySettings.end())
				m_PinVisibilitySettings.push_back({ Session.Identity, State->History.Graph().ID, Node->ID, Pin->ID });
			else if (!Change.Hidden && ExistingSetting != m_PinVisibilitySettings.end())
				m_PinVisibilitySettings.erase(ExistingSetting);
		}
		if (PresentationChanged)
		{
			++State->PinLayoutRevision;
			State->LastHoveredPin = {};
			if (m_PresentationChanged) m_PresentationChanged();
		}
		if (WireRouteGestureEnded)
		{
			// The release frame is intentionally unmasked so the native canvas can
			// retire its original CreateItemAction. The request path above rejects
			// any direct link/node result while the route remains its owner.
			State->WireRouteOwnsNativeCreateThroughRelease = false;
			State->LastHoveredPin = {};
		}
		if (!State->WireRoute && !LeftDownAtFrameStart && !LeftReleasedAtFrameStart)
			State->WireRouteOwnsNativeCreateThroughRelease = false;
		if (State->EmbeddedTimeline && !State->History.HasOpenTransaction())
		{
			if (State->History.Graph() != State->EmbeddedPublishedGraph)
			{
				std::vector<EditorGraph> CandidateStates;
				const auto UndoStates = State->History.UndoSnapshots();
				if (!UndoStates.empty() && UndoStates.front() == State->EmbeddedPublishedGraph)
					CandidateStates.insert(CandidateStates.end(), UndoStates.begin() + 1, UndoStates.end());
				CandidateStates.push_back(State->History.Graph());
				std::string Error;
				const bool Committed = State->EmbeddedCommitHistory &&
					State->EmbeddedCommitHistory(CandidateStates, Error);
				if (Committed)
				{
					State->EmbeddedPublishedGraph = State->History.Graph();
					State->History.Reset(State->EmbeddedPublishedGraph);
					State->Error.clear();
				}
				else
				{
					State->History.Reset(State->EmbeddedPublishedGraph);
					State->NeedsCanvasSync = true;
					State->Error = Error.empty() ? "The Material graph edit could not be recorded in document history" :
						std::move(Error);
				}
			}
			else if (!State->History.UndoSnapshots().empty())
				State->History.Reset(State->EmbeddedPublishedGraph);
		}
	}
}
