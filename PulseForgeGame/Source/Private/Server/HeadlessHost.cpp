#include "Audio/AudioEngine.h"
#include "Core/BoundedInput.h"
#include "Core/Log.h"
#include "Runtime/CookedContentProvider.h"
#include "Runtime/PlayerSession.h"
#include "Scene/Scene.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	using namespace PulseForge;
	using Json = nlohmann::json;

	constexpr size_t MaximumTraceBytes = 4 * 1024 * 1024;
	constexpr size_t MaximumTraceEvents = 4096;
	constexpr uint64_t MaximumSimulationFrames = 1'000'000;

	struct ScheduledInput final
	{
		uint64_t Frame = 0;
		InputEvent Event;
	};

	struct Replay final
	{
		uint64_t FrameCount = 0;
		double FrameDeltaSeconds = 1.0 / 60.0;
		std::vector<ScheduledInput> Events;
	};

	struct Arguments final
	{
		std::filesystem::path ContentRoot;
		std::filesystem::path InputTrace;
	};

	std::optional<uint64_t> ReadUnsignedInteger(const Json& Value)
	{
		if (Value.is_number_unsigned()) return Value.get<uint64_t>();
		if (!Value.is_number_integer()) return std::nullopt;
		const int64_t SignedValue = Value.get<int64_t>();
		if (SignedValue < 0) return std::nullopt;
		return static_cast<uint64_t>(SignedValue);
	}

	std::optional<double> ReadFiniteNumber(const Json& Value)
	{
		if (!Value.is_number()) return std::nullopt;
		const double Number = Value.get<double>();
		return std::isfinite(Number) ? std::optional<double>(Number) : std::nullopt;
	}

	std::expected<Arguments, std::string> ParseArguments(int Count, char** Values)
	{
		Arguments Parsed;
		for (int Index = 1; Index < Count; ++Index)
		{
			const std::string_view Option = Values[Index];
			if (Option != "--content-root" && Option != "--input-trace")
				return std::unexpected("Unknown option: " + std::string(Option));
			if (Index + 1 >= Count) return std::unexpected("Missing value for " + std::string(Option));
			const std::filesystem::path Value = std::filesystem::u8path(Values[++Index]);
			if (Option == "--content-root") Parsed.ContentRoot = Value;
			else Parsed.InputTrace = Value;
		}
		if (Parsed.ContentRoot.empty() || Parsed.InputTrace.empty())
			return std::unexpected(
				"Usage: PulseForgeHeadlessHost --content-root <cooked-content> --input-trace <bounded JSON trace>");
		return Parsed;
	}

	std::expected<Replay, std::string> LoadReplay(const std::filesystem::path& Path)
	{
		std::ifstream Input(Path, std::ios::binary);
		if (!Input) return std::unexpected("Could not open input trace: " + Path.string());
		auto Bytes = Detail::ReadBoundedInput(Input, MaximumTraceBytes);
		if (!Bytes) return std::unexpected("Input trace exceeds the 4 MiB limit or could not be read");

		Json Document;
		try
		{
			Document = Json::parse(*Bytes);
		}
		catch (const Json::exception& Error)
		{
			return std::unexpected("Input trace JSON is invalid: " + std::string(Error.what()));
		}
		if (!Document.is_object() || !Document.contains("format") || !Document["format"].is_string() ||
			Document["format"].get<std::string>() != "PulseForgeHeadlessInputTrace")
			return std::unexpected("Input trace format must be PulseForgeHeadlessInputTrace");
		const auto Version = Document.contains("version")
			? ReadUnsignedInteger(Document["version"])
			: std::nullopt;
		if (!Version || *Version != 1)
			return std::unexpected("Input trace version must be the integer 1");

		Replay Parsed;
		if (!Document.contains("frameCount")) return std::unexpected("Input trace is missing frameCount");
		const auto FrameCount = ReadUnsignedInteger(Document["frameCount"]);
		if (!FrameCount || *FrameCount == 0 || *FrameCount > MaximumSimulationFrames)
			return std::unexpected("Input trace frameCount must be an integer from 1 through 1000000");
		Parsed.FrameCount = *FrameCount;
		if (Document.contains("frameDeltaSeconds"))
		{
			const auto Delta = ReadFiniteNumber(Document["frameDeltaSeconds"]);
			if (!Delta || *Delta <= 0.0 || *Delta > 0.25)
				return std::unexpected("frameDeltaSeconds must be finite and in (0, 0.25]");
			Parsed.FrameDeltaSeconds = *Delta;
		}
		if (!Document.contains("events") || !Document["events"].is_array())
			return std::unexpected("Input trace events must be an array");
		const Json& Events = Document["events"];
		if (Events.size() > MaximumTraceEvents)
			return std::unexpected("Input trace exceeds the 4096 event limit");

		uint64_t PreviousFrame = 0;
		bool HasPreviousFrame = false;
		Parsed.Events.reserve(Events.size());
		for (const Json& Entry : Events)
		{
			if (!Entry.is_object() || !Entry.contains("frame") || !Entry.contains("kind") || !Entry.contains("control"))
				return std::unexpected("Each input trace event needs frame, kind, and control fields");
			const auto Frame = ReadUnsignedInteger(Entry["frame"]);
			if (!Frame || *Frame >= Parsed.FrameCount || (HasPreviousFrame && *Frame < PreviousFrame))
				return std::unexpected("Input trace event frames must be ordered integers inside frameCount");
			PreviousFrame = *Frame;
			HasPreviousFrame = true;
			if (!Entry["kind"].is_string() || !Entry["control"].is_string())
				return std::unexpected("Input trace event kind and control must be strings");

			InputEvent Event;
			const std::string Kind = Entry["kind"].get<std::string>();
			if (Kind == "Pressed") Event.Kind = InputEventKind::Pressed;
			else if (Kind == "Released") Event.Kind = InputEventKind::Released;
			else if (Kind == "Value") Event.Kind = InputEventKind::Value;
			else return std::unexpected("Input trace event kind must be Pressed, Released, or Value");
			const auto Control = ParseInputControlName(Entry["control"].get<std::string>());
			if (!Control) return std::unexpected("Input trace contains an unknown named control");
			Event.Control = *Control;
			Event.Window = 1;
			if (Entry.contains("x"))
			{
				const auto X = ReadFiniteNumber(Entry["x"]);
				if (!X || *X < -std::numeric_limits<float>::max() || *X > std::numeric_limits<float>::max())
					return std::unexpected("Input trace x must be finite and representable as float");
				Event.X = static_cast<float>(*X);
			}
			if (Entry.contains("y"))
			{
				const auto Y = ReadFiniteNumber(Entry["y"]);
				if (!Y || *Y < -std::numeric_limits<float>::max() || *Y > std::numeric_limits<float>::max())
					return std::unexpected("Input trace y must be finite and representable as float");
				Event.Y = static_cast<float>(*Y);
			}
			Parsed.Events.push_back({ *Frame, Event });
		}
		return Parsed;
	}

	Json BuildSnapshot(const PlayerSession& Session, uint64_t FramesAdvanced)
	{
		Json Snapshot = Json::object();
		Snapshot["framesAdvanced"] = FramesAdvanced;
		Snapshot["audioBackend"] = "null";
		Snapshot["displayEnvironmentAbsent"] = std::getenv("DISPLAY") == nullptr && std::getenv("WAYLAND_DISPLAY") == nullptr;
		Snapshot["activeScene"] = Session.GetActiveSceneAsset()
			? Session.GetActiveSceneAsset()->ToString()
			: std::string{};
		Snapshot["entities"] = Json::array();
		if (const Scene* ActiveScene = Session.GetActiveScene())
		{
			for (const Entity& Current : ActiveScene->GetEntities())
			{
				Json EntitySnapshot = Json::object();
				EntitySnapshot["id"] = Current.GetUUID().ToString();
				if (const auto Tag = Current.GetTag()) EntitySnapshot["name"] = Tag->Name;
				if (const auto Transform = Current.GetTransform())
				{
					EntitySnapshot["translation"] = {
						Transform->Translation.x, Transform->Translation.y, Transform->Translation.z
					};
				}
				Snapshot["entities"].push_back(std::move(EntitySnapshot));
			}
		}
		Snapshot["ui"] = Json::array();
		for (const RuntimeUIDrawCommand& Command : Session.GetRuntimeUIDrawCommands())
			Snapshot["ui"].push_back({ { "element", Command.Element.ToString() }, { "text", Command.Text } });
		return Snapshot;
	}

	int Run(int Count, char** Values)
	{
		Log::Init();
		const auto ParsedArguments = ParseArguments(Count, Values);
		if (!ParsedArguments)
		{
			std::cerr << ParsedArguments.error() << '\n';
			return 2;
		}
		const auto ParsedReplay = LoadReplay(ParsedArguments->InputTrace);
		if (!ParsedReplay)
		{
			std::cerr << ParsedReplay.error() << '\n';
			return 3;
		}

#if !defined(PF_BUILD_CONFIGURATION)
		std::cerr << "Headless host requires an explicit cooked build configuration\n";
		return 4;
#else
		const auto Configuration = ParseCookedBuildConfiguration(PF_BUILD_CONFIGURATION);
		if (!Configuration)
		{
			std::cerr << "Headless host has an unsupported build configuration: " << Configuration.error() << '\n';
			return 4;
		}
		const CookedAssetCompatibility Compatibility{ "Linux", "Vulkan", std::string(CookedRuntimeABIIdentifier), *Configuration };
		auto OpenedProvider = CookedContentProvider::Open(ParsedArguments->ContentRoot, Compatibility);
		if (!OpenedProvider)
		{
			std::cerr << "Could not open cooked content: " << OpenedProvider.error().Message << '\n';
			return 5;
		}

		GameplayInputService GameplayInput;
		auto ActionMap = (*OpenedProvider)->LoadGameplayInput((*OpenedProvider)->GetProjectID());
		if (!ActionMap)
		{
			std::cerr << "Could not load the cooked project gameplay action map: " << ActionMap.error().Message << '\n';
			return 6;
		}
		if (const auto Configured = GameplayInput.SetActionMap(std::move(*ActionMap)); !Configured)
		{
			std::cerr << "Could not configure gameplay input: " << Configured.error().Message << '\n';
			return 6;
		}

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntimeServices RuntimeServices{ .GameplayInput = &GameplayInput };
		PlayerSession Session(*OpenedProvider, RuntimeDescription, RuntimeServices);
		if (const auto Started = Session.Start(); !Started)
		{
			std::cerr << "Could not start cooked headless session: " << Started.error().Message << '\n';
			return 7;
		}

		InputRoutingState Routing;
		Routing.FocusedWindow = 1;
		Routing.Contexts[0] = { InputContext::Gameplay, InputDeviceMask::All, 1, true };
		Routing.ContextCount = 1;
		size_t NextEvent = 0;
		for (uint64_t Frame = 0; Frame < ParsedReplay->FrameCount; ++Frame)
		{
			while (NextEvent < ParsedReplay->Events.size() && ParsedReplay->Events[NextEvent].Frame == Frame)
			{
				if (!GameplayInput.QueueEvent(ParsedReplay->Events[NextEvent].Event))
				{
					std::cerr << "Gameplay input queue rejected the bounded replay event at frame " << Frame << '\n';
					return 8;
				}
				++NextEvent;
			}
			GameplayInput.PublishFrame(Routing);
			const auto Advanced = Session.Advance(Timestep(ParsedReplay->FrameDeltaSeconds));
			if (!Advanced)
			{
				std::cerr << "Headless session failed at frame " << Frame << ": " << Advanced.error().Message << '\n';
				return 9;
			}
		}

		std::cout << "PULSEFORGE_HEADLESS_SNAPSHOT=" << BuildSnapshot(Session, ParsedReplay->FrameCount).dump() << '\n';
		Session.Stop();
		std::cout << "PULSEFORGE_HEADLESS_STOP=PASS\n";
		return 0;
#endif
	}
}

int main(int ArgumentCount, char** ArgumentValues)
{
	return Run(ArgumentCount, ArgumentValues);
}
