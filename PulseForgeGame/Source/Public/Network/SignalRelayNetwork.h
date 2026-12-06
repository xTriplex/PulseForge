#pragma once

#include "Core/Timestep.h"
#include "Runtime/CookedContentProvider.h"

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace PulseForgeGame
{
	struct SignalRelayNetworkError final
	{
		std::string Message;
	};

	struct SignalRelayInputState final
	{
		float MoveX = 0.0f;
		float MoveY = 0.0f;
		bool Interact = false;
		bool Retry = false;
	};

	struct SignalRelayNetworkEntity final
	{
		std::string Id;
		std::string Name;
		std::array<float, 3> Translation{};
	};

	struct SignalRelayNetworkText final
	{
		std::string Element;
		std::string Text;
	};

	struct SignalRelayNetworkSnapshot final
	{
		uint64_t Tick = 0;
		uint32_t ConnectedPlayers = 0;
		std::string ActiveScene;
		std::vector<SignalRelayNetworkEntity> Entities;
		std::vector<SignalRelayNetworkText> Text;
	};

	struct SignalRelayNetworkMetrics final
	{
		uint64_t ServerTicks = 0;
		uint64_t NetworkEventsProcessed = 0;
		uint64_t EventBudgetFilledUpdates = 0;
		uint64_t AcceptedInputPackets = 0;
		uint64_t RejectedMessages = 0;
		uint64_t ThrottledInputPackets = 0;
		uint64_t SnapshotPacketsAttempted = 0;
		uint64_t SnapshotPacketsQueued = 0;
		uint64_t SnapshotSendFailures = 0;
		uint64_t BytesSent = 0;
		uint64_t BytesReceived = 0;
		uint64_t PeakOutgoingQueueCommands = 0;
		uint64_t PeakOutgoingQueueBytes = 0;
		uint64_t MaximumUpdateMicroseconds = 0;
		uint64_t TotalUpdateMicroseconds = 0;
		uint32_t PeakConnectedPlayers = 0;
		uint32_t MaximumRoundTripTimeMilliseconds = 0;
		uint32_t MaximumPacketLossPartsPerMillion = 0;
	};

	// The Signal Relay server owns the only authoritative PlayerSession. Connected clients submit bounded,
	// game-specific input state; the server maps it through the cooked action map and advances the normal runtime.
	class SignalRelayDedicatedServer final
	{
	public:
		static constexpr size_t MaximumPlayers = 4;

		[[nodiscard]] static std::expected<std::unique_ptr<SignalRelayDedicatedServer>, SignalRelayNetworkError> Create(
			std::shared_ptr<const PulseForge::CookedContentProvider> Content,
			uint16_t Port,
			size_t PlayerLimit = MaximumPlayers,
			bool EnableMetrics = false);
		~SignalRelayDedicatedServer();
		SignalRelayDedicatedServer(const SignalRelayDedicatedServer&) = delete;
		SignalRelayDedicatedServer& operator=(const SignalRelayDedicatedServer&) = delete;

		[[nodiscard]] uint16_t GetPort() const noexcept;
		[[nodiscard]] uint32_t GetConnectedPlayers() const noexcept;
		[[nodiscard]] const SignalRelayNetworkSnapshot& GetSnapshot() const noexcept;
		// Returns and resets bounded counters accumulated since the previous sample. Call on the server thread.
		[[nodiscard]] SignalRelayNetworkMetrics TakeMetrics() noexcept;
		[[nodiscard]] std::expected<void, SignalRelayNetworkError> Advance(PulseForge::Timestep DeltaTime);
		void Stop() noexcept;

	private:
		struct Impl;
		explicit SignalRelayDedicatedServer(std::unique_ptr<Impl> Implementation);
		std::unique_ptr<Impl> m_Impl;
	};

	// A small runtime client endpoint used by the cooked Player and loopback integration tests. It never owns
	// gameplay state; snapshots are server-authored and input is accepted only after the content handshake.
	class SignalRelayNetworkClient final
	{
	public:
		[[nodiscard]] static std::expected<std::unique_ptr<SignalRelayNetworkClient>, SignalRelayNetworkError> Connect(
			std::string_view Host,
			uint16_t Port,
			std::shared_ptr<const PulseForge::CookedContentProvider> Content);
		~SignalRelayNetworkClient();
		SignalRelayNetworkClient(const SignalRelayNetworkClient&) = delete;
		SignalRelayNetworkClient& operator=(const SignalRelayNetworkClient&) = delete;

		[[nodiscard]] bool IsReady() const noexcept;
		[[nodiscard]] uint32_t GetPlayerNumber() const noexcept;
		[[nodiscard]] const std::string& GetRejection() const noexcept;
		[[nodiscard]] const SignalRelayNetworkSnapshot& GetSnapshot() const noexcept;
		[[nodiscard]] std::expected<void, SignalRelayNetworkError> SendInput(const SignalRelayInputState& Input);
		void Poll() noexcept;
		void Disconnect() noexcept;

	private:
		struct Impl;
		explicit SignalRelayNetworkClient(std::unique_ptr<Impl> Implementation);
		std::unique_ptr<Impl> m_Impl;
	};
} // namespace PulseForgeGame
