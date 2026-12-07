#include "Assets/AssetCookService.h"
#include "Assets/AssetDependencyCatalog.h"
#include "Assets/Project.h"
#include "Audio/AudioEngine.h"
#include "Audio/AudioSession.h"
#include "Input/GameplayInput.h"
#if defined(PULSEFORGE_SIGNAL_RELAY_MULTIPLAYER_TEST)
#include "Network/SignalRelayNetwork.h"
#endif
#include "Runtime/CookedContentProvider.h"
#include "Runtime/PlayerSession.h"
#include "TestEngineSupport.h"

#include <cmath>
#include <filesystem>
#include <string>
#if defined(PULSEFORGE_SIGNAL_RELAY_MULTIPLAYER_TEST)
#include <array>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>
#include <vector>
#endif

namespace
{
	using namespace PulseForge;
	#if defined(PULSEFORGE_SIGNAL_RELAY_MULTIPLAYER_TEST)
	bool SignalRelayHudContains(const PulseForgeGame::SignalRelayNetworkSnapshot& State, std::string_view Text)
	{
		return std::any_of(State.Text.begin(), State.Text.end(), [Text](const PulseForgeGame::SignalRelayNetworkText& Entry)
			{ return Entry.Text.find(Text) != std::string::npos; });
	}
	#endif

	void TestSignalRelayCookedRound(TestRunner& Tests)
	{
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto TemporaryRoot = std::filesystem::canonical(std::filesystem::temp_directory_path(Error), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto Root = TemporaryRoot / ("PulseForge Signal Relay Cooked " + Identifier->ToString());
		struct Cleanup final
		{
			std::filesystem::path Path;
			~Cleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
		} CleanupRoot{ Root };
		const auto SourceProjectRoot =
			std::filesystem::path(PULSEFORGE_TEST_SOURCE_DIR) / "Samples" / "SignalRelay";
		const auto FixtureProjectRoot = Root / "SourceProject";
		std::filesystem::create_directories(Root, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		std::filesystem::copy(
			SourceProjectRoot, FixtureProjectRoot, std::filesystem::copy_options::recursive, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const std::filesystem::path ProjectFile = FixtureProjectRoot / "SignalRelay.pfproj";
		auto ProjectValue = Project::Open(ProjectFile);
		PF_CHECK(Tests, ProjectValue.has_value());
		if (!ProjectValue) return;
		const auto StartupScene = ProjectValue->GetDescription().StartScene;
		PF_CHECK(Tests, StartupScene.has_value());
		if (!StartupScene) return;

		auto Snapshot = AssetDependencyCatalogBuilder::Build(
			ProjectValue->GetRootPath(), ProjectValue->GetDescription().ID, 1);
		if (!Snapshot)
			std::cerr << "Signal Relay dependency catalog failed at " << Snapshot.error().Path.string() << ": " <<
				Snapshot.error().Message << '\n';
		PF_CHECK(Tests, Snapshot.has_value());
		if (!Snapshot) return;

		AssetCookRequest Request;
		Request.SourceSnapshot = *Snapshot;
		Request.SourceProjectFile = ProjectValue->GetFilePath();
		Request.StartupScene = *StartupScene;
		Request.DynamicRoots = { AssetID(0xa710000000004000ull, 0x8000000000000021ull) };
		Request.Compatibility = {
#if defined(_WIN32)
			"Windows",
#elif defined(__APPLE__)
			"macOS",
#else
			"Linux",
#endif
			"Vulkan", std::string(CookedRuntimeABIIdentifier), CookedBuildConfiguration::Debug };
		Request.OutputRoot = Root / "Content";
		const auto Cooked = AssetCookService::Cook(Request);
		PF_CHECK(Tests, Cooked.has_value());
		if (!Cooked) return;
		PF_CHECK(Tests, Cooked->ProductCount >= 10 && !Cooked->StagingCleanupPending);

		auto Provider = CookedContentProvider::Open(Request.OutputRoot, Request.Compatibility);
		PF_CHECK(Tests, Provider.has_value());
		if (!Provider) return;
		const UUID ProjectID = ProjectValue->GetDescription().ID;
		auto ActionMap = (*Provider)->LoadGameplayInput(ProjectID);
		PF_CHECK(Tests, ActionMap.has_value());
		if (!ActionMap) return;
		GameplayInputService GameplayInput;
		PF_CHECK(Tests, GameplayInput.SetActionMap(std::move(*ActionMap)).has_value());

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntimeServices RuntimeServices{ .GameplayInput = &GameplayInput };
		PlayerSession Session(*Provider, RuntimeDescription, RuntimeServices);
		const auto Started = Session.Start();
		PF_CHECK(Tests, Started.has_value());
		PF_CHECK(Tests, Session.IsRunning() && Session.IsCookedSession() && Session.GetProject() == nullptr);
		if (!Session.IsRunning()) return;

		const auto FindHudText = [&Session](std::string_view ElementText) -> std::string
		{
			const auto Element = UUID::Parse(ElementText);
			if (!Element) return {};
			for (const RuntimeUIDrawCommand& Command : Session.GetRuntimeUIDrawCommands())
				if (Command.Element == *Element) return Command.Text;
			return {};
		};
		const auto ModuleCount = [&Session]()
		{
			size_t Count = 0;
			const Scene* ActiveScene = Session.GetActiveScene();
			if (!ActiveScene) return Count;
			for (const Entity& Current : ActiveScene->GetEntities())
			{
				const auto Tag = Current.GetTag();
				if (Tag && Tag->Name == "Relay Module") ++Count;
			}
			return Count;
		};
		const auto BeaconID = UUID::Parse("a7110000-0000-4000-8000-000000000019");
		PF_CHECK(Tests, BeaconID.has_value());
		if (!BeaconID || !Session.GetActiveScene()) return;
		auto Beacon = Session.GetActiveScene()->FindEntity(*BeaconID);
		PF_CHECK(Tests, Beacon.has_value());
		if (!Beacon) return;
		auto* Audio = Session.GetAudioSession();
		PF_CHECK(Tests, Audio != nullptr);
		if (!Audio) return;
		PF_CHECK(Tests, Audio->GetEngine().GetMemoryStats().LivePlaybackCount == 0);
		InputRoutingState Routing;
		Routing.FocusedWindow = 1;
		Routing.Contexts[0] = { InputContext::Gameplay, InputDeviceMask::Keyboard, 1, true };
		Routing.ContextCount = 1;
		const auto AdvanceFrame = [&]()
		{
			GameplayInput.PublishFrame(Routing);
			return Session.Advance(Timestep(1.0 / 60.0)).has_value();
		};
		const auto SendKey = [&](InputKey Key)
		{
			const InputControl Control{ InputDevice::Keyboard, static_cast<uint16_t>(Key) };
			return GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = Control, .Window = 1 }) &&
				AdvanceFrame() && GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = Control, .Window = 1 }) &&
				AdvanceFrame();
		};

