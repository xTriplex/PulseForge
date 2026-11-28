#pragma once

#include "Editor/EditorGraphDocumentEditor.h"

namespace PulseForgeEditor
{
	struct EditorGraphDocumentEditorTestAccess final
	{
		static void Draw(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			Editor.DrawWorkspace(Session);
		}

		static void SetGraph(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			EditorGraph Graph, EditorGraphSchema Schema)
		{
			Editor.SetGraphForTesting(Session, std::move(Graph), std::move(Schema));
		}

		static void SetSchema(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			EditorGraphSchema Schema)
		{
			Editor.SetSchemaForTesting(Session, std::move(Schema));
		}

		static void SetCanvasSettings(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			std::string Settings)
		{
			Editor.SetCanvasSettingsForTesting(Session, std::move(Settings));
		}

		static void CapturePresentation(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session, bool Capture)
		{
			Editor.CapturePresentationForTesting(Session, Capture);
		}

		static EditorGraphCanvasRect GetCanvasScreenBounds(
			EditorGraphDocumentEditor& Editor, const EditorDocumentSession& Session)
		{
			return Editor.GetCanvasScreenBoundsForTesting(Session);
		}

		static EditorGraphCanvasRect GetAddNodeButtonScreenBounds(
			EditorGraphDocumentEditor& Editor, const EditorDocumentSession& Session)
		{
			return Editor.GetAddNodeButtonScreenBoundsForTesting(Session);
		}

		static std::vector<EditorGraphCanvasNodePresentation> GetPresentation(
			EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetPresentationForTesting(Session);
		}

		static EditorGraphPinVisibilityPopupPresentation GetPinVisibilityPopup(
			EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetPinVisibilityPopupForTesting(Session);
		}

		static EditorGraphReconnectPopupPresentation GetReconnectPopup(
			EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetReconnectPopupForTesting(Session);
		}

		static EditorGraphPinMovePresentation GetPinMove(
			EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetPinMoveForTesting(Session);
		}

		static EditorGraphWireRoutePresentation GetWireRoute(
			EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetWireRouteForTesting(Session);
		}

		static void QueueNodeSearch(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			std::optional<PulseForge::UUID> SourcePin, EditorGraphVector3 Placement)
		{
			Editor.QueueNodeSearchForTesting(Session, SourcePin, Placement);
		}

		static bool IsCanvasInputSuppressed(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.IsCanvasInputSuppressedForTesting(Session);
		}

		static PulseForge::UUID GetLastHoveredPin(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetLastHoveredPinForTesting(Session);
		}

		static std::string GetRecoveryMessage(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetRecoveryMessageForTesting(Session);
		}

		static void SetPinHidden(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			PulseForge::UUID PinID, bool Hidden)
		{
			Editor.SetPinHiddenForTesting(Session, PinID, Hidden);
		}

		static EditorGraph GetGraph(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetGraphForTesting(Session);
		}

		static void SetSelectedNodes(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			const std::vector<PulseForge::UUID>& NodeIDs)
		{
			Editor.SetSelectedNodesForTesting(Session, NodeIDs);
		}

		static bool HandleCommand(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			EditorDocumentCommand Command)
		{
			return Editor.HandleFocusedCommand(Session, Command);
		}

		static std::vector<PulseForge::UUID> GetSelectedNodes(EditorGraphDocumentEditor& Editor,
			EditorDocumentSession& Session)
		{
			return Editor.GetSelectedNodesForTesting(Session);
		}

		static EditorGraphCanvasPoint ScreenToCanvas(EditorGraphDocumentEditor& Editor,
			EditorDocumentSession& Session, EditorGraphScreenPoint ScreenPoint)
		{
			return Editor.ScreenToCanvasForTesting(Session, ScreenPoint);
		}

		static EditorGraphScreenPoint CanvasToScreen(EditorGraphDocumentEditor& Editor,
			EditorDocumentSession& Session, EditorGraphCanvasPoint CanvasPoint)
		{
			return Editor.CanvasToScreenForTesting(Session, CanvasPoint);
		}

		static PulseForge::UUID GetHoveredConnection(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session)
		{
			return Editor.GetHoveredConnectionForTesting(Session);
		}

		static auto CapturePinVisibility(EditorGraphDocumentEditor& Editor, const EditorDocumentSession& Session)
		{
			return Editor.CapturePinVisibility(Session);
		}

		static void RestorePinVisibility(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			const std::vector<EditorDocumentWorkspaceState::GraphPinVisibility>& Settings)
		{
			Editor.RestorePinVisibility(Session, Settings);
		}

		static auto CaptureWorkspacePinVisibility(EditorGraphDocumentEditor& Editor)
		{
			return Editor.CaptureWorkspacePinVisibility();
		}

		static void SetWorkspacePinVisibility(EditorGraphDocumentEditor& Editor,
			std::vector<EditorDocumentWorkspaceState::GraphPinVisibility> Settings)
		{
			Editor.SetWorkspacePinVisibility(std::move(Settings));
		}

		static EditorGraphPropertyEditResult Process(EditorGraphDocumentEditor& Editor, EditorDocumentSession& Session,
			const std::vector<EditorGraphPropertyEditEvent>& Events)
		{
			return Editor.ProcessPropertyEditEvents(Session, Events, false);
		}
	};
}
