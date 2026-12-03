#include "Assets/CookedAssetCatalog.h"
#include "Core/Log.h"
#include "Runtime/CookedContentProvider.h"
#include "Network/SignalRelayNetwork.h"

#include <charconv>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string_view>
#include <thread>

namespace
{
	using namespace PulseForge;
	using namespace PulseForgeGame;

	bool HasText(const SignalRelayNetworkSnapshot& Snapshot, std::string_view Text)
	{
		return std::any_of(Snapshot.Text.begin(), Snapshot.Text.end(), [Text](const SignalRelayNetworkText& Entry)
			{ return Entry.Text.find(Text) != std::string::npos; });
	}

	bool WaitFor(SignalRelayNetworkClient& Client, const std::function<bool()>& Predicate)
	{
		using Clock = std::chrono::steady_clock;
		const auto Deadline = Clock::now() + std::chrono::seconds(30);
		while (Clock::now() < Deadline)
		{
			Client.Poll();
			if (!Client.GetRejection().empty())
			{
				std::cerr << "Signal Relay client rejected: " << Client.GetRejection() << '\n';
				return false;
			}
			if (Predicate()) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return Predicate();
	}

	int RunDriver(SignalRelayNetworkClient& Client)
	{
		if (!WaitFor(Client, [&Client] { return Client.IsReady() && Client.GetSnapshot().ConnectedPlayers >= 2; }))
		{
			std::cerr << "Signal Relay driver did not join a two-player session\n";
			return 3;
		}
		constexpr uint32_t RoundCount = 3;
		const auto PressInteract = [&Client](std::string_view ExpectedText)
		{
			if (!Client.SendInput({ .Interact = true })) return false;
			if (!WaitFor(Client, [&Client, ExpectedText] { return HasText(Client.GetSnapshot(), ExpectedText); })) return false;
			if (!Client.SendInput({})) return false;
			const uint64_t ReleaseTick = Client.GetSnapshot().Tick + 2;
			return WaitFor(Client, [&Client, ReleaseTick] { return Client.GetSnapshot().Tick >= ReleaseTick; });
		};
		const auto MoveForTicks = [&Client](SignalRelayInputState Input, uint64_t Ticks)
		{
			const uint64_t EndTick = Client.GetSnapshot().Tick + Ticks;
			if (!Client.SendInput(Input) || !WaitFor(Client, [&Client, EndTick] { return Client.GetSnapshot().Tick >= EndTick; }))
				return false;
			if (!Client.SendInput({})) return false;
			const uint64_t ReleaseTick = Client.GetSnapshot().Tick + 2;
			return WaitFor(Client, [&Client, ReleaseTick] { return Client.GetSnapshot().Tick >= ReleaseTick; });
		};

		for (uint32_t Round = 1; Round <= RoundCount; ++Round)
		{
			if (!PressInteract("SCORE 050") || !MoveForTicks({ .MoveX = 1.0f }, 75) || !PressInteract("SCORE 100") ||
				!MoveForTicks({ .MoveY = -1.0f }, 30) || !PressInteract("FINAL SCORE 200"))
			{
				std::cerr << "Signal Relay authoritative driver sequence did not complete round " << Round << '\n';
				return 4;
			}
			if (Round == RoundCount) continue;

			if (!MoveForTicks({}, 6) || !Client.SendInput({ .Retry = true }) ||
				!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "SCORE 000"); }) ||
				!Client.SendInput({}) ||
				!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "Restore both modules"); }) ||
				!MoveForTicks({}, 6))
			{
				std::cerr << "Signal Relay authoritative driver could not reset after round " << Round << '\n';
				return 5;
			}
		}
		std::cout << "PULSEFORGE_SIGNAL_RELAY_CLIENT=PASS role=driver completed_rounds=" << RoundCount
			<< " final_tick=" << Client.GetSnapshot().Tick << '\n';
		return 0;
	}

	int RunObserver(SignalRelayNetworkClient& Client)
	{
		if (!WaitFor(Client, [&Client] { return Client.IsReady() && Client.GetSnapshot().ConnectedPlayers >= 2; }))
		{
			std::cerr << "Signal Relay observer did not join a two-player session\n";
			return 3;
		}
		constexpr uint32_t RoundCount = 3;
		for (uint32_t Round = 1; Round <= RoundCount; ++Round)
		{
			if (!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "SCORE 050"); }) ||
				!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "SCORE 100"); }) ||
				!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "FINAL SCORE 200"); }))
			{
				std::cerr << "Signal Relay observer missed authoritative state in round " << Round << '\n';
				return 4;
			}
			if (Round == RoundCount) continue;
			if (!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "SCORE 000"); }) ||
				!WaitFor(Client, [&Client] { return HasText(Client.GetSnapshot(), "Restore both modules"); }))
			{
				std::cerr << "Signal Relay observer missed the reset after round " << Round << '\n';
				return 5;
			}
		}
		std::cout << "PULSEFORGE_SIGNAL_RELAY_CLIENT=PASS role=observer completed_rounds=" << RoundCount
			<< " final_tick=" << Client.GetSnapshot().Tick << '\n';
		return 0;
	}
}

int main(int ArgumentCount, char** ArgumentValues)
{
	using namespace PulseForge;
	using namespace PulseForgeGame;
	Log::Init();
	if (ArgumentCount != 7 || std::string_view(ArgumentValues[1]) != "--content-root" ||
		std::string_view(ArgumentValues[3]) != "--port" || std::string_view(ArgumentValues[5]) != "--role")
	{
		std::cerr << "Usage: SignalRelayNetworkProcessClient --content-root PATH --port PORT --role driver|observer\n";
		return 2;
	}
#if !defined(PF_BUILD_CONFIGURATION)
	std::cerr << "Signal Relay network client requires a configured build identity\n";
	return 2;
#else
	const std::string_view PortText(ArgumentValues[4]);
	uint32_t Port = 0;
	const auto [End, Error] = std::from_chars(PortText.data(), PortText.data() + PortText.size(), Port);
	if (Error != std::errc{} || End != PortText.data() + PortText.size() || Port == 0 || Port > 65535)
	{
		std::cerr << "Signal Relay server port is invalid\n";
		return 2;
	}
	const auto Configuration = ParseCookedBuildConfiguration(PF_BUILD_CONFIGURATION);
	if (!Configuration)
	{
		std::cerr << "Signal Relay client build configuration is invalid\n";
		return 2;
	}
	const CookedAssetCompatibility Compatibility{
		"Linux", "Vulkan", std::string(CookedRuntimeABIIdentifier), *Configuration };
	auto Content = CookedContentProvider::Open(std::filesystem::u8path(ArgumentValues[2]), Compatibility);
	if (!Content)
	{
		std::cerr << "Signal Relay client could not open cooked content: " << Content.error().Message << '\n';
		return 3;
	}
	auto Connected = SignalRelayNetworkClient::Connect("127.0.0.1", static_cast<uint16_t>(Port), *Content);
	if (!Connected)
	{
		std::cerr << "Signal Relay client could not connect: " << Connected.error().Message << '\n';
		return 3;
	}
	auto Client = std::move(*Connected);
	if (std::string_view(ArgumentValues[6]) == "driver") return RunDriver(*Client);
	if (std::string_view(ArgumentValues[6]) != "observer")
	{
		std::cerr << "Signal Relay network client role must be driver or observer\n";
		return 2;
	}
	return RunObserver(*Client);
#endif
}
