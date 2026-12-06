#include "Network/SignalRelayNetwork.h"

#include "Assets/CookedAssetCatalog.h"
#include "Audio/AudioEngine.h"
#include "Core/BoundedInput.h"
#include "Input/GameplayInput.h"
#include "Runtime/PlayerSession.h"
#include "Scene/Scene.h"

#include <enet/enet.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace PulseForgeGame
{
	namespace
	{
		using Json = nlohmann::json;
		using namespace PulseForge;

		constexpr uint32_t ProtocolVersion = 2;
		constexpr size_t MaximumMessageBytes = 64 * 1024;
		constexpr size_t MaximumNetworkEventsPerUpdate = 128;
		constexpr size_t MaximumInputPacketsPerPeerPerUpdate = 4;
		constexpr size_t MaximumPendingHandshakePeers = 8;
		constexpr uint64_t InputTimeoutTicks = 120;
		constexpr InputWindowID ServerInputWindow = 0x5349474e414c524cull;
		constexpr uint8_t MoveNorth = 1u << 0;
		constexpr uint8_t MoveEast = 1u << 1;
		constexpr uint8_t MoveSouth = 1u << 2;
		constexpr uint8_t MoveWest = 1u << 3;
		constexpr uint8_t Interact = 1u << 4;
		constexpr uint8_t Retry = 1u << 5;

		std::mutex EnetMutex;
		size_t EnetUsers = 0;

		class EnetRuntime final
		{
		public:
			EnetRuntime()
			{
				std::scoped_lock Lock(EnetMutex);
				if (EnetUsers == 0 && enet_initialize() != 0) return;
				++EnetUsers;
				m_Initialized = true;
			}

			~EnetRuntime()
			{
				if (!m_Initialized) return;
				std::scoped_lock Lock(EnetMutex);
				if (--EnetUsers == 0) enet_deinitialize();
			}

			[[nodiscard]] bool IsInitialized() const noexcept { return m_Initialized; }

		private:
			bool m_Initialized = false;
		};

		SignalRelayNetworkError Error(std::string Message)
		{
			return { std::move(Message) };
		}

		bool HasExactFields(const Json& Value, std::initializer_list<std::string_view> Fields)
		{
			if (!Value.is_object() || Value.size() != Fields.size()) return false;
			for (const std::string_view Field : Fields)
				if (!Value.contains(Field)) return false;
			return true;
		}

		std::expected<std::string, SignalRelayNetworkError> GetContentIdentity(const CookedContentProvider& Content)
		{
			const std::filesystem::path ManifestPath = Content.GetContentRoot() / CookedAssetCatalog::ManifestFileName;
			std::ifstream Input(ManifestPath, std::ios::binary);
			if (!Input) return std::unexpected(Error("Could not read the cooked manifest for the multiplayer content handshake"));
			auto Bytes = Detail::ReadBoundedInput(Input, CookedAssetCatalog::MaximumManifestBytes);
			if (!Bytes) return std::unexpected(Error("Cooked manifest exceeded its size limit during the multiplayer handshake"));
			Json Manifest;
			try { Manifest = Json::parse(*Bytes); }
			catch (const Json::exception&)
			{
				return std::unexpected(Error("Could not decode the cooked manifest for the multiplayer content handshake"));
			}
			if (!Manifest.is_object() || !Manifest.contains("entries") || !Manifest["entries"].is_array())
				return std::unexpected(Error("Cooked manifest has no product entries for the multiplayer content handshake"));
			// The catalog has already validated this manifest and its local payload paths.
			// A different platform changes only the target tag and generation-prefixed payload paths;
			// the product identities, digests, and gameplay metadata must still agree exactly.
			Manifest.erase("targetPlatform");
			for (Json& Entry : Manifest["entries"])
			{
				if (!Entry.is_object() || !Entry.contains("digest") || !Entry["digest"].is_string())
					return std::unexpected(Error("Cooked manifest has an invalid product identity"));
				Entry.erase("payload");
			}
			auto& Entries = Manifest["entries"];
			std::sort(Entries.begin(), Entries.end(), [](const Json& Left, const Json& Right)
				{ return Left.dump() < Right.dump(); });
			const std::string Canonical = Manifest.dump();
			const auto RawBytes = std::as_bytes(std::span(Canonical.data(), Canonical.size()));
			const CookedAssetDigest Digest = CookedAssetCatalog::ComputePayloadDigest(RawBytes);
			if (Digest.Algorithm.empty() || Digest.Value.empty())
				return std::unexpected(Error("Could not fingerprint cooked content for the multiplayer handshake"));
			return Digest.Algorithm + ":" + Digest.Value;
		}

		std::expected<Json, SignalRelayNetworkError> BuildIdentity(const CookedContentProvider& Content)
		{
			auto ContentIdentity = GetContentIdentity(Content);
			if (!ContentIdentity) return std::unexpected(ContentIdentity.error());
			const CookedAssetCompatibility& Compatibility = Content.GetCompatibility();
			return Json{
				{ "projectId", Content.GetProjectID().ToString() },
				{ "content", *ContentIdentity },
				{ "renderer", Compatibility.RendererBackend },
				{ "runtimeAbi", Compatibility.RuntimeABI },
				{ "configuration", GetCookedBuildConfigurationName(Compatibility.Configuration) }
			};
		}

		Json MakeMessage(std::string_view Type)
		{
			return Json{ { "protocol", ProtocolVersion }, { "type", Type } };
		}

		bool SendJson(ENetPeer* Peer, const Json& Message, enet_uint32 Flags)
		{
			const std::string Bytes = Message.dump();
			if (Bytes.empty() || Bytes.size() > MaximumMessageBytes) return false;
			ENetPacket* Packet = enet_packet_create(Bytes.data(), Bytes.size(), Flags);
			if (!Packet) return false;
			if (enet_peer_send(Peer, 0, Packet) != 0)
			{
				enet_packet_destroy(Packet);
				return false;
			}
			return true;
		}

		uint64_t GetOutgoingQueueBytes(ENetList* Queue) noexcept
		{
			uint64_t Bytes = 0;
			for (ENetListIterator It = enet_list_begin(Queue); It != enet_list_end(Queue); It = enet_list_next(It))
			{
				const auto* Command = reinterpret_cast<const ENetOutgoingCommand*>(It);
				if (Command->packet) Bytes += Command->packet->dataLength;
			}
			return Bytes;
		}

		std::optional<Json> ParseMessage(const ENetPacket* Packet)
		{
			if (!Packet || Packet->dataLength == 0 || Packet->dataLength > MaximumMessageBytes) return std::nullopt;
			try
			{
				Json Message = Json::parse(Packet->data, Packet->data + Packet->dataLength);
				if (!Message.is_object() || !Message.contains("type") || !Message["type"].is_string() ||
					!Message.contains("protocol") || !Message["protocol"].is_number_unsigned() ||
					Message["protocol"].get<uint32_t>() != ProtocolVersion)
					return std::nullopt;
				return Message;
			}
			catch (const Json::exception&)
			{
				return std::nullopt;
			}
		}

		struct RelayControls final
		{
			std::array<InputControl, 6> Controls{};
		};

		std::expected<ActionBinding, SignalRelayNetworkError> FindBinding(
			const GameplayActionMap& Map, std::string_view ActionID, ActionValueType Type, std::string_view BindingID)
		{
			const auto Action = std::find_if(Map.Actions.begin(), Map.Actions.end(), [ActionID](const GameplayActionDefinition& Candidate)
				{ return Candidate.Id == ActionID; });
			if (Action == Map.Actions.end() || Action->Type != Type || Action->Context != InputContext::Gameplay)
				return std::unexpected(Error("Cooked Signal Relay input map does not contain the required gameplay action '" +
					std::string(ActionID) + "'"));
			const auto Binding = std::find_if(Action->Bindings.begin(), Action->Bindings.end(), [BindingID](const ActionBinding& Candidate)
				{ return Candidate.Id == BindingID; });
			if (Binding == Action->Bindings.end() || Binding->Kind != ActionBindingKind::Button ||
				Binding->Primary.Device != InputDevice::Keyboard || Binding->ModifierCount != 0)
				return std::unexpected(Error("Cooked Signal Relay binding '" + std::string(BindingID) + "' is unsupported"));
			return *Binding;
		}

		std::expected<RelayControls, SignalRelayNetworkError> ResolveRelayControls(const GameplayActionMap& Map)
		{
			const auto Move = std::find_if(Map.Actions.begin(), Map.Actions.end(), [](const GameplayActionDefinition& Action)
				{ return Action.Id == "relay.move"; });
			if (Move == Map.Actions.end() || Move->Type != ActionValueType::Axis2D || Move->Context != InputContext::Gameplay)
				return std::unexpected(Error("Cooked Signal Relay input map is missing its relay.move gameplay action"));
			RelayControls Result;
			const std::array<std::pair<std::string_view, std::array<float, 2>>, 4> Directions{{
				{ "relay.move.w", { 0.0f, -1.0f } }, { "relay.move.d", { 1.0f, 0.0f } },
				{ "relay.move.s", { 0.0f, 1.0f } }, { "relay.move.a", { -1.0f, 0.0f } }
			}};
			for (size_t Index = 0; Index < Directions.size(); ++Index)
			{
				const auto Binding = std::find_if(Move->Bindings.begin(), Move->Bindings.end(), [&Directions, Index](const ActionBinding& Candidate)
					{ return Candidate.Id == Directions[Index].first; });
				if (Binding == Move->Bindings.end() || Binding->Kind != ActionBindingKind::Button ||
					Binding->Primary.Device != InputDevice::Keyboard || Binding->ModifierCount != 0 ||
					Binding->ScaleX != Directions[Index].second[0] || Binding->ScaleY != Directions[Index].second[1])
					return std::unexpected(Error("Cooked Signal Relay movement bindings do not match the supported four-direction contract"));
				Result.Controls[Index] = Binding->Primary;
			}
			auto InteractBinding = FindBinding(Map, "relay.interact", ActionValueType::Digital, "relay.interact.space");
			auto RetryBinding = FindBinding(Map, "relay.retry", ActionValueType::Digital, "relay.retry.r");
			if (!InteractBinding) return std::unexpected(InteractBinding.error());
			if (!RetryBinding) return std::unexpected(RetryBinding.error());
			Result.Controls[4] = InteractBinding->Primary;
			Result.Controls[5] = RetryBinding->Primary;
			return Result;
		}

		bool ReadSnapshot(const Json& Message, SignalRelayNetworkSnapshot& Snapshot)
		{
			if (!HasExactFields(Message, { "protocol", "type", "tick", "connectedPlayers", "activeScene", "entities", "text" }) ||
				Message["type"] != "snapshot" || !Message["tick"].is_number_unsigned() ||
				!Message["connectedPlayers"].is_number_unsigned() || !Message["activeScene"].is_string() ||
				!Message["entities"].is_array() || Message["entities"].size() > 512 ||
				!Message["text"].is_array() || Message["text"].size() > 64)
				return false;
			SignalRelayNetworkSnapshot Candidate;
			Candidate.Tick = Message["tick"].get<uint64_t>();
			Candidate.ConnectedPlayers = Message["connectedPlayers"].get<uint32_t>();
			Candidate.ActiveScene = Message["activeScene"].get<std::string>();
			Candidate.Entities.reserve(Message["entities"].size());
			for (const Json& Entry : Message["entities"])
			{
				if (!HasExactFields(Entry, { "id", "name", "translation" }) || !Entry["id"].is_string() ||
					!Entry["name"].is_string() || !Entry["translation"].is_array() || Entry["translation"].size() != 3)
					return false;
				SignalRelayNetworkEntity Entity;
				Entity.Id = Entry["id"].get<std::string>();
				Entity.Name = Entry["name"].get<std::string>();
				for (size_t Axis = 0; Axis < 3; ++Axis)
				{
					if (!Entry["translation"][Axis].is_number()) return false;
					const double Value = Entry["translation"][Axis].get<double>();
					if (!std::isfinite(Value) || std::abs(Value) > (std::numeric_limits<float>::max)()) return false;
					Entity.Translation[Axis] = static_cast<float>(Value);
				}
				Candidate.Entities.push_back(std::move(Entity));
			}
			Candidate.Text.reserve(Message["text"].size());
			for (const Json& Entry : Message["text"])
			{
				if (!HasExactFields(Entry, { "element", "text" }) || !Entry["element"].is_string() ||
					!Entry["text"].is_string() || Entry["text"].get_ref<const std::string&>().size() > 512)
					return false;
				Candidate.Text.push_back({ Entry["element"].get<std::string>(), Entry["text"].get<std::string>() });
			}
			Snapshot = std::move(Candidate);
			return true;
		}

		std::expected<Json, SignalRelayNetworkError> BuildSnapshotMessage(
			const PlayerSession& Session, uint64_t Tick, uint32_t ConnectedPlayers, SignalRelayNetworkSnapshot& Output)
		{
			Json Message = MakeMessage("snapshot");
			Message["tick"] = Tick;
			Message["connectedPlayers"] = ConnectedPlayers;
			Message["activeScene"] = Session.GetActiveSceneAsset()
				? Session.GetActiveSceneAsset()->ToString() : std::string{};
			Message["entities"] = Json::array();
			Output = {};
			Output.Tick = Tick;
			Output.ConnectedPlayers = ConnectedPlayers;
			Output.ActiveScene = Message["activeScene"].get<std::string>();
			if (const Scene* SceneValue = Session.GetActiveScene())
			{
				const std::vector<Entity> Entities = SceneValue->GetEntities();
				if (Entities.size() > 512)
					return std::unexpected(Error("Signal Relay scene exceeds the replicated entity limit"));
				for (const Entity& Current : Entities)
				{
					const auto Transform = Current.GetTransform();
					if (!Transform || !std::isfinite(Transform->Translation.x) || !std::isfinite(Transform->Translation.y) ||
						!std::isfinite(Transform->Translation.z))
						return std::unexpected(Error("Signal Relay snapshot encountered an invalid entity transform"));
					std::string Name;
					if (const auto Tag = Current.GetTag(); Tag) Name = Tag->Name;
					Json EntityValue{
						{ "id", Current.GetUUID().ToString() }, { "name", Name },
						{ "translation", { Transform->Translation.x, Transform->Translation.y, Transform->Translation.z } }
					};
					Message["entities"].push_back(EntityValue);
					Output.Entities.push_back({ Current.GetUUID().ToString(), std::move(Name), {
						Transform->Translation.x, Transform->Translation.y, Transform->Translation.z } });
				}
			}
			Message["text"] = Json::array();
			for (const RuntimeUIDrawCommand& Command : Session.GetRuntimeUIDrawCommands())
			{
				if (Output.Text.size() >= 64) return std::unexpected(Error("Signal Relay UI exceeds the replicated text item limit"));
				if (Command.Text.size() > 512) return std::unexpected(Error("Signal Relay UI text exceeds the replicated string limit"));
				Message["text"].push_back({ { "element", Command.Element.ToString() }, { "text", Command.Text } });
				Output.Text.push_back({ Command.Element.ToString(), Command.Text });
			}
			if (Message.dump().size() > MaximumMessageBytes)
				return std::unexpected(Error("Signal Relay snapshot exceeds the 64 KiB protocol limit"));
			return Message;
		}

		bool SequenceIsNewer(uint64_t Candidate, uint64_t Previous) noexcept
		{
			return Candidate != 0 && Candidate > Previous;
		}
	} // namespace

	struct SignalRelayDedicatedServer::Impl final
	{
		struct PeerState final
		{
			uint32_t PlayerNumber = 0;
			uint64_t LastInputSequence = 0;
			uint64_t LastInputTick = 0;
			uint32_t InputPacketsThisUpdate = 0;
			uint8_t InputMask = 0;
		};

		EnetRuntime Runtime;
		ENetHost* Host = nullptr;
		std::shared_ptr<const CookedContentProvider> Content;
		std::unique_ptr<GameplayInputService> GameplayInput;
		std::unique_ptr<PlayerSession> Session;
		RelayControls Controls;
		std::unordered_map<ENetPeer*, PeerState> Peers;
		SignalRelayNetworkSnapshot Snapshot;
		uint16_t Port = 0;
		size_t PlayerLimit = 0;
		uint64_t Tick = 0;
		uint8_t AppliedMask = 0;
		SignalRelayNetworkMetrics Metrics;
		bool MetricsEnabled = false;
		bool Running = true;

		~Impl()
		{
			if (Host) enet_host_destroy(Host);
		}

		void Reject(ENetPeer* Peer, std::string_view Message)
		{
			if (MetricsEnabled) ++Metrics.RejectedMessages;
			Json Response = MakeMessage("reject");
			Response["reason"] = Message;
			(void)SendJson(Peer, Response, ENET_PACKET_FLAG_RELIABLE);
			enet_peer_disconnect_later(Peer, 1);
		}

		void HandleHello(ENetPeer* Peer, const Json& Message)
		{
			if (!HasExactFields(Message, { "protocol", "type", "projectId", "content", "renderer", "runtimeAbi", "configuration" }) ||
				Message["type"] != "hello" || Peers.contains(Peer))
			{
				Reject(Peer, "Malformed or repeated handshake");
				return;
			}
			for (const std::string_view Field : { "projectId", "content", "renderer", "runtimeAbi", "configuration" })
				if (!Message[Field].is_string() || Message[Field].get_ref<const std::string&>().size() > 128)
				{
					Reject(Peer, "Invalid cooked content identity");
					return;
				}
			auto Identity = BuildIdentity(*Content);
			if (!Identity)
			{
				Reject(Peer, Identity.error().Message);
				return;
			}
			for (const std::string_view Field : { "projectId", "content", "renderer", "runtimeAbi", "configuration" })
				if (Message[Field] != (*Identity)[Field])
				{
					Reject(Peer, "Cooked project or content build does not match the authoritative server");
					return;
				}
			if (Peers.size() >= PlayerLimit)
			{
				Reject(Peer, "Authoritative session is full");
				return;
			}
			std::array<bool, SignalRelayDedicatedServer::MaximumPlayers + 1> Used{};
			for (const auto& [ExistingPeer, State] : Peers)
				if (State.PlayerNumber <= SignalRelayDedicatedServer::MaximumPlayers) Used[State.PlayerNumber] = true;
			uint32_t PlayerNumber = 1;
			while (PlayerNumber <= SignalRelayDedicatedServer::MaximumPlayers && Used[PlayerNumber]) ++PlayerNumber;
			if (PlayerNumber > SignalRelayDedicatedServer::MaximumPlayers)
			{
				Reject(Peer, "Authoritative session has no player slot");
				return;
			}
			Peers.emplace(Peer, PeerState{ .PlayerNumber = PlayerNumber });
			Json Welcome = MakeMessage("welcome");
			Welcome["playerNumber"] = PlayerNumber;
			Welcome["tick"] = Tick;
			if (!SendJson(Peer, Welcome, ENET_PACKET_FLAG_RELIABLE))
				Reject(Peer, "Could not send the authoritative session welcome");
		}

		void HandleInput(ENetPeer* Peer, const Json& Message)
		{
			auto Found = Peers.find(Peer);
			if (Found == Peers.end())
			{
				Reject(Peer, "Gameplay input arrived before the cooked content handshake");
				return;
			}
			PeerState& State = Found->second;
			if (State.InputPacketsThisUpdate >= MaximumInputPacketsPerPeerPerUpdate)
			{
				if (MetricsEnabled) ++Metrics.ThrottledInputPackets;
				return;
			}
			++State.InputPacketsThisUpdate;
			if (!HasExactFields(Message, { "protocol", "type", "sequence", "moveX", "moveY", "interact", "retry" }) ||
				Message["type"] != "input" || !Message["sequence"].is_number_unsigned() ||
				!Message["moveX"].is_number() || !Message["moveY"].is_number() ||
				!Message["interact"].is_boolean() || !Message["retry"].is_boolean())
			{
				Reject(Peer, "Gameplay input message has invalid fields");
				return;
			}
			const uint64_t Sequence = Message["sequence"].get<uint64_t>();
			const double MoveX = Message["moveX"].get<double>();
			const double MoveY = Message["moveY"].get<double>();
			if (!SequenceIsNewer(Sequence, State.LastInputSequence) || !std::isfinite(MoveX) || !std::isfinite(MoveY) ||
				MoveX < -1.0 || MoveX > 1.0 || MoveY < -1.0 || MoveY > 1.0)
			{
				Reject(Peer, "Gameplay input sequence or axis values are invalid");
				return;
			}
			uint8_t Mask = 0;
			if (MoveY < -0.5) Mask |= MoveNorth;
			if (MoveX > 0.5) Mask |= MoveEast;
			if (MoveY > 0.5) Mask |= MoveSouth;
			if (MoveX < -0.5) Mask |= MoveWest;
			if (Message["interact"].get<bool>()) Mask |= Interact;
			if (Message["retry"].get<bool>()) Mask |= Retry;
			State.LastInputSequence = Sequence;
			State.LastInputTick = Tick;
			State.InputMask = Mask;
			if (MetricsEnabled) ++Metrics.AcceptedInputPackets;
		}

		void PollEvents()
		{
			for (auto& [Peer, State] : Peers) State.InputPacketsThisUpdate = 0;
			ENetEvent Event{};
			size_t Count = 0;
			while (Count < MaximumNetworkEventsPerUpdate && enet_host_service(Host, &Event, 0) > 0)
			{
				++Count;
				if (MetricsEnabled) ++Metrics.NetworkEventsProcessed;
				switch (Event.type)
				{
				case ENET_EVENT_TYPE_CONNECT:
					Event.peer->data = nullptr;
					break;
				case ENET_EVENT_TYPE_DISCONNECT:
					Peers.erase(Event.peer);
					Event.peer->data = nullptr;
					break;
				case ENET_EVENT_TYPE_RECEIVE:
				{
					auto Message = ParseMessage(Event.packet);
					if (!Message) Reject(Event.peer, "Malformed or oversized protocol message");
					else if ((*Message)["type"] == "hello") HandleHello(Event.peer, *Message);
					else if ((*Message)["type"] == "input") HandleInput(Event.peer, *Message);
					else Reject(Event.peer, "Client message type is not valid in this state");
					enet_packet_destroy(Event.packet);
					break;
				}
				case ENET_EVENT_TYPE_NONE:
					break;
				}
			}
			if (MetricsEnabled && Count == MaximumNetworkEventsPerUpdate) ++Metrics.EventBudgetFilledUpdates;
		}

		std::expected<void, SignalRelayNetworkError> ApplyAggregateInput()
		{
			uint8_t Desired = 0;
			for (const auto& [Peer, State] : Peers)
				if (Tick - State.LastInputTick <= InputTimeoutTicks) Desired |= State.InputMask;
			for (size_t Index = 0; Index < Controls.Controls.size(); ++Index)
			{
				const uint8_t Bit = static_cast<uint8_t>(1u << Index);
				const bool WasHeld = (AppliedMask & Bit) != 0;
				const bool IsHeld = (Desired & Bit) != 0;
				if (WasHeld == IsHeld) continue;
				if (!GameplayInput->QueueEvent({ .Kind = IsHeld ? InputEventKind::Pressed : InputEventKind::Released,
					.Control = Controls.Controls[Index], .Window = ServerInputWindow }))
					return std::unexpected(Error("Authoritative gameplay input queue rejected a bounded player state change"));
			}
			AppliedMask = Desired;
			return {};
		}

		void BroadcastSnapshot(const Json& Message)
		{
			for (const auto& [Peer, State] : Peers)
			{
				const bool Sent = SendJson(Peer, Message, ENET_PACKET_FLAG_UNSEQUENCED);
				if (!MetricsEnabled) continue;
				++Metrics.SnapshotPacketsAttempted;
				if (Sent) ++Metrics.SnapshotPacketsQueued;
				else ++Metrics.SnapshotSendFailures;
			}
			if (MetricsEnabled) RecordQueueAndPeerMetrics();
			enet_host_flush(Host);
		}

		void RecordQueueAndPeerMetrics()
		{
			Metrics.PeakConnectedPlayers = (std::max)(Metrics.PeakConnectedPlayers,
				static_cast<uint32_t>(Peers.size()));
			for (size_t Index = 0; Index < Host->peerCount; ++Index)
			{
				ENetPeer& Peer = Host->peers[Index];
				if (Peer.state != ENET_PEER_STATE_CONNECTED) continue;
				const uint64_t CommandCount = enet_list_size(&Peer.outgoingCommands) +
					enet_list_size(&Peer.outgoingSendReliableCommands);
				const uint64_t QueuedBytes = GetOutgoingQueueBytes(&Peer.outgoingCommands) +
					GetOutgoingQueueBytes(&Peer.outgoingSendReliableCommands);
				Metrics.PeakOutgoingQueueCommands = (std::max)(Metrics.PeakOutgoingQueueCommands, CommandCount);
				Metrics.PeakOutgoingQueueBytes = (std::max)(Metrics.PeakOutgoingQueueBytes, QueuedBytes);
				Metrics.MaximumRoundTripTimeMilliseconds = (std::max)(Metrics.MaximumRoundTripTimeMilliseconds,
					Peer.roundTripTime);
				const uint64_t PacketLossPartsPerMillion = static_cast<uint64_t>(Peer.packetLoss) * 1'000'000u /
					ENET_PEER_PACKET_LOSS_SCALE;
				Metrics.MaximumPacketLossPartsPerMillion = (std::max)(
					Metrics.MaximumPacketLossPartsPerMillion,
					static_cast<uint32_t>((std::min)(PacketLossPartsPerMillion,
						static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)()))));
			}
		}

		void RecordHostBytes() noexcept
		{
			Metrics.BytesSent += Host->totalSentData;
			Metrics.BytesReceived += Host->totalReceivedData;
			Host->totalSentData = 0;
			Host->totalSentPackets = 0;
			Host->totalReceivedData = 0;
			Host->totalReceivedPackets = 0;
		}
	};

	SignalRelayDedicatedServer::SignalRelayDedicatedServer(std::unique_ptr<Impl> Implementation)
		: m_Impl(std::move(Implementation))
	{
	}

	std::expected<std::unique_ptr<SignalRelayDedicatedServer>, SignalRelayNetworkError> SignalRelayDedicatedServer::Create(
		std::shared_ptr<const PulseForge::CookedContentProvider> Content,
		uint16_t Port,
		size_t PlayerLimit,
		bool EnableMetrics)
	{
		using namespace PulseForge;
		if (!Content) return std::unexpected(Error("Dedicated server requires validated cooked content"));
		if (PlayerLimit == 0 || PlayerLimit > MaximumPlayers)
			return std::unexpected(Error("Dedicated server player limit must be from one through four"));
		auto Implementation = std::make_unique<Impl>();
		if (!Implementation->Runtime.IsInitialized()) return std::unexpected(Error("Could not initialize ENet"));
		Implementation->Content = std::move(Content);
		Implementation->PlayerLimit = PlayerLimit;
		Implementation->MetricsEnabled = EnableMetrics;
		auto ActionMap = Implementation->Content->LoadGameplayInput(Implementation->Content->GetProjectID());
		if (!ActionMap) return std::unexpected(Error("Could not load cooked gameplay input: " + ActionMap.error().Message));
		auto Controls = ResolveRelayControls(*ActionMap);
		if (!Controls) return std::unexpected(Controls.error());
		Implementation->Controls = *Controls;
		Implementation->GameplayInput = std::make_unique<GameplayInputService>();
		if (auto Configured = Implementation->GameplayInput->SetActionMap(std::move(*ActionMap)); !Configured)
			return std::unexpected(Error("Could not configure authoritative gameplay input: " + Configured.error().Message));
		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntimeServices RuntimeServices{ .GameplayInput = Implementation->GameplayInput.get() };
		Implementation->Session = std::make_unique<PlayerSession>(Implementation->Content, RuntimeDescription, RuntimeServices);
		if (auto Started = Implementation->Session->Start(); !Started)
			return std::unexpected(Error("Could not start authoritative cooked PlayerSession: " + Started.error().Message));

		ENetAddress Address{};
		Address.host = ENET_HOST_ANY;
		Address.port = Port;
		Implementation->Host = enet_host_create(&Address, PlayerLimit + MaximumPendingHandshakePeers, 1, 0, 0);
		if (!Implementation->Host) return std::unexpected(Error("Could not bind the ENet authoritative session socket"));
		Implementation->Host->maximumPacketSize = MaximumMessageBytes;
		Implementation->Host->maximumWaitingData = MaximumMessageBytes * 8;
		ENetAddress BoundAddress{};
		if (enet_socket_get_address(Implementation->Host->socket, &BoundAddress) != 0)
			return std::unexpected(Error("Could not query the authoritative session's bound UDP port"));
		Implementation->Port = BoundAddress.port;
		if (Implementation->Port == 0) return std::unexpected(Error("ENet did not bind an authoritative UDP port"));
		SignalRelayNetworkSnapshot InitialSnapshot;
		auto Initial = BuildSnapshotMessage(*Implementation->Session, 0, 0, InitialSnapshot);
		if (!Initial) return std::unexpected(Initial.error());
		Implementation->Snapshot = std::move(InitialSnapshot);
		return std::unique_ptr<SignalRelayDedicatedServer>(
			new SignalRelayDedicatedServer(std::move(Implementation)));
	}

	SignalRelayDedicatedServer::~SignalRelayDedicatedServer() = default;

	uint16_t SignalRelayDedicatedServer::GetPort() const noexcept
	{
		return m_Impl ? m_Impl->Port : 0;
	}

	uint32_t SignalRelayDedicatedServer::GetConnectedPlayers() const noexcept
	{
		return m_Impl ? static_cast<uint32_t>(m_Impl->Peers.size()) : 0;
	}

	const SignalRelayNetworkSnapshot& SignalRelayDedicatedServer::GetSnapshot() const noexcept
	{
		static const SignalRelayNetworkSnapshot Empty;
		return m_Impl ? m_Impl->Snapshot : Empty;
	}

	SignalRelayNetworkMetrics SignalRelayDedicatedServer::TakeMetrics() noexcept
	{
		if (!m_Impl || !m_Impl->MetricsEnabled) return {};
		SignalRelayNetworkMetrics Metrics = m_Impl->Metrics;
		m_Impl->Metrics = {};
		return Metrics;
	}

	std::expected<void, SignalRelayNetworkError> SignalRelayDedicatedServer::Advance(PulseForge::Timestep DeltaTime)
	{
		using namespace PulseForge;
		if (!m_Impl || !m_Impl->Running) return std::unexpected(Error("Dedicated server is stopped"));
		const auto UpdateStarted = m_Impl->MetricsEnabled ? std::chrono::steady_clock::now() :
			std::chrono::steady_clock::time_point{};
		const double DeltaSeconds = DeltaTime.GetSeconds();
		if (!std::isfinite(DeltaSeconds) || DeltaSeconds <= 0.0 || DeltaSeconds > 0.25)
			return std::unexpected(Error("Dedicated server frame delta must be finite and in (0, 0.25]"));
		m_Impl->PollEvents();
		if (auto Applied = m_Impl->ApplyAggregateInput(); !Applied) return Applied;
		InputRoutingState Routing;
		Routing.FocusedWindow = ServerInputWindow;
		Routing.Contexts[0] = { .Context = InputContext::Gameplay, .Consumes = InputDeviceMask::All,
			.OwnerWindow = ServerInputWindow, .Active = true };
		Routing.ContextCount = 1;
		m_Impl->GameplayInput->PublishFrame(Routing);
		const auto Advanced = m_Impl->Session->Advance(DeltaTime);
		if (!Advanced) return std::unexpected(Error("Authoritative PlayerSession failed: " + Advanced.error().Message));
		++m_Impl->Tick;
		auto Message = BuildSnapshotMessage(*m_Impl->Session, m_Impl->Tick,
			static_cast<uint32_t>(m_Impl->Peers.size()), m_Impl->Snapshot);
		if (!Message) return std::unexpected(Message.error());
		m_Impl->BroadcastSnapshot(*Message);
		if (m_Impl->MetricsEnabled)
		{
			m_Impl->RecordQueueAndPeerMetrics();
			m_Impl->RecordHostBytes();
			const auto UpdateMicroseconds = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - UpdateStarted).count());
			++m_Impl->Metrics.ServerTicks;
			m_Impl->Metrics.TotalUpdateMicroseconds += UpdateMicroseconds;
			m_Impl->Metrics.MaximumUpdateMicroseconds = (std::max)(
				m_Impl->Metrics.MaximumUpdateMicroseconds, UpdateMicroseconds);
		}
		return {};
	}

	void SignalRelayDedicatedServer::Stop() noexcept
	{
		if (!m_Impl || !m_Impl->Running) return;
		m_Impl->Running = false;
		for (const auto& [Peer, State] : m_Impl->Peers) enet_peer_disconnect_now(Peer, 0);
		m_Impl->Peers.clear();
		if (m_Impl->Session) m_Impl->Session->Stop();
		if (m_Impl->Host)
		{
			enet_host_destroy(m_Impl->Host);
			m_Impl->Host = nullptr;
		}
	}

	struct SignalRelayNetworkClient::Impl final
	{
		EnetRuntime Runtime;
		ENetHost* Host = nullptr;
		ENetPeer* Peer = nullptr;
		std::shared_ptr<const PulseForge::CookedContentProvider> Content;
		Json Identity;
		SignalRelayNetworkSnapshot Snapshot;
		std::string Rejection;
		uint64_t Sequence = 0;
		uint32_t PlayerNumber = 0;
		bool Connected = false;
		bool Ready = false;
		bool Disconnected = false;

		~Impl()
		{
			if (Peer && !Disconnected) enet_peer_disconnect_now(Peer, 0);
			if (Host) enet_host_destroy(Host);
		}
	};

	SignalRelayNetworkClient::SignalRelayNetworkClient(std::unique_ptr<Impl> Implementation)
		: m_Impl(std::move(Implementation))
	{
	}

	std::expected<std::unique_ptr<SignalRelayNetworkClient>, SignalRelayNetworkError> SignalRelayNetworkClient::Connect(
		std::string_view HostName, uint16_t Port, std::shared_ptr<const PulseForge::CookedContentProvider> Content)
	{
		if (HostName.empty() || HostName.size() > 255 || Port == 0 || !Content)
			return std::unexpected(Error("Network client requires a host, port and validated cooked content"));
		auto Implementation = std::make_unique<Impl>();
		if (!Implementation->Runtime.IsInitialized()) return std::unexpected(Error("Could not initialize ENet"));
		Implementation->Content = std::move(Content);
		auto Identity = BuildIdentity(*Implementation->Content);
		if (!Identity) return std::unexpected(Identity.error());
		Implementation->Identity = std::move(*Identity);
		Implementation->Host = enet_host_create(nullptr, 1, 1, 0, 0);
		if (!Implementation->Host) return std::unexpected(Error("Could not create the ENet client host"));
		Implementation->Host->maximumPacketSize = MaximumMessageBytes;
		Implementation->Host->maximumWaitingData = MaximumMessageBytes * 8;
		ENetAddress Address{};
		Address.port = Port;
		const std::string TerminatedHost(HostName);
		if (enet_address_set_host(&Address, TerminatedHost.c_str()) != 0)
			return std::unexpected(Error("Could not resolve multiplayer server host '" + TerminatedHost + "'"));
		Implementation->Peer = enet_host_connect(Implementation->Host, &Address, 1, ProtocolVersion);
		if (!Implementation->Peer) return std::unexpected(Error("Could not create the ENet server connection"));
		return std::unique_ptr<SignalRelayNetworkClient>(new SignalRelayNetworkClient(std::move(Implementation)));
	}

	SignalRelayNetworkClient::~SignalRelayNetworkClient() = default;

	bool SignalRelayNetworkClient::IsReady() const noexcept { return m_Impl && m_Impl->Ready; }
	uint32_t SignalRelayNetworkClient::GetPlayerNumber() const noexcept { return m_Impl ? m_Impl->PlayerNumber : 0; }
	const std::string& SignalRelayNetworkClient::GetRejection() const noexcept
	{
		static const std::string Empty;
		return m_Impl ? m_Impl->Rejection : Empty;
	}
	const SignalRelayNetworkSnapshot& SignalRelayNetworkClient::GetSnapshot() const noexcept
	{
		static const SignalRelayNetworkSnapshot Empty;
		return m_Impl ? m_Impl->Snapshot : Empty;
	}

	std::expected<void, SignalRelayNetworkError> SignalRelayNetworkClient::SendInput(const SignalRelayInputState& Input)
	{
		if (!m_Impl || !m_Impl->Ready || !m_Impl->Peer)
			return std::unexpected(Error("Network gameplay input requires an accepted content handshake"));
		if (!std::isfinite(Input.MoveX) || !std::isfinite(Input.MoveY) || Input.MoveX < -1.0f || Input.MoveX > 1.0f ||
			Input.MoveY < -1.0f || Input.MoveY > 1.0f)
			return std::unexpected(Error("Network movement axes must be finite values in [-1, 1]"));
		if (m_Impl->Sequence == (std::numeric_limits<uint64_t>::max)())
			return std::unexpected(Error("Network input sequence exhausted"));
		Json Message = MakeMessage("input");
		Message["sequence"] = ++m_Impl->Sequence;
		Message["moveX"] = Input.MoveX;
		Message["moveY"] = Input.MoveY;
		Message["interact"] = Input.Interact;
		Message["retry"] = Input.Retry;
		if (!SendJson(m_Impl->Peer, Message, ENET_PACKET_FLAG_UNSEQUENCED))
			return std::unexpected(Error("Could not queue the bounded network input packet"));
		enet_host_flush(m_Impl->Host);
		return {};
	}

	void SignalRelayNetworkClient::Poll() noexcept
	{
		if (!m_Impl || !m_Impl->Host || m_Impl->Disconnected) return;
		ENetEvent Event{};
		for (size_t Count = 0; Count < MaximumNetworkEventsPerUpdate && enet_host_service(m_Impl->Host, &Event, 0) > 0; ++Count)
		{
			switch (Event.type)
			{
			case ENET_EVENT_TYPE_CONNECT:
				m_Impl->Connected = true;
			{
				Json Hello = MakeMessage("hello");
				for (auto It = m_Impl->Identity.begin(); It != m_Impl->Identity.end(); ++It) Hello[It.key()] = It.value();
				if (!SendJson(Event.peer, Hello, ENET_PACKET_FLAG_RELIABLE))
				{
					m_Impl->Rejection = "Could not send cooked content handshake";
					enet_peer_disconnect_later(Event.peer, 1);
				}
				break;
			}
			case ENET_EVENT_TYPE_DISCONNECT:
				if (m_Impl->Ready && m_Impl->Rejection.empty())
					m_Impl->Rejection = "The authoritative server closed the connection";
				m_Impl->Connected = false;
				m_Impl->Ready = false;
				m_Impl->Disconnected = true;
				m_Impl->Peer = nullptr;
				break;
			case ENET_EVENT_TYPE_RECEIVE:
			{
				auto Message = ParseMessage(Event.packet);
				if (!Message) m_Impl->Rejection = "Server sent a malformed protocol message";
				else if ((*Message)["type"] == "welcome" &&
					HasExactFields(*Message, { "protocol", "type", "playerNumber", "tick" }) &&
					(*Message)["playerNumber"].is_number_unsigned() && (*Message)["tick"].is_number_unsigned())
				{
					const uint32_t Number = (*Message)["playerNumber"].get<uint32_t>();
					if (Number >= 1 && Number <= SignalRelayDedicatedServer::MaximumPlayers)
					{
						m_Impl->PlayerNumber = Number;
						m_Impl->Ready = true;
					}
					else m_Impl->Rejection = "Server assigned an invalid player number";
				}
				else if ((*Message)["type"] == "reject" && HasExactFields(*Message, { "protocol", "type", "reason" }) &&
					(*Message)["reason"].is_string())
				{
					m_Impl->Rejection = (*Message)["reason"].get<std::string>();
					m_Impl->Ready = false;
					enet_peer_disconnect_later(Event.peer, 1);
				}
				else if ((*Message)["type"] == "snapshot")
				{
					SignalRelayNetworkSnapshot Candidate;
					if (!ReadSnapshot(*Message, Candidate)) m_Impl->Rejection = "Server snapshot failed validation";
					else if (Candidate.Tick > m_Impl->Snapshot.Tick) m_Impl->Snapshot = std::move(Candidate);
				}
				else m_Impl->Rejection = "Server message type is invalid in this state";
				enet_packet_destroy(Event.packet);
				break;
			}
			case ENET_EVENT_TYPE_NONE:
				break;
			}
		}
	}

	void SignalRelayNetworkClient::Disconnect() noexcept
	{
		if (!m_Impl || !m_Impl->Peer || m_Impl->Disconnected) return;
		enet_peer_disconnect(m_Impl->Peer, 0);
		enet_host_flush(m_Impl->Host);
		m_Impl->Ready = false;
	}
} // namespace PulseForgeGame
