#include "Network/SignalRelayNetwork.h"

#include "Assets/CookedAssetCatalog.h"
#include "Core/Log.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <thread>

namespace
{
	using namespace PulseForge;
	using namespace PulseForgeGame;

	std::atomic_bool StopRequested = false;

	void HandleStopSignal(int) { StopRequested.store(true, std::memory_order_relaxed); }

	struct Arguments final
	{
		std::filesystem::path ContentRoot;
		uint16_t Port = 0;
	};

	std::expected<Arguments, std::string> ParseArguments(int Count, char** Values)
	{
		Arguments Result;
		bool HasContent = false;
		bool HasPort = false;
		for (int Index = 1; Index < Count; ++Index)
		{
			const std::string_view Option = Values[Index];
			if ((Option != "--content-root" && Option != "--port") || Index + 1 >= Count)
				return std::unexpected("Usage: PulseForgeDedicatedServer --content-root <cooked-content> [--port <0..65535>]");
			const std::string_view Value = Values[++Index];
			if (Option == "--content-root")
			{
				if (HasContent || Value.empty()) return std::unexpected("--content-root must be supplied once");
				HasContent = true;
				Result.ContentRoot = std::filesystem::u8path(Value);
				continue;
			}
			if (HasPort || Value.empty()) return std::unexpected("--port must be supplied at most once");
			uint32_t Port = 0;
			const auto [End, Error] = std::from_chars(Value.data(), Value.data() + Value.size(), Port);
			if (Error != std::errc{} || End != Value.data() + Value.size() || Port > 65535)
				return std::unexpected("--port must be an integer from zero through 65535");
			HasPort = true;
			Result.Port = static_cast<uint16_t>(Port);
		}
		if (!HasContent) return std::unexpected("--content-root is required");
		return Result;
	}

	int Run(int Count, char** Values)
	{
		Log::Init();
		const auto Parsed = ParseArguments(Count, Values);
		if (!Parsed)
		{
			std::cerr << Parsed.error() << '\n';
			return 2;
		}
#if !defined(PF_BUILD_CONFIGURATION)
		std::cerr << "Dedicated server requires an explicit cooked build configuration\n";
		return 3;
#else
		const auto Configuration = ParseCookedBuildConfiguration(PF_BUILD_CONFIGURATION);
		if (!Configuration)
		{
			std::cerr << "Unsupported cooked build configuration: " << Configuration.error() << '\n';
			return 3;
		}
		const CookedAssetCompatibility Compatibility{ "Linux", "Vulkan", std::string(CookedRuntimeABIIdentifier), *Configuration };
		auto Content = CookedContentProvider::Open(Parsed->ContentRoot, Compatibility);
		if (!Content)
		{
			std::cerr << "Could not open cooked server content: " << Content.error().Message << '\n';
			return 4;
		}
		auto Server = SignalRelayDedicatedServer::Create(*Content, Parsed->Port);
		if (!Server)
		{
			std::cerr << "Could not start authoritative Signal Relay server: " << Server.error().Message << '\n';
			return 5;
		}
		std::signal(SIGINT, HandleStopSignal);
		std::signal(SIGTERM, HandleStopSignal);
		std::cout << "PULSEFORGE_SERVER_READY=1 port=" << (*Server)->GetPort()
			<< " project=" << (*Content)->GetProjectID().ToString() << std::endl;

		using Clock = std::chrono::steady_clock;
		constexpr double FixedStep = 1.0 / 60.0;
		auto Previous = Clock::now();
		double Accumulator = 0.0;
		while (!StopRequested.load(std::memory_order_relaxed))
		{
			const auto Now = Clock::now();
			Accumulator += std::chrono::duration<double>(Now - Previous).count();
			Previous = Now;
			Accumulator = (std::min)(Accumulator, 0.25);
			uint32_t Steps = 0;
			while (Accumulator >= FixedStep && Steps < 4)
			{
				if (auto Advanced = (*Server)->Advance(Timestep(FixedStep)); !Advanced)
				{
					std::cerr << "Authoritative server update failed: " << Advanced.error().Message << '\n';
					(*Server)->Stop();
					return 6;
				}
				Accumulator -= FixedStep;
				++Steps;
			}
			if (Steps == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		(*Server)->Stop();
		std::cout << "PULSEFORGE_SERVER_STOP=PASS" << std::endl;
		return 0;
#endif
	}
}

int main(int ArgumentCount, char** ArgumentValues)
{
	return Run(ArgumentCount, ArgumentValues);
}
