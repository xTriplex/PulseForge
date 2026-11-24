#pragma once

#include "Editor/EditorGraphModel.h"

#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace PulseForgeEditor
{
	struct EditorGraphCanvasLinkRequest
	{
		uintptr_t StartPin = 0;
		uintptr_t EndPin = 0;
	};

	struct EditorGraphCanvasLinkRequestResult
	{
		bool SawRequest = false;
		bool Accepted = false;
		EditorGraphConnectionDecision Decision;
	};

	struct EditorGraphCanvasCreateRequestResult
	{
		bool SawLinkRequest = false;
		bool AcceptedLink = false;
		EditorGraphConnectionDecision LinkDecision;
		bool SawNodeRequest = false;
		bool AcceptedNode = false;
		uintptr_t SourcePin = 0;
	};

	namespace GraphCanvasDetail
	{
		template <typename EndCreate>
		struct EditorGraphCanvasScopeEnd final
		{
			EndCreate& End;
			bool IsActive = true;
			void Close()
			{
				if (!IsActive) return;
				IsActive = false;
				End();
			}
			~EditorGraphCanvasScopeEnd() { Close(); }
		};

		// BeginCreate may return false while the pinned canvas still has an active
		// scope. Always balance it, query at most one request per frame, and expose
		// acceptance only when the canvas confirms a completed drop.
		template <typename BeginCreate, typename EndCreate, typename Query, typename Resolve,
			typename Accept, typename Reject>
		[[nodiscard]] EditorGraphCanvasLinkRequestResult ProcessEditorGraphCanvasLinkRequestFrame(
			BeginCreate&& Begin, EndCreate&& End, Query&& QueryRequest, Resolve&& ResolveRequest,
			Accept&& AcceptRequest, Reject&& RejectRequest, bool CancelRequest = false)
		{
			const bool Active = Begin();
			EditorGraphCanvasScopeEnd<std::remove_reference_t<EndCreate>> EndGuard{ End };
			if (!Active) return {};
			if (CancelRequest)
			{
				// Query exactly once so cancellation can consume the current preview or
				// completed request. Reject also clears any staged acceptance when no
				// request is currently exposed by the canvas.
				EditorGraphCanvasLinkRequestResult Result;
				if (const auto Request = QueryRequest())
				{
					Result.SawRequest = true;
					Result.Decision = ResolveRequest(*Request);
				}
				RejectRequest();
				return Result;
			}

			const auto Request = QueryRequest();
			if (!Request) return {};

			EditorGraphCanvasLinkRequestResult Result;
			Result.SawRequest = true;
			Result.Decision = ResolveRequest(*Request);
			if (Result.Decision.Allowed)
				Result.Accepted = AcceptRequest();
			else RejectRequest();
			return Result;
		}

		template <typename BeginCreate, typename EndCreate, typename QueryLink, typename ResolveLink,
			typename AcceptLink, typename RejectLink, typename QueryNode, typename ResolveNode,
			typename AcceptNode, typename RejectNode>
		[[nodiscard]] EditorGraphCanvasCreateRequestResult ProcessEditorGraphCanvasCreateRequestFrame(
			BeginCreate&& Begin, EndCreate&& End, QueryLink&& QueryLinkRequest,
			ResolveLink&& ResolveLinkRequest, AcceptLink&& AcceptLinkRequest,
			RejectLink&& RejectLinkRequest, QueryNode&& QueryNodeRequest,
			ResolveNode&& ResolveNodeRequest, AcceptNode&& AcceptNodeRequest,
			RejectNode&& RejectNodeRequest, bool ObserveOnly = false,
			bool RetireObservedNode = false)
		{
			const bool Active = Begin();
			EditorGraphCanvasScopeEnd<std::remove_reference_t<EndCreate>> EndGuard{ End };
			if (!Active) return {};

			EditorGraphCanvasCreateRequestResult Result;
			if (const auto Link = QueryLinkRequest())
			{
				Result.SawLinkRequest = true;
				Result.LinkDecision = ResolveLinkRequest(*Link);
				if (ObserveOnly)
				{
					if (RetireObservedNode) RejectNodeRequest();
					return Result;
				}
				if (Result.LinkDecision.Allowed)
					Result.AcceptedLink = AcceptLinkRequest();
				else RejectLinkRequest();
				return Result;
			}

			if (const auto NodePin = QueryNodeRequest())
			{
				Result.SawNodeRequest = true;
				Result.SourcePin = *NodePin;
				if (ObserveOnly)
				{
					if (RetireObservedNode) RejectNodeRequest();
					return Result;
				}
				if (ResolveNodeRequest(*NodePin)) Result.AcceptedNode = AcceptNodeRequest();
				else RejectNodeRequest();
			}
			return Result;
		}
	}
}