		PF_CHECK(Tests, ModuleCount() == 2);
		const auto InitialBeaconTransform = Beacon->GetTransform();
		PF_CHECK(Tests, InitialBeaconTransform && std::abs(InitialBeaconTransform->Translation.y - 2.4f) < 0.001f);
		PF_CHECK(Tests, AdvanceFrame());
		for (uint32_t Frame = 0; Frame < 30; ++Frame) PF_CHECK(Tests, AdvanceFrame());
		const auto BobbedBeaconTransform = Beacon->GetTransform();
		PF_CHECK(Tests, BobbedBeaconTransform && InitialBeaconTransform &&
			std::abs(BobbedBeaconTransform->Translation.x - InitialBeaconTransform->Translation.x) < 0.001f &&
			std::abs(BobbedBeaconTransform->Translation.z - InitialBeaconTransform->Translation.z) < 0.001f &&
			BobbedBeaconTransform->Translation.y > InitialBeaconTransform->Translation.y + 0.05f);
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  1 / 2    SCORE 050");
		PF_CHECK(Tests, Audio->GetEngine().GetMemoryStats().LivePlaybackCount > 0 &&
			Audio->GetEngine().GetMemoryStats().RetainedClipCount == 1);

		const InputControl MoveRight{ InputDevice::Keyboard, static_cast<uint16_t>(InputKey::D) };
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = MoveRight, .Window = 1 }));
		for (uint32_t Frame = 0; Frame < 75; ++Frame) PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = MoveRight, .Window = 1 }));
		PF_CHECK(Tests, AdvanceFrame());
		const auto PlayerID = UUID::Parse("a7110000-0000-4000-8000-000000000013");
		PF_CHECK(Tests, PlayerID.has_value());
		if (!PlayerID || !Session.GetActiveScene()) return;
		auto Player = Session.GetActiveScene()->FindEntity(*PlayerID);
		PF_CHECK(Tests, Player.has_value());
		if (!Player) return;
		const auto IntermediatePosition = Player->GetTransform();
		PF_CHECK(Tests, IntermediatePosition && std::abs(IntermediatePosition->Translation.x - 2.0f) < 0.01f);
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  2 / 2    SCORE 100");
		PF_CHECK(Tests, Audio->GetEngine().GetMemoryStats().LivePlaybackCount > 0 &&
			Audio->GetEngine().GetMemoryStats().RetainedClipCount == 1);

		const InputControl MoveUp{ InputDevice::Keyboard, static_cast<uint16_t>(InputKey::W) };
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = MoveUp, .Window = 1 }));
		for (uint32_t Frame = 0; Frame < 30; ++Frame) PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = MoveUp, .Window = 1 }));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"SIGNAL RESTORED  -  FINAL SCORE 200  -  PRESS R");
		PF_CHECK(Tests, SendKey(InputKey::R));
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"Restore both modules, then reach the red relay.");

		constexpr uint32_t TimeoutFrameLimit = 10810;
		uint32_t TimeoutFrames = 0;
		for (; TimeoutFrames < TimeoutFrameLimit; ++TimeoutFrames)
		{
			if (!AdvanceFrame()) break;
			if (FindHudText("a7120000-0000-4000-8000-000000000043").starts_with("TIME EXPIRED")) break;
		}
		PF_CHECK(Tests, TimeoutFrames < TimeoutFrameLimit);
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"TIME EXPIRED  -  FINAL SCORE 000  -  PRESS R");
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"TIME EXPIRED  -  FINAL SCORE 000  -  PRESS R");

		PF_CHECK(Tests, SendKey(InputKey::R));
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"Restore both modules, then reach the red relay.");
		PF_CHECK(Tests, ModuleCount() == 2);
		const auto RestartedPlayer = Session.GetActiveScene()->FindEntity(*PlayerID);
		PF_CHECK(Tests, RestartedPlayer.has_value());
		if (RestartedPlayer)
		{
			const auto RestartedPosition = RestartedPlayer->GetTransform();
			PF_CHECK(Tests, RestartedPosition && std::abs(RestartedPosition->Translation.x + 3.0f) < 0.01f &&
				std::abs(RestartedPosition->Translation.z) < 0.01f);
		}
		Session.Stop();
	}
}

