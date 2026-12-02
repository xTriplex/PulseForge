#include "Assets/AssetCookService.h"
#include "Assets/AssetDependencyCatalog.h"
#include "Assets/Project.h"
#include "Input/GameplayInput.h"
#include "Runtime/CookedContentProvider.h"
#include "Runtime/PlayerSession.h"
#include "TestEngineSupport.h"

#include <cmath>
#include <filesystem>
#include <string>

namespace
{
	using namespace PulseForge;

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
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  1 / 2    SCORE 050");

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
		Session.Stop();
	}
}

void RunSignalRelayCookedPlayerTests(TestRunner& Tests)
{
	TestSignalRelayCookedRound(Tests);
}