void RunSignalRelayCookedPlayerTests(TestRunner& Tests)
{
	TestSignalRelayCookedRound(Tests);
}

#if defined(PULSEFORGE_SIGNAL_RELAY_MULTIPLAYER_TEST)
void RunSignalRelayMultiplayerTests(TestRunner& Tests)
{
	using namespace PulseForge;
	using namespace PulseForgeGame;
	const auto Identifier = UUID::Generate();
	PF_CHECK(Tests, Identifier.has_value());
	if (!Identifier) return;
	std::error_code Error;
	const auto TemporaryRoot = std::filesystem::canonical(std::filesystem::temp_directory_path(Error), Error);
	PF_CHECK(Tests, !Error);
	if (Error) return;
	const auto Root = TemporaryRoot / ("PulseForge Signal Relay Multiplayer " + Identifier->ToString());
	struct Cleanup final
	{
		std::filesystem::path Path;
		~Cleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
	} CleanupRoot{ Root };
	const auto FixtureProjectRoot = Root / "SourceProject";
	std::filesystem::create_directories(Root, Error);
	PF_CHECK(Tests, !Error);
	if (Error) return;
	std::filesystem::copy(std::filesystem::path(PULSEFORGE_TEST_SOURCE_DIR) / "Samples" / "SignalRelay",
		FixtureProjectRoot, std::filesystem::copy_options::recursive, Error);
	PF_CHECK(Tests, !Error);
	if (Error) return;
	auto ProjectValue = Project::Open(FixtureProjectRoot / "SignalRelay.pfproj");
	PF_CHECK(Tests, ProjectValue.has_value());
	if (!ProjectValue) return;
	const auto StartupScene = ProjectValue->GetDescription().StartScene;
	PF_CHECK(Tests, StartupScene.has_value());
	if (!StartupScene) return;
	auto Snapshot = AssetDependencyCatalogBuilder::Build(
		ProjectValue->GetRootPath(), ProjectValue->GetDescription().ID, 1);
	PF_CHECK(Tests, Snapshot.has_value());
	if (!Snapshot) return;
	AssetCookRequest Request;
	Request.SourceSnapshot = *Snapshot;
	Request.SourceProjectFile = ProjectValue->GetFilePath();
	Request.StartupScene = *StartupScene;
	Request.DynamicRoots = { AssetID(0xa710000000004000ull, 0x8000000000000021ull) };
	Request.Compatibility = {
#if defined(_WIN32)
		"Windows",
#elif defined(__APPLE__)
		"macOS",
#else
		"Linux",
#endif
		"Vulkan", std::string(CookedRuntimeABIIdentifier), CookedBuildConfiguration::Debug };
	Request.OutputRoot = Root / "Content";
	const auto Cooked = AssetCookService::Cook(Request);
	PF_CHECK(Tests, Cooked.has_value());
	if (!Cooked) return;
	auto Provider = CookedContentProvider::Open(Request.OutputRoot, Request.Compatibility);
	PF_CHECK(Tests, Provider.has_value());
	if (!Provider) return;
	GameplayInputService PresentationInput;
	SceneRuntimeDesc PresentationDescription;
	PresentationDescription.Audio.OutputBackend = AudioOutputBackend::Null;
	SceneRuntimeServices PresentationServices{ .GameplayInput = &PresentationInput };
	PlayerSession PresentationSession(*Provider, PresentationDescription, PresentationServices);
	const auto PresentationStarted = PresentationSession.Start();
	PF_CHECK(Tests, PresentationStarted.has_value());
	if (!PresentationStarted) return;
	std::vector<std::pair<UUID, std::array<float, 3>>> InitialTransforms;
	for (const Entity& EntityValue : PresentationSession.GetActiveScene()->GetEntities())
		if (const auto Transform = EntityValue.GetTransform(); Transform)
			InitialTransforms.emplace_back(EntityValue.GetUUID(), std::array<float, 3>{
				Transform->Translation.x, Transform->Translation.y, Transform->Translation.z });
	const RuntimeUIViewport PresentationViewport{
		.LogicalSize = { 1280.0f, 720.0f }, .FramebufferWidth = 1280, .FramebufferHeight = 720 };
	for (uint32_t Frame = 0; Frame < 4; ++Frame)
	{
		PF_CHECK(Tests, PresentationSession.RefreshRuntimeUIPresentation(PresentationViewport).has_value());
		PF_CHECK(Tests, PresentationSession.GetRuntimeUIDrawCommands().size() > 0);
		for (const auto& [EntityID, Position] : InitialTransforms)
		{
			const auto EntityValue = PresentationSession.GetActiveScene()->FindEntity(EntityID);
			PF_CHECK(Tests, EntityValue.has_value());
			if (!EntityValue) continue;
			const auto Transform = EntityValue->GetTransform();
			PF_CHECK(Tests, Transform.has_value());
			if (Transform)
				PF_CHECK(Tests, Transform->Translation.x == Position[0] && Transform->Translation.y == Position[1] &&
					Transform->Translation.z == Position[2]);
		}
	}
	PF_CHECK(Tests, PresentationSession.GetRuntimeUIViewport().FramebufferWidth == PresentationViewport.FramebufferWidth &&
		PresentationSession.GetRuntimeUIViewport().FramebufferHeight == PresentationViewport.FramebufferHeight);
	PresentationSession.Stop();
	auto ServerResult = SignalRelayDedicatedServer::Create(*Provider, 0, 4, true);
	PF_CHECK(Tests, ServerResult.has_value());
	if (!ServerResult) return;
	auto Server = std::move(*ServerResult);
	auto FirstResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *Provider);
	auto SecondResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *Provider);
	PF_CHECK(Tests, FirstResult.has_value() && SecondResult.has_value());
	if (!FirstResult || !SecondResult) return;
	auto First = std::move(*FirstResult);
	auto Second = std::move(*SecondResult);
	std::vector<SignalRelayNetworkClient*> ActiveClients{ First.get(), Second.get() };
	const auto Pump = [&]()
	{
		for (SignalRelayNetworkClient* Client : ActiveClients) Client->Poll();
		const auto Advanced = Server->Advance(Timestep(1.0 / 60.0));
		for (SignalRelayNetworkClient* Client : ActiveClients) Client->Poll();
		return Advanced.has_value();
	};
	for (uint32_t Attempt = 0; Attempt < 2000 && (!First->IsReady() || !Second->IsReady()); ++Attempt)
	{
		PF_CHECK(Tests, Pump());
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, First->IsReady() && Second->IsReady());
	PF_CHECK(Tests, First->GetPlayerNumber() != Second->GetPlayerNumber());
	PF_CHECK(Tests, Server->GetConnectedPlayers() == 2);
	if (!First->IsReady() || !Second->IsReady()) return;

	const auto Advance = [&](uint32_t Frames)
	{
		for (uint32_t Frame = 0; Frame < Frames; ++Frame) PF_CHECK(Tests, Pump());
	};
	const auto WaitForSnapshot = [&](SignalRelayNetworkClient& Client, const auto& Predicate)
	{
		for (uint32_t Attempt = 0; Attempt < 200; ++Attempt)
		{
			if (Predicate(Client.GetSnapshot())) return true;
			if (!Pump()) return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return Predicate(Client.GetSnapshot());
	};
	const auto PressInteract = [&](SignalRelayNetworkClient& Client, std::string_view ExpectedText)
	{
		if (!Client.SendInput({ .Interact = true }) ||
			!WaitForSnapshot(Client, [ExpectedText](const SignalRelayNetworkSnapshot& State)
				{ return SignalRelayHudContains(State, ExpectedText); }))
			return false;
		if (!Client.SendInput({})) return false;
		const uint64_t ReleaseTick = Client.GetSnapshot().Tick + 1;
		return WaitForSnapshot(Client, [ReleaseTick](const SignalRelayNetworkSnapshot& State)
			{ return State.Tick >= ReleaseTick; });
	};
	PF_CHECK(Tests, PressInteract(*First, "SCORE 050"));
	PF_CHECK(Tests, WaitForSnapshot(*Second, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "SCORE 050"); }));
	PF_CHECK(Tests, First->GetSnapshot().Entities.size() > 1);
	PF_CHECK(Tests, First->SendInput({ .MoveX = 2.0f }).has_value() == false);
	PF_CHECK(Tests, Second->SendInput({ .MoveX = 1.0f }).has_value());
	Advance(75);
	PF_CHECK(Tests, Second->SendInput({}).has_value());
	Advance(1);
	PF_CHECK(Tests, PressInteract(*Second, "SCORE 100"));
	PF_CHECK(Tests, WaitForSnapshot(*First, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "SCORE 100"); }));
	PF_CHECK(Tests, First->SendInput({ .MoveY = -1.0f }).has_value());
	Advance(30);
	PF_CHECK(Tests, First->SendInput({}).has_value());
	Advance(1);
	PF_CHECK(Tests, PressInteract(*Second, "FINAL SCORE 200"));
	PF_CHECK(Tests, WaitForSnapshot(*First, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "FINAL SCORE 200"); }));
	PF_CHECK(Tests, First->GetSnapshot().Tick == Second->GetSnapshot().Tick);

	const auto MismatchRoot = Root / "MismatchedContent";
	std::filesystem::copy(Request.OutputRoot, MismatchRoot, std::filesystem::copy_options::recursive, Error);
	PF_CHECK(Tests, !Error);
	if (!Error)
	{
		const auto ManifestPath = MismatchRoot / CookedAssetCatalog::ManifestFileName;
		nlohmann::json Manifest;
		{
			std::ifstream Input(ManifestPath, std::ios::binary);
			Manifest = nlohmann::json::parse(Input, nullptr, false);
		}
		PF_CHECK(Tests, Manifest.is_object());
		if (!Manifest.is_object()) return;
		Manifest["audioMixDefaults"]["master"] = 0.5;
		{
			std::ofstream Output(ManifestPath, std::ios::binary | std::ios::trunc);
			Output << Manifest.dump(2) << '\n';
			PF_CHECK(Tests, Output.good());
		}
		auto MismatchedProvider = CookedContentProvider::Open(MismatchRoot, Request.Compatibility);
		PF_CHECK(Tests, MismatchedProvider.has_value());
		if (MismatchedProvider)
		{
			auto MismatchedClientResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *MismatchedProvider);
			PF_CHECK(Tests, MismatchedClientResult.has_value());
			if (MismatchedClientResult)
			{
				auto MismatchedClient = std::move(*MismatchedClientResult);
				for (uint32_t Attempt = 0; Attempt < 2000 && MismatchedClient->GetRejection().empty(); ++Attempt)
				{
					MismatchedClient->Poll();
					PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
					MismatchedClient->Poll();
					if (MismatchedClient->GetRejection().empty())
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				PF_CHECK(Tests, !MismatchedClient->GetRejection().empty());
				PF_CHECK(Tests, MismatchedClient->GetRejection().find("does not match") != std::string::npos);
				PF_CHECK(Tests, Server->GetConnectedPlayers() == 2);
			}
		}
	}

	// Build configuration is manifest provenance for cooked payload loading, but it is part of the
	// multiplayer handshake identity. A Release client must not join a Debug authoritative session.
	AssetCookRequest ReleaseRequest = Request;
	ReleaseRequest.Compatibility.Configuration = CookedBuildConfiguration::Release;
	ReleaseRequest.OutputRoot = Root / "ReleaseContent";
	const auto ReleaseCooked = AssetCookService::Cook(ReleaseRequest);
	PF_CHECK(Tests, ReleaseCooked.has_value());
	if (ReleaseCooked)
	{
		PF_CHECK(Tests, !ReleaseCooked->StagingCleanupPending && ReleaseCooked->ProductCount >= 10);
		auto ReleaseProvider = CookedContentProvider::Open(ReleaseRequest.OutputRoot, ReleaseRequest.Compatibility);
		PF_CHECK(Tests, ReleaseProvider.has_value());
		if (ReleaseProvider)
		{
			PF_CHECK(Tests, (*ReleaseProvider)->GetCompatibility().Configuration == CookedBuildConfiguration::Release);
			auto ReleaseClientResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *ReleaseProvider);
			PF_CHECK(Tests, ReleaseClientResult.has_value());
			if (ReleaseClientResult)
			{
				auto ReleaseClient = std::move(*ReleaseClientResult);
				for (uint32_t Attempt = 0; Attempt < 2000 && ReleaseClient->GetRejection().empty(); ++Attempt)
				{
					ReleaseClient->Poll();
					PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
					ReleaseClient->Poll();
					if (ReleaseClient->GetRejection().empty())
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				PF_CHECK(Tests, ReleaseClient->GetRejection().find("does not match") != std::string::npos);
				PF_CHECK(Tests, Server->GetConnectedPlayers() == 2);
			}
		}
	}

	// A Windows client has a different local platform tag and generation-prefixed payload paths,
	// but its verified products and gameplay settings can match this Linux server exactly.
	const auto CrossPlatformRoot = Root / "CrossPlatformContent";
	Error.clear();
	std::filesystem::copy(Request.OutputRoot, CrossPlatformRoot, std::filesystem::copy_options::recursive, Error);
	PF_CHECK(Tests, !Error);
	if (!Error)
	{
		const auto ManifestPath = CrossPlatformRoot / CookedAssetCatalog::ManifestFileName;
		nlohmann::json Manifest;
		{
			std::ifstream Input(ManifestPath, std::ios::binary);
			Manifest = nlohmann::json::parse(Input, nullptr, false);
		}
		PF_CHECK(Tests, Manifest.is_object());
		if (!Manifest.is_object()) return;
		Manifest["targetPlatform"] = "Windows";
		const auto RelocatedProducts = CrossPlatformRoot / "alternate-generation";
		std::filesystem::create_directories(RelocatedProducts, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		for (nlohmann::json& Entry : Manifest["entries"])
		{
			const auto Original = CrossPlatformRoot / Entry["payload"].get<std::string>();
			const auto Relocated = RelocatedProducts / Original.filename();
			std::filesystem::copy_file(Original, Relocated, Error);
			PF_CHECK(Tests, !Error);
			if (Error) return;
			Entry["payload"] = (std::filesystem::path("alternate-generation") / Original.filename()).generic_string();
		}
		{
			std::ofstream Output(ManifestPath, std::ios::binary | std::ios::trunc);
			Output << Manifest.dump(2) << '\n';
			PF_CHECK(Tests, Output.good());
		}
		CookedAssetCompatibility WindowsCompatibility = Request.Compatibility;
		WindowsCompatibility.TargetPlatform = "Windows";
		auto WindowsProvider = CookedContentProvider::Open(CrossPlatformRoot, WindowsCompatibility);
		PF_CHECK(Tests, WindowsProvider.has_value());
		if (WindowsProvider)
		{
			auto WindowsClientResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *WindowsProvider);
			PF_CHECK(Tests, WindowsClientResult.has_value());
			if (WindowsClientResult)
			{
				auto WindowsClient = std::move(*WindowsClientResult);
				for (uint32_t Attempt = 0; Attempt < 2000 && !WindowsClient->IsReady() &&
					WindowsClient->GetRejection().empty(); ++Attempt)
				{
					WindowsClient->Poll();
					PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
					WindowsClient->Poll();
					if (!WindowsClient->IsReady() && WindowsClient->GetRejection().empty())
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				PF_CHECK(Tests, WindowsClient->IsReady());
				PF_CHECK(Tests, WindowsClient->GetRejection().empty());
				WindowsClient->Disconnect();
				for (uint32_t Attempt = 0; Attempt < 50 && Server->GetConnectedPlayers() != 2; ++Attempt)
					PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
				PF_CHECK(Tests, Server->GetConnectedPlayers() == 2);
			}
		}
	}

	auto ThirdResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *Provider);
	PF_CHECK(Tests, ThirdResult.has_value());
	if (!ThirdResult) return;
	auto Third = std::move(*ThirdResult);
	ActiveClients.push_back(Third.get());
	for (uint32_t Attempt = 0; Attempt < 2000 && (!Third->IsReady() || Third->GetSnapshot().Tick < Server->GetSnapshot().Tick);
		++Attempt)
	{
		First->Poll();
		Second->Poll();
		Third->Poll();
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		First->Poll();
		Second->Poll();
		Third->Poll();
		if (!Third->IsReady() || Third->GetSnapshot().Tick < Server->GetSnapshot().Tick)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Third->IsReady());
	PF_CHECK(Tests, Third->GetPlayerNumber() != First->GetPlayerNumber() && Third->GetPlayerNumber() != Second->GetPlayerNumber());
	PF_CHECK(Tests, Third->GetSnapshot().ConnectedPlayers == 3);
	PF_CHECK(Tests, WaitForSnapshot(*Third, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "FINAL SCORE 200"); }));
	auto FourthResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *Provider);
	PF_CHECK(Tests, FourthResult.has_value());
	if (!FourthResult) return;
	auto Fourth = std::move(*FourthResult);
	ActiveClients.push_back(Fourth.get());
	for (uint32_t Attempt = 0; Attempt < 2000 && (!Fourth->IsReady() || Fourth->GetSnapshot().Tick < Server->GetSnapshot().Tick);
		++Attempt)
	{
		First->Poll();
		Second->Poll();
		Third->Poll();
		Fourth->Poll();
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		Fourth->Poll();
		if (!Fourth->IsReady() || Fourth->GetSnapshot().Tick < Server->GetSnapshot().Tick)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Fourth->IsReady());
	PF_CHECK(Tests, Fourth->GetSnapshot().ConnectedPlayers == 4);
	PF_CHECK(Tests, WaitForSnapshot(*Fourth, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "FINAL SCORE 200"); }));
	auto FifthResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *Provider);
	PF_CHECK(Tests, FifthResult.has_value());
	if (!FifthResult) return;
	auto Fifth = std::move(*FifthResult);
	for (uint32_t Attempt = 0; Attempt < 2000 && Fifth->GetRejection().empty(); ++Attempt)
	{
		Fifth->Poll();
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		Fifth->Poll();
		if (Fifth->GetRejection().empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Fifth->GetRejection().find("full") != std::string::npos);
	PF_CHECK(Tests, Server->GetConnectedPlayers() == 4);

	First->Disconnect();
	for (uint32_t Attempt = 0; Attempt < 200 && Server->GetConnectedPlayers() != 3; ++Attempt)
	{
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		Second->Poll();
		Third->Poll();
		Fourth->Poll();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Server->GetConnectedPlayers() == 3);
	Second->Disconnect();
	for (uint32_t Attempt = 0; Attempt < 200 && Server->GetConnectedPlayers() != 2; ++Attempt)
	{
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		Third->Poll();
		Fourth->Poll();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Server->GetConnectedPlayers() == 2);
	PF_CHECK(Tests, WaitForSnapshot(*Third, [](const SignalRelayNetworkSnapshot& State)
		{ return State.ConnectedPlayers == 2; }));

	auto ReconnectedResult = SignalRelayNetworkClient::Connect("127.0.0.1", Server->GetPort(), *Provider);
	PF_CHECK(Tests, ReconnectedResult.has_value());
	if (!ReconnectedResult) return;
	auto Reconnected = std::move(*ReconnectedResult);
	ActiveClients.push_back(Reconnected.get());
	for (uint32_t Attempt = 0; Attempt < 2000 &&
		(!Reconnected->IsReady() || Reconnected->GetSnapshot().ConnectedPlayers != 3); ++Attempt)
	{
		Third->Poll();
		Reconnected->Poll();
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		Third->Poll();
		Reconnected->Poll();
		if (!Reconnected->IsReady() || Reconnected->GetSnapshot().ConnectedPlayers != 3)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Reconnected->IsReady());
	PF_CHECK(Tests, Reconnected->GetPlayerNumber() == First->GetPlayerNumber());
	PF_CHECK(Tests, Reconnected->GetSnapshot().ConnectedPlayers == 3);
	PF_CHECK(Tests, WaitForSnapshot(*Reconnected, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "FINAL SCORE 200"); }));
	PF_CHECK(Tests, Reconnected->SendInput({ .Retry = true }).has_value());
	PF_CHECK(Tests, WaitForSnapshot(*Reconnected, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "SCORE 000"); }));
	PF_CHECK(Tests, Reconnected->SendInput({}).has_value());
	PF_CHECK(Tests, WaitForSnapshot(*Reconnected, [](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "Restore both modules"); }));
	PF_CHECK(Tests, WaitForSnapshot(*Third, [&](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "SCORE 000"); }));
	PF_CHECK(Tests, WaitForSnapshot(*Fourth, [&](const SignalRelayNetworkSnapshot& State)
		{ return SignalRelayHudContains(State, "SCORE 000"); }));
	PF_CHECK(Tests, SignalRelayHudContains(Reconnected->GetSnapshot(), "SCORE 000"));
	PF_CHECK(Tests, SignalRelayHudContains(Reconnected->GetSnapshot(), "Restore both modules"));
	const SignalRelayNetworkMetrics Metrics = Server->TakeMetrics();
	PF_CHECK(Tests, Metrics.ServerTicks > 0 && Metrics.NetworkEventsProcessed > 0);
	PF_CHECK(Tests, Metrics.AcceptedInputPackets > 0 && Metrics.RejectedMessages > 0);
	PF_CHECK(Tests, Metrics.SnapshotPacketsAttempted > 0 && Metrics.SnapshotPacketsQueued > 0 &&
		Metrics.SnapshotSendFailures == 0);
	PF_CHECK(Tests, Metrics.BytesSent > 0 && Metrics.BytesReceived > 0 && Metrics.PeakConnectedPlayers == 4);
	PF_CHECK(Tests, Metrics.TotalUpdateMicroseconds >= Metrics.MaximumUpdateMicroseconds);
	const SignalRelayNetworkMetrics DrainedMetrics = Server->TakeMetrics();
	PF_CHECK(Tests, DrainedMetrics.ServerTicks == 0 && DrainedMetrics.BytesSent == 0 && DrainedMetrics.BytesReceived == 0);
	Third->Disconnect();
	Fourth->Disconnect();
	Reconnected->Disconnect();
	for (uint32_t Attempt = 0; Attempt < 200 && Server->GetConnectedPlayers() != 0; ++Attempt)
	{
		PF_CHECK(Tests, Server->Advance(Timestep(1.0 / 60.0)).has_value());
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	PF_CHECK(Tests, Server->GetConnectedPlayers() == 0);
	Server->Stop();
}
#endif
