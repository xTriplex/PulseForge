#include "TestEngineSupport.h"

#include "Assets/AssetOperations.h"
#include "Assets/BlueprintSource.h"
#include "Scene/Components/AudioListenerComponent.h"
#include "Scene/Components/AudioSourceComponent.h"
#include "Scene/Components/BlueprintComponent.h"
#include "Scene/Components/BoxColliderComponent.h"
#include "Scene/Components/RigidbodyComponent.h"
#include "Scene/Components/RuntimeUICanvasComponent.h"
#include "Scene/Components/ScriptComponent.h"
#include "UI/RuntimeUI.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace PulseForge;

namespace PulseForge
{
	struct SceneRuntimeTimerTestAccess final
	{
		static void LimitNextAdvance(SceneRuntime& Runtime, uint32_t Budget) noexcept
		{
			Runtime.SetNextBlueprintDispatchBudgetForTesting(Budget);
		}

		[[nodiscard]] static size_t PendingTimers(const SceneRuntime& Runtime) noexcept
		{
			return Runtime.GetPendingBlueprintTimerCountForTesting();
		}
	};
}

namespace
{
	std::vector<std::byte> MakeBlueprintTestWave()
	{
		constexpr uint32_t SampleCount = 4410;
		constexpr uint32_t DataSize = SampleCount * 2;
		std::vector<std::byte> Data(44 + DataSize);
		const auto WriteFourCC = [&Data](size_t Offset, std::string_view Value)
		{
			for (size_t Index = 0; Index < Value.size(); ++Index)
				Data[Offset + Index] = static_cast<std::byte>(static_cast<unsigned char>(Value[Index]));
		};
		const auto Write16 = [&Data](size_t Offset, uint16_t Value)
		{
			Data[Offset] = static_cast<std::byte>(Value & 0xff);
			Data[Offset + 1] = static_cast<std::byte>((Value >> 8) & 0xff);
		};
		const auto Write32 = [&Data](size_t Offset, uint32_t Value)
		{
			for (size_t Byte = 0; Byte < 4; ++Byte)
				Data[Offset + Byte] = static_cast<std::byte>((Value >> (Byte * 8)) & 0xff);
		};
		WriteFourCC(0, "RIFF");
		Write32(4, static_cast<uint32_t>(Data.size() - 8));
		WriteFourCC(8, "WAVE");
		WriteFourCC(12, "fmt ");
		Write32(16, 16);
		Write16(20, 1);
		Write16(22, 1);
		Write32(24, 44100);
		Write32(28, 88200);
		Write16(32, 2);
		Write16(34, 16);
		WriteFourCC(36, "data");
		Write32(40, DataSize);
		return Data;
	}

	std::shared_ptr<const VerifiedBlueprintProgram> MakeBlueprintProgram(
		float Value,
		bool Initialize,
		TestRunner& Tests)
	{
		BlueprintProgramSource Source;
		Source.Constants = { Value };
		Source.ScalarPropertyIds = { "health" };
		if (Initialize)
		{
			Source.Instructions = {
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(50, 1) },
				{ BlueprintOpcode::StoreScalar, 0, 0, UUID(50, 2) },
				{ BlueprintOpcode::LoadScalar, 0, 0, UUID(50, 3) },
				{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(50, 4) },
				{ BlueprintOpcode::Return, 0, 0, UUID(50, 5) }
			};
		}
		else
		{
			Source.Instructions = {
				{ BlueprintOpcode::LoadScalar, 0, 0, UUID(50, 6) },
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(50, 7) },
				{ BlueprintOpcode::Add, 0, 0, UUID(50, 8) },
				{ BlueprintOpcode::StoreScalar, 0, 0, UUID(50, 9) },
				{ BlueprintOpcode::LoadScalar, 0, 0, UUID(50, 10) },
				{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(50, 11) },
				{ BlueprintOpcode::Return, 0, 0, UUID(50, 12) }
			};
		}
		auto Verified = VerifyBlueprintProgram(std::move(Source));
		PF_CHECK(Tests, Verified.has_value());
		if (!Verified) return {};
		return std::make_shared<VerifiedBlueprintProgram>(std::move(*Verified));
	}

	void TestSceneRuntimeBlueprintEvents(TestRunner& Tests)
	{
		std::error_code Error;
		const std::filesystem::path Temp = std::filesystem::temp_directory_path(Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto ProjectUUID = UUID::Generate();
		PF_CHECK(Tests, ProjectUUID.has_value());
		if (!ProjectUUID) return;
		const std::filesystem::path Root = Temp / ("PulseForgeBlueprintSceneRuntime-" + ProjectUUID->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Ignore; std::filesystem::remove_all(Root, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "BlueprintRuntime.pfproj", "Blueprint Runtime");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		constexpr std::array<UUID, 6> Actors{
			UUID{ 0x5000000000004000ull, 0x8000000000000001ull }, UUID{ 0x5000000000004000ull, 0x8000000000000002ull },
			UUID{ 0x5000000000004000ull, 0x8000000000000003ull }, UUID{ 0x5000000000004000ull, 0x8000000000000004ull },
			UUID{ 0x5000000000004000ull, 0x8000000000000005ull }, UUID{ 0x5000000000004000ull, 0x8000000000000006ull }
		};
		const UUID ActorA = Actors[0];
		const UUID ActorB = Actors[1];
		const UUID ActorC = Actors[2];
		Scene TestScene;
		std::array<Entity, Actors.size()> ActorEntities;
		for (size_t Index = 0; Index < Actors.size(); ++Index)
		{
			auto Created = TestScene.CreateEntityWithUUID(Actors[Index], "Blueprint actor " + std::to_string(Index));
			PF_CHECK(Tests, Created.has_value());
			if (!Created) return;
			ActorEntities[Index] = *Created;
		}
		RuntimeUIDocument UIDocument;
		UIDocument.DesignSize = { 100.0f, 100.0f };
		RuntimeUIElement Button;
		Button.ID = UUID(0x5200000000004000ull, 0x8000000000000001ull);
		Button.Kind = RuntimeUIElementKind::Button;
		Button.OffsetMinimum = { 0.0f, 0.0f };
		Button.OffsetMaximum = { 100.0f, 100.0f };
		Button.Action = "Confirm";
		UIDocument.Elements.push_back(std::move(Button));
		const auto UISource = SerializeRuntimeUIDocument(UIDocument);
		PF_CHECK(Tests, UISource.has_value());
		if (!UISource) return;
		std::vector<std::byte> UIBytes(UISource->size());
		std::transform(UISource->begin(), UISource->end(), UIBytes.begin(),
			[](char Value) { return static_cast<std::byte>(static_cast<unsigned char>(Value)); });
		const auto UIAsset = AssetOperations::CreateAssetFromBytes(ProjectResult->GetAssetRegistry(),
			ProjectResult->GetRootPath(), UIBytes, "Assets/BlueprintActions.pfui");
		PF_CHECK(Tests, UIAsset.has_value());
		if (!UIAsset) return;
		constexpr std::string_view UIStopScript =
			"function OnUIAction(action)\n"
			"  local queued, message = scene.request_stop()\n"
			"  assert(queued, message)\n"
			"end\n";
		std::vector<std::byte> ScriptBytes(UIStopScript.size());
		std::transform(UIStopScript.begin(), UIStopScript.end(), ScriptBytes.begin(),
			[](char Value) { return static_cast<std::byte>(static_cast<unsigned char>(Value)); });
		const auto StopScriptAsset = AssetOperations::CreateAssetFromBytes(ProjectResult->GetAssetRegistry(),
			ProjectResult->GetRootPath(), ScriptBytes, "Assets/RequestStopOnUI.lua");
		PF_CHECK(Tests, StopScriptAsset.has_value());
		if (!StopScriptAsset) return;
		PF_CHECK(Tests, ActorEntities[0].SetRuntimeUICanvas(RuntimeUICanvasComponent{
			UIAsset->ID, true, RuntimeUIInputPolicy::Modal }).has_value());
		PF_CHECK(Tests, ActorEntities[0].SetScript(ScriptComponent{ StopScriptAsset->ID }).has_value());

		const UUID ProgramAsset{ 0x5100000000004000ull, 0x8000000000000001ull };
		const auto OnCreate = MakeBlueprintProgram(5.0f, true, Tests);
		const auto OnDestroy = MakeBlueprintProgram(99.0f, true, Tests);
		auto OnUpdate = MakeBlueprintProgram(1.0f, false, Tests);
		BlueprintProgramSource UIActionSource;
		UIActionSource.Constants = { 42.0f };
		UIActionSource.ScalarPropertyIds = { "health" };
		UIActionSource.ActionNames = { "Confirm" };
		UIActionSource.Instructions = {
			{ BlueprintOpcode::JumpIfAction, 0, 2, UUID(56, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(56, 2) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(56, 3) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(56, 4) },
			{ BlueprintOpcode::Return, 0, 0, UUID(56, 5) }
		};
		const auto VerifiedUIAction = VerifyBlueprintProgram(std::move(UIActionSource));
		PF_CHECK(Tests, VerifiedUIAction.has_value());
		const auto UIAction = VerifiedUIAction
			? std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedUIAction))
			: std::shared_ptr<const VerifiedBlueprintProgram>{};
		auto MakeNamedAction = [&](float Value)
		{
			BlueprintProgramSource Source;
			Source.Constants = { Value };
			Source.ScalarPropertyIds = { "health" };
			Source.ActionNames = { "Confirm" };
			Source.Instructions = {
				{ BlueprintOpcode::JumpIfAction, 0, 2, UUID(57, 1) },
				{ BlueprintOpcode::Return, 0, 0, UUID(57, 2) },
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(57, 3) },
				{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(57, 4) },
				{ BlueprintOpcode::Return, 0, 0, UUID(57, 5) }
			};
			const auto Verified = VerifyBlueprintProgram(std::move(Source));
			PF_CHECK(Tests, Verified.has_value());
			return Verified ? std::make_shared<const VerifiedBlueprintProgram>(std::move(*Verified))
				: std::shared_ptr<const VerifiedBlueprintProgram>{};
		};
		const auto ActionPressed = MakeNamedAction(77.0f);
		const auto ActionReleased = MakeNamedAction(88.0f);
		const auto ActionCancelled = MakeNamedAction(99.0f);
		uint64_t UpdateRevision = 1;
		uint32_t OnCreateBindings = 0;
		SceneRuntimeServices Services;
		Services.QueueStop = [] { return true; };
		Services.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			const bool IsActor = std::find(Actors.begin(), Actors.end(), Target.GetUUID()) != Actors.end();
			if (!IsActor || Event == BlueprintEventKind::OnCreate || Event == BlueprintEventKind::OnDestroy)
			{
				if (Event == BlueprintEventKind::OnCreate && IsActor)
				{
					++OnCreateBindings;
					return BlueprintProgramBinding{ ProgramAsset, 1, OnCreate };
				}
				if (Event == BlueprintEventKind::OnDestroy && IsActor)
					return BlueprintProgramBinding{ ProgramAsset, 1, OnDestroy };
				return std::nullopt;
			}
			if (Event == BlueprintEventKind::OnUpdate && Target.GetUUID() != ActorC)
				return BlueprintProgramBinding{ ProgramAsset, UpdateRevision, OnUpdate };
			if (Event == BlueprintEventKind::OnUIAction && Target.GetUUID() == ActorA)
				return BlueprintProgramBinding{ ProgramAsset, 1, UIAction };
			if (Target.GetUUID() == ActorC && Event == BlueprintEventKind::OnActionPressed)
				return BlueprintProgramBinding{ ProgramAsset, 1, ActionPressed };
			if (Target.GetUUID() == ActorC && Event == BlueprintEventKind::OnActionReleased)
				return BlueprintProgramBinding{ ProgramAsset, 1, ActionReleased };
			if (Target.GetUUID() == ActorC && Event == BlueprintEventKind::OnActionCancelled)
				return BlueprintProgramBinding{ ProgramAsset, 1, ActionCancelled };
			return std::nullopt;
		};
		Services.GetBlueprintProgramGeneration = [&] { return UpdateRevision; };
		std::unordered_map<UUID, float, UUIDHash> Values;
		bool RejectSecondActor = false;
		uint32_t RejectedActorWrites = 0;
		Services.ApplyBlueprintPropertyWrites = [&](const Entity& Target, std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (RejectSecondActor && Target.GetUUID() == ActorB)
			{
				++RejectedActorWrites;
				return false;
			}
			if (!Target.IsValid() || Writes.empty()) return false;
			for (const BlueprintScalarPropertyWrite& Write : Writes)
				if (Write.PropertyId != "health" || !std::isfinite(Write.Value)) return false;
			for (const BlueprintScalarPropertyWrite& Write : Writes) Values[Target.GetUUID()] = Write.Value;
			return true;
		};

		GameplayInputService GameplayInput;
		GameplayActionMap ActionMap;
		GameplayActionDefinition ConfirmAction{ .Id = "Confirm", .Type = ActionValueType::Digital };
		ConfirmAction.Bindings.push_back(ActionBinding{ .Id = "Confirm.space", .Kind = ActionBindingKind::Button,
			.Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) } });
		ActionMap.Actions.push_back(std::move(ConfirmAction));
		PF_CHECK(Tests, GameplayInput.SetActionMap(std::move(ActionMap)).has_value());
		Services.GameplayInput = &GameplayInput;
		InputRoutingState Routing;
		Routing.FocusedWindow = 41;
		Routing.Contexts[0] = { .Context = InputContext::Gameplay, .Consumes = InputDeviceMask::All,
			.OwnerWindow = 41, .Active = true };
		Routing.ContextCount = 1;
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(TestScene).has_value());
		PF_CHECK(Tests, Values[ActorA] == 5.0f && Values[ActorB] == 5.0f);
		PF_CHECK(Tests, OnCreateBindings == Actors.size());
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorA] == 6.0f && Values[ActorB] == 6.0f);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorA] == 7.0f && Values[ActorB] == 7.0f);
		PF_CHECK(Tests, Runtime.SetPaused(true).has_value());
		const RuntimeUIViewport Viewport{ { 100.0f, 100.0f }, 100, 100 };
		for (const RuntimeUIInputKind Kind : { RuntimeUIInputKind::PointerPressed, RuntimeUIInputKind::PointerReleased })
		{
			const RuntimeUIInputEvent InputEvent{ Kind, { 50.0f, 50.0f }, {} };
			PF_CHECK(Tests, Runtime.SubmitRuntimeUIFrame(Viewport, std::span(&InputEvent, 1)));
			PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		}
		const auto UIStopRequest = Runtime.GetPendingBoundaryRequest();
		PF_CHECK(Tests, UIStopRequest && UIStopRequest->Kind == SceneRuntimeBoundaryRequestKind::Stop);
		PF_CHECK(Tests, Values[ActorA] == 7.0f);
		if (UIStopRequest)
			PF_CHECK(Tests, Runtime.ResolveBoundaryRequest(*UIStopRequest, SceneRuntimeBoundaryResolution::Cancelled));
		PF_CHECK(Tests, Runtime.SetPaused(false).has_value());

		OnUpdate = MakeBlueprintProgram(10.0f, false, Tests);
		++UpdateRevision;
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorA] == 10.0f && Values[ActorB] == 10.0f);
		BlueprintRuntimeTraceHandle ActorBTraceHandle;
		{
			const auto Traces = Runtime.GetBlueprintTraces();
			const auto Trace = std::find_if(Traces.begin(), Traces.end(), [&](const BlueprintRuntimeTrace& Candidate)
				{ return Candidate.Handle.Target == ActorEntities[1]; });
			PF_CHECK(Tests, Trace != Traces.end());
			if (Trace != Traces.end())
			{
				ActorBTraceHandle = Trace->Handle;
				const auto ReadTrace = Runtime.ReadBlueprintTrace(ActorBTraceHandle);
				PF_CHECK(Tests, ReadTrace && ReadTrace->Event == BlueprintEventKind::OnUpdate &&
					ReadTrace->ExecutedNodes.size() == 7 && ReadTrace->ScalarPropertyIds.size() == 1 &&
					ReadTrace->ScalarPropertyIds.front() == "health" && ReadTrace->ScalarValues.size() == 1 &&
					ReadTrace->ScalarValues.front() == 10.0f);
			}
		}
		RejectSecondActor = true;
		const auto RejectedWriteFrame = Runtime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, RejectedWriteFrame.has_value());
		PF_CHECK(Tests, RejectedWriteFrame && RejectedWriteFrame->BlueprintInstructionsExecuted == (Actors.size() - 1) * 7);
		PF_CHECK(Tests, Values[ActorA] == 20.0f && Values[ActorB] == 10.0f && RejectedActorWrites == 1);
		const auto Diagnostics = Runtime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, Diagnostics.size() == 1 && Diagnostics[0].Entity == ActorB &&
			Diagnostics[0].Event == BlueprintEventKind::OnUpdate &&
			Diagnostics[0].Code == BlueprintProgramErrorCode::HostRejectedPropertyWrite &&
			Diagnostics[0].SourceNode == UUID(50, 11));
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorA] == 30.0f && RejectedActorWrites == 1);

		PF_CHECK(Tests, TestScene.DestroyEntity(ActorEntities[1]).has_value());
		PF_CHECK(Tests, !Runtime.ReadBlueprintTrace(ActorBTraceHandle));
		const auto Recreated = TestScene.CreateEntityWithUUID(ActorB, "Recreated Blueprint actor B");
		PF_CHECK(Tests, Recreated.has_value());
		RejectSecondActor = false;
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorB] == 10.0f);
		PF_CHECK(Tests, OnCreateBindings == Actors.size() + 1);
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed,
			.Control = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) }, .Window = 41 }));
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, GameplayInput.FindAction("Confirm") && GameplayInput.FindAction("Confirm")->Pressed);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorC] == 77.0f);
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Released,
			.Control = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) }, .Window = 41 }));
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, GameplayInput.FindAction("Confirm") && GameplayInput.FindAction("Confirm")->Released);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorC] == 88.0f);
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed,
			.Control = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) }, .Window = 41 }));
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::FocusLost, .Window = 41 }));
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, GameplayInput.FindAction("Confirm") && GameplayInput.FindAction("Confirm")->Canceled);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Values[ActorC] == 99.0f);
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());

		BlueprintProgramSource LoopSource;
		LoopSource.Constants = { 1.0f };
		LoopSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(55, 1) },
			{ BlueprintOpcode::JumpIfZero, 0, 3, UUID(55, 2) },
			{ BlueprintOpcode::Jump, 0, 0, UUID(55, 3) },
			{ BlueprintOpcode::Return, 0, 0, UUID(55, 4) }
		};
		const auto Loop = VerifyBlueprintProgram(std::move(LoopSource));
		PF_CHECK(Tests, Loop.has_value());
		if (Loop) OnUpdate = std::make_shared<VerifiedBlueprintProgram>(std::move(*Loop));
		++UpdateRevision;
		const auto BoundedFrame = Runtime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, BoundedFrame && BoundedFrame->BlueprintInstructionsExecuted == 50'000);
		const auto BudgetDiagnostics = Runtime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, BudgetDiagnostics.size() <= 256 && std::any_of(BudgetDiagnostics.begin(), BudgetDiagnostics.end(),
			[](const BlueprintRuntimeDiagnostic& Diagnostic)
			{
				return Diagnostic.Code == BlueprintProgramErrorCode::InstructionBudgetExceeded;
			}));
		Runtime.Stop();
		PF_CHECK(Tests, std::all_of(Actors.begin(), Actors.end(), [&](UUID Actor) { return Values[Actor] == 99.0f; }));
	}

	void TestSceneRuntimeBoundsGameplayActionFanout(TestRunner& Tests)
	{
		std::error_code Error;
		const auto ProjectId = UUID::Generate();
		PF_CHECK(Tests, ProjectId.has_value());
		if (!ProjectId) return;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(Error) /
			("PulseForgeBlueprintActionBudget-" + ProjectId->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Ignore; std::filesystem::remove_all(Root, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "BlueprintActionBudget.pfproj", "Blueprint Action Budget");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		Scene TestScene;
		for (uint64_t Index = 0; Index < 15; ++Index)
		{
			const UUID EntityId{ 0x5300000000004000ull, 0x8000000000000001ull + Index };
			PF_CHECK(Tests, TestScene.CreateEntityWithUUID(EntityId, "Action target").has_value());
		}
		constexpr UUID TriggerId{ 0x5300000000004000ull, 0x8000000000000100ull };
		constexpr UUID BodyId{ 0x5300000000004000ull, 0x8000000000000101ull };
		const auto Trigger = TestScene.CreateEntityWithUUID(TriggerId, "Action budget trigger");
		const auto Body = TestScene.CreateEntityWithUUID(BodyId, "Action budget body");
		PF_CHECK(Tests, Trigger.has_value() && Body.has_value());
		if (!Trigger || !Body) return;
		PF_CHECK(Tests, Trigger->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		BoxColliderComponent TriggerCollider;
		TriggerCollider.IsSensor = true;
		PF_CHECK(Tests, Trigger->SetCollider(TriggerCollider).has_value());
		PF_CHECK(Tests, Body->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f, 0.5f, 0.0f, true }).has_value());
		PF_CHECK(Tests, Body->SetBoxCollider(BoxColliderComponent{}).has_value());
		BlueprintProgramSource Source;
		Source.Constants = { 1.0f };
		Source.ScalarPropertyIds = { "hit" };
		Source.ActionNames = { "Action0" };
		Source.Instructions = {
			{ BlueprintOpcode::JumpIfAction, 0, 2, UUID(58, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(58, 2) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(58, 3) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(58, 4) },
			{ BlueprintOpcode::Return, 0, 0, UUID(58, 5) }
		};
		const auto Verified = VerifyBlueprintProgram(std::move(Source));
		PF_CHECK(Tests, Verified.has_value());
		if (!Verified) return;
		const auto Program = std::make_shared<const VerifiedBlueprintProgram>(std::move(*Verified));
		BlueprintProgramSource ContactSource;
		ContactSource.Constants = { 1.0f };
		ContactSource.ScalarPropertyIds = { "contact" };
		ContactSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(58, 10) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(58, 11) },
			{ BlueprintOpcode::Return, 0, 0, UUID(58, 12) }
		};
		const auto VerifiedContact = VerifyBlueprintProgram(std::move(ContactSource));
		PF_CHECK(Tests, VerifiedContact.has_value());
		if (!VerifiedContact) return;
		const auto ContactProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedContact));
		constexpr AssetID ProgramAsset{ 0x5400000000004000ull, 0x8000000000000001ull };
		GameplayInputService GameplayInput;
		GameplayActionMap ActionMap;
		for (uint32_t Index = 0; Index < GameplayInputService::MaximumActions; ++Index)
		{
			GameplayActionDefinition Definition;
			Definition.Id = "Action" + std::to_string(Index);
			ActionBinding Binding;
			Binding.Id = Definition.Id + ".space";
			Binding.Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) };
			Definition.Bindings.push_back(std::move(Binding));
			ActionMap.Actions.push_back(std::move(Definition));
		}
		PF_CHECK(Tests, GameplayInput.SetActionMap(std::move(ActionMap)).has_value());
		SceneRuntimeServices Services;
		Services.GameplayInput = &GameplayInput;
		Services.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event == BlueprintEventKind::OnActionPressed)
				return BlueprintProgramBinding{ ProgramAsset, 1, Program };
			if ((Event == BlueprintEventKind::OnTriggerEnter) &&
				(Target.GetUUID() == TriggerId || Target.GetUUID() == BodyId))
				return BlueprintProgramBinding{ ProgramAsset, 2, ContactProgram };
			return std::nullopt;
		};
		uint32_t PropertyWrites = 0;
		uint32_t ContactWrites = 0;
		Services.ApplyBlueprintPropertyWrites = [&](const Entity& Target, std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (!Target.IsValid() || Writes.size() != 1 || Writes[0].Value != 1.0f) return false;
			if (Writes[0].PropertyId == "hit") ++PropertyWrites;
			else if (Writes[0].PropertyId == "contact") ++ContactWrites;
			else return false;
			return true;
		};
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(TestScene).has_value());
		InputRoutingState Routing;
		Routing.FocusedWindow = 41;
		Routing.Contexts[0] = { .Context = InputContext::Gameplay, .Consumes = InputDeviceMask::All,
			.OwnerWindow = 41, .Active = true };
		Routing.ContextCount = 1;
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed,
			.Control = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) }, .Window = 41 }));
		GameplayInput.PublishFrame(Routing);
		const auto Frame = Runtime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, Frame && Frame->BlueprintInstructionsExecuted ==
			17u * 4u + (BlueprintMaximumEventDispatchesPerFrame - 17u) * 2u);
		PF_CHECK(Tests, PropertyWrites == 17);
		PF_CHECK(Tests, ContactWrites == 0);
		const auto Diagnostics = Runtime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, std::any_of(Diagnostics.begin(), Diagnostics.end(), [](const BlueprintRuntimeDiagnostic& Diagnostic)
		{
			return Diagnostic.Event == BlueprintEventKind::OnActionPressed &&
				Diagnostic.Code == BlueprintProgramErrorCode::EventBudgetExceeded;
		}));
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, ContactWrites == 2);
		Runtime.Stop();
	}

	void TestBlueprintDispatchBudgetSkipsNonHandlers(TestRunner& Tests)
	{
		std::error_code Error;
		const auto ProjectId = UUID::Generate();
		PF_CHECK(Tests, ProjectId.has_value());
		if (!ProjectId) return;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(Error) /
			("PulseForgeBlueprintNonHandlerBudget-" + ProjectId->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Ignore; std::filesystem::remove_all(Root, Ignore); }
		} Cleanup{ Root };
		PF_CHECK(Tests, !Error);
		if (Error) return;
		auto ProjectResult = Project::Create(Root / "BlueprintRuntime.pfproj", "Blueprint Non-handler Budget");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		constexpr size_t NonHandlerCount = BlueprintMaximumEventDispatchesPerFrame;
		constexpr uint64_t EntityHigh = 0x5f00000000004000ull;
		constexpr UUID TargetId{ EntityHigh, static_cast<uint64_t>(NonHandlerCount + 10) };
		constexpr AssetID ProgramAsset{ 0x5f00000000004000ull, 0x8000000000000001ull };
		Scene Source;
		for (size_t Index = 0; Index < NonHandlerCount; ++Index)
		{
			const auto Filler = Source.CreateEntityWithUUID(
				{ EntityHigh, static_cast<uint64_t>(Index + 1) }, "No Blueprint handler");
			PF_CHECK(Tests, Filler.has_value());
			if (!Filler) return;
			if (Index == 0)
				PF_CHECK(Tests, Filler->SetBlueprint(BlueprintComponent{ ProgramAsset, false }).has_value());
			else if (Index == 1)
				PF_CHECK(Tests, Filler->SetBlueprint(BlueprintComponent{ ProgramAsset, true }).has_value());
		}
		const auto Target = Source.CreateEntityWithUUID(TargetId, "Blueprint handler after ordinary actors");
		PF_CHECK(Tests, Target.has_value());
		if (!Target) return;
		PF_CHECK(Tests, Target->SetBlueprint(BlueprintComponent{ ProgramAsset, true }).has_value());

		const auto MakeEventProgram = [&](uint32_t PropertyIndex, float Value)
		{
			BlueprintProgramSource ProgramSource;
			ProgramSource.Constants = { Value };
			ProgramSource.ScalarPropertyIds = { "startup", "input", "update" };
			ProgramSource.Instructions = {
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x5f, PropertyIndex * 3 + 1) },
				{ BlueprintOpcode::WriteScalarProperty, PropertyIndex, 0, UUID(0x5f, PropertyIndex * 3 + 2) },
				{ BlueprintOpcode::Return, 0, 0, UUID(0x5f, PropertyIndex * 3 + 3) }
			};
			const auto Verified = VerifyBlueprintProgram(std::move(ProgramSource));
			PF_CHECK(Tests, Verified.has_value());
			return Verified ? std::make_shared<const VerifiedBlueprintProgram>(std::move(*Verified))
				: std::shared_ptr<const VerifiedBlueprintProgram>{};
		};
		const auto OnCreate = MakeEventProgram(0, 1.0f);
		const auto OnPressed = MakeEventProgram(1, 2.0f);
		const auto OnUpdate = MakeEventProgram(2, 3.0f);
		std::unordered_map<std::string, float> Properties;
		uint32_t TargetResolutions = 0;
		SceneRuntimeServices Services;
		Services.ResolveBlueprintProgram = [&](const Entity& Candidate, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Candidate.GetUUID() != TargetId) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
			{
				++TargetResolutions;
				return BlueprintProgramBinding{ ProgramAsset, 1, OnCreate };
			}
			if (Event == BlueprintEventKind::OnActionPressed)
			{
				++TargetResolutions;
				return BlueprintProgramBinding{ ProgramAsset, 1, OnPressed };
			}
			if (Event == BlueprintEventKind::OnUpdate)
			{
				++TargetResolutions;
				return BlueprintProgramBinding{ ProgramAsset, 1, OnUpdate };
			}
			return std::nullopt;
		};
		Services.ApplyBlueprintPropertyWrites = [&](const Entity& Candidate,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Candidate != *Target || Writes.size() != 1) return false;
			Properties[Writes[0].PropertyId] = Writes[0].Value;
			return true;
		};
		GameplayInputService GameplayInput;
		GameplayActionMap ActionMap;
		GameplayActionDefinition Confirm{ .Id = "Confirm", .Type = ActionValueType::Digital };
		Confirm.Bindings.push_back(ActionBinding{ .Id = "Confirm.space", .Kind = ActionBindingKind::Button,
			.Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) } });
		ActionMap.Actions.push_back(std::move(Confirm));
		PF_CHECK(Tests, GameplayInput.SetActionMap(std::move(ActionMap)).has_value());
		Services.GameplayInput = &GameplayInput;
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(Source).has_value());
		PF_CHECK(Tests, Properties["startup"] == 1.0f && TargetResolutions == 1);

		InputRoutingState Routing;
		Routing.FocusedWindow = 93;
		Routing.Contexts[0] = { .Context = InputContext::Gameplay, .Consumes = InputDeviceMask::All,
			.OwnerWindow = 93, .Active = true };
		Routing.ContextCount = 1;
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed,
			.Control = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) }, .Window = 93 }));
		GameplayInput.PublishFrame(Routing);
		PF_CHECK(Tests, Runtime.Advance(Source, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Properties["input"] == 2.0f && Properties["update"] == 3.0f && TargetResolutions == 3);
		Runtime.Stop();
	}

	void TestSceneRuntimeBlueprintContactEvents(TestRunner& Tests)
	{
		std::error_code Error;
		const auto ProjectId = UUID::Generate();
		PF_CHECK(Tests, ProjectId.has_value());
		if (!ProjectId) return;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(Error) /
			("PulseForgeBlueprintContacts-" + ProjectId->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Ignore; std::filesystem::remove_all(Root, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "BlueprintContacts.pfproj", "Blueprint Contacts");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		Scene TestScene;
		constexpr UUID TriggerId{ 0x5500000000004000ull, 0x8000000000000001ull };
		constexpr UUID BodyId{ 0x5500000000004000ull, 0x8000000000000002ull };
		const auto Trigger = TestScene.CreateEntityWithUUID(TriggerId, "Blueprint trigger");
		const auto Body = TestScene.CreateEntityWithUUID(BodyId, "Blueprint body");
		PF_CHECK(Tests, Trigger.has_value() && Body.has_value());
		if (!Trigger || !Body) return;
		PF_CHECK(Tests, Trigger->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		BoxColliderComponent TriggerCollider;
		TriggerCollider.IsSensor = true;
		PF_CHECK(Tests, Trigger->SetCollider(TriggerCollider).has_value());
		PF_CHECK(Tests, Body->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f, 0.5f, 0.0f, true }).has_value());
		PF_CHECK(Tests, Body->SetBoxCollider(BoxColliderComponent{}).has_value());

		auto MakePhaseProgram = [&](float Phase)
		{
			BlueprintProgramSource Source;
			Source.Constants = { Phase };
			Source.ScalarPropertyIds = { "phase" };
			Source.Instructions = {
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(59, 1) },
				{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(59, 2) },
				{ BlueprintOpcode::Return, 0, 0, UUID(59, 3) }
			};
			const auto Verified = VerifyBlueprintProgram(std::move(Source));
			PF_CHECK(Tests, Verified.has_value());
			return Verified ? std::make_shared<const VerifiedBlueprintProgram>(std::move(*Verified))
				: std::shared_ptr<const VerifiedBlueprintProgram>{};
		};
		const auto EnterProgram = MakePhaseProgram(1.0f);
		const auto StayProgram = MakePhaseProgram(2.0f);
		const auto ExitProgram = MakePhaseProgram(3.0f);
		constexpr AssetID ProgramAsset{ 0x5600000000004000ull, 0x8000000000000001ull };
		SceneRuntimeServices Services;
		Services.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if ((Target.GetUUID() != TriggerId && Target.GetUUID() != BodyId) ||
				(Event != BlueprintEventKind::OnTriggerEnter && Event != BlueprintEventKind::OnTriggerStay &&
					Event != BlueprintEventKind::OnTriggerExit)) return std::nullopt;
			const auto Program = Event == BlueprintEventKind::OnTriggerEnter ? EnterProgram
				: Event == BlueprintEventKind::OnTriggerStay ? StayProgram : ExitProgram;
			return BlueprintProgramBinding{ ProgramAsset, 1, Program };
		};
		std::unordered_map<UUID, float, UUIDHash> Phases;
		Services.ApplyBlueprintPropertyWrites = [&](const Entity& Target, std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Writes.size() != 1 || Writes[0].PropertyId != "phase" || !std::isfinite(Writes[0].Value)) return false;
			Phases[Target.GetUUID()] = Writes[0].Value;
			return true;
		};
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(TestScene).has_value());
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Phases[TriggerId] == 1.0f && Phases[BodyId] == 1.0f);
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Phases[TriggerId] == 2.0f && Phases[BodyId] == 2.0f);
		TransformComponent Away;
		Away.Translation.x = 5.0f;
		PF_CHECK(Tests, Body->SetTransform(Away).has_value());
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Phases[TriggerId] == 3.0f && Phases[BodyId] == 3.0f);
		Runtime.Stop();

		TransformComponent OverlapAgain;
		PF_CHECK(Tests, Body->SetTransform(OverlapAgain).has_value());
		BlueprintProgramSource StopSource;
		StopSource.Instructions = {
			{ BlueprintOpcode::RequestStop, 0, 0, UUID(59, 10) },
			{ BlueprintOpcode::Return, 0, 0, UUID(59, 11) }
		};
		const auto VerifiedStop = VerifyBlueprintProgram(std::move(StopSource));
		PF_CHECK(Tests, VerifiedStop.has_value());
		if (!VerifiedStop) return;
		const auto StopProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedStop));
		uint32_t StopBindings = 0;
		uint32_t StopQueueCalls = 0;
		SceneRuntimeServices StopServices;
		StopServices.ResolveBlueprintProgram = [&](const Entity&, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event != BlueprintEventKind::OnTriggerEnter) return std::nullopt;
			++StopBindings;
			return BlueprintProgramBinding{ ProgramAsset, 2, StopProgram };
		};
		StopServices.QueueStop = [&]
		{
			++StopQueueCalls;
			return true;
		};
		SceneRuntime StopRuntime(*ProjectResult, Description, StopServices);
		PF_CHECK(Tests, StopRuntime.Start(TestScene).has_value());
		const auto StopFrame = StopRuntime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, StopFrame && StopFrame->BlueprintInstructionsExecuted == 2 &&
			StopBindings == 1 && StopQueueCalls == 1);
		const auto StopRequest = StopRuntime.GetPendingBoundaryRequest();
		PF_CHECK(Tests, StopRequest && StopRequest->Kind == SceneRuntimeBoundaryRequestKind::Stop);
		StopRuntime.Stop();

		Scene StaleContactScene;
		const auto StaleTrigger = StaleContactScene.CreateEntityWithUUID(TriggerId, "Stale Blueprint trigger");
		const auto StaleBody = StaleContactScene.CreateEntityWithUUID(BodyId, "Stale Blueprint body");
		PF_CHECK(Tests, StaleTrigger && StaleBody);
		if (!StaleTrigger || !StaleBody) return;
		PF_CHECK(Tests, StaleTrigger->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, StaleTrigger->SetCollider(TriggerCollider).has_value());
		PF_CHECK(Tests, StaleBody->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f, 0.5f, 0.0f, true }).has_value());
		PF_CHECK(Tests, StaleBody->SetBoxCollider(BoxColliderComponent{}).has_value());
		constexpr std::string_view ContactScript = "function OnTriggerEnter(other) end\n";
		std::vector<std::byte> ContactScriptBytes(ContactScript.size());
		std::transform(ContactScript.begin(), ContactScript.end(), ContactScriptBytes.begin(),
			[](char Value) { return static_cast<std::byte>(static_cast<unsigned char>(Value)); });
		const auto ContactScriptAsset = AssetOperations::CreateAssetFromBytes(ProjectResult->GetAssetRegistry(),
			ProjectResult->GetRootPath(), ContactScriptBytes, "Assets/BudgetContact.lua");
		PF_CHECK(Tests, ContactScriptAsset && StaleBody->SetScript(ScriptComponent{ ContactScriptAsset->ID }).has_value());
		if (!ContactScriptAsset) return;
		std::vector<Entity> DispatchBudgetEntities;
		DispatchBudgetEntities.reserve(BlueprintMaximumEventDispatchesPerFrame - 2);
		for (uint64_t Index = 0; Index < BlueprintMaximumEventDispatchesPerFrame - 2; ++Index)
		{
			const UUID Identifier{ 0x5d00000000004000ull, 0x8000000000000001ull + Index };
			const auto Created = StaleContactScene.CreateEntityWithUUID(Identifier, "Contact dispatch budget filler");
			PF_CHECK(Tests, Created.has_value());
			if (!Created) return;
			DispatchBudgetEntities.push_back(*Created);
		}
		BlueprintProgramSource DispatchBudgetSource;
		DispatchBudgetSource.Instructions = { { BlueprintOpcode::Return, 0, 0, UUID(59, 20) } };
		const auto VerifiedDispatchBudget = VerifyBlueprintProgram(std::move(DispatchBudgetSource));
		PF_CHECK(Tests, VerifiedDispatchBudget.has_value());
		if (!VerifiedDispatchBudget) return;
		const auto DispatchBudgetProgram = std::make_shared<const VerifiedBlueprintProgram>(
			std::move(*VerifiedDispatchBudget));
		uint32_t StaleContactUpdateResolutions = 0;
		uint32_t LuaTriggerEnterCalls = 0;
		SceneRuntimeServices StaleContactServices;
		StaleContactServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event == BlueprintEventKind::OnUpdate)
			{
				++StaleContactUpdateResolutions;
				return BlueprintProgramBinding{ ProgramAsset, 1, DispatchBudgetProgram };
			}
			if ((Target.GetUUID() != TriggerId && Target.GetUUID() != BodyId) ||
				(Event != BlueprintEventKind::OnTriggerEnter && Event != BlueprintEventKind::OnTriggerStay &&
					Event != BlueprintEventKind::OnTriggerExit)) return std::nullopt;
			const auto Program = Event == BlueprintEventKind::OnTriggerEnter ? EnterProgram
				: Event == BlueprintEventKind::OnTriggerStay ? StayProgram : ExitProgram;
			return BlueprintProgramBinding{ ProgramAsset, 1, Program };
		};
		StaleContactServices.ApplyBlueprintPropertyWrites = Services.ApplyBlueprintPropertyWrites;
		StaleContactServices.ScriptObserver = { &LuaTriggerEnterCalls,
			[](void* Context, const ScriptRuntimeObservation& Observation) noexcept
			{
				if (Observation.Kind == ScriptRuntimeObservationKind::CallbackEntered &&
					Observation.Callback == ScriptRuntimeCallback::OnTriggerEnter)
					++*static_cast<uint32_t*>(Context);
			} };
		SceneRuntime StaleContactRuntime(*ProjectResult, Description, StaleContactServices);
		PF_CHECK(Tests, StaleContactRuntime.Start(StaleContactScene).has_value());
		StaleContactUpdateResolutions = 0;
		Phases.clear();
		const auto BackloggedContactFrame = StaleContactRuntime.Advance(StaleContactScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, BackloggedContactFrame && BackloggedContactFrame->PhysicsSteps > 0 &&
			BackloggedContactFrame->BlueprintInstructionsExecuted == BlueprintMaximumEventDispatchesPerFrame &&
			StaleContactUpdateResolutions == BlueprintMaximumEventDispatchesPerFrame && Phases.empty() &&
			LuaTriggerEnterCalls == 1);
		PF_CHECK(Tests, StaleContactScene.DestroyEntity(*StaleTrigger).has_value());
		const auto ReplacementTrigger = StaleContactScene.CreateEntityWithUUID(TriggerId, "Replacement trigger without physics");
		PF_CHECK(Tests, ReplacementTrigger && *ReplacementTrigger != *StaleTrigger);
		for (const Entity& Filler : DispatchBudgetEntities)
			PF_CHECK(Tests, StaleContactScene.DestroyEntity(Filler).has_value());
		StaleContactUpdateResolutions = 0;
		const auto StaleContactDrainFrame = StaleContactRuntime.Advance(StaleContactScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, StaleContactDrainFrame.has_value() && ReplacementTrigger->IsValid() && StaleBody->IsValid());
		PF_CHECK(Tests, StaleContactUpdateResolutions < BlueprintMaximumEventDispatchesPerFrame && Phases.empty() &&
			LuaTriggerEnterCalls == 1);
		StaleContactRuntime.Stop();

		// A full Blueprint dispatch budget defers the first contact's Blueprint handler, but must not
		// prevent a later independent Lua contact from being delivered during this frame.
		Scene DeferredContactScene;
		constexpr UUID DeferredTriggerId{ 0x5800000000004000ull, 0x8000000000000001ull };
		constexpr UUID DeferredBodyId{ 0x5800000000004000ull, 0x8000000000000002ull };
		constexpr UUID LuaOnlyTriggerId{ 0x5800000000004000ull, 0x8000000000000003ull };
		constexpr UUID LuaOnlyBodyId{ 0x5800000000004000ull, 0x8000000000000004ull };
		const auto DeferredTrigger = DeferredContactScene.CreateEntityWithUUID(DeferredTriggerId, "Deferred Blueprint trigger");
		const auto DeferredBody = DeferredContactScene.CreateEntityWithUUID(DeferredBodyId, "Deferred Blueprint body");
		const auto LuaOnlyTrigger = DeferredContactScene.CreateEntityWithUUID(LuaOnlyTriggerId, "Lua-only trigger");
		const auto LuaOnlyBody = DeferredContactScene.CreateEntityWithUUID(LuaOnlyBodyId, "Lua-only body");
		PF_CHECK(Tests, DeferredTrigger && DeferredBody && LuaOnlyTrigger && LuaOnlyBody);
		if (!DeferredTrigger || !DeferredBody || !LuaOnlyTrigger || !LuaOnlyBody) return;
		PF_CHECK(Tests, DeferredTrigger->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, DeferredTrigger->SetCollider(TriggerCollider).has_value());
		PF_CHECK(Tests, DeferredBody->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f, 0.5f, 0.0f, true }).has_value());
		PF_CHECK(Tests, DeferredBody->SetBoxCollider(BoxColliderComponent{}).has_value());
		PF_CHECK(Tests, DeferredBody->SetScript(ScriptComponent{ ContactScriptAsset->ID }).has_value());
		PF_CHECK(Tests, LuaOnlyTrigger->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, LuaOnlyTrigger->SetCollider(TriggerCollider).has_value());
		PF_CHECK(Tests, LuaOnlyBody->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f, 0.5f, 0.0f, true }).has_value());
		PF_CHECK(Tests, LuaOnlyBody->SetBoxCollider(BoxColliderComponent{}).has_value());
		PF_CHECK(Tests, LuaOnlyBody->SetScript(ScriptComponent{ ContactScriptAsset->ID }).has_value());
		TransformComponent LuaOnlyTransform;
		LuaOnlyTransform.Translation.x = 10.0f;
		PF_CHECK(Tests, LuaOnlyTrigger->SetTransform(LuaOnlyTransform).has_value());
		PF_CHECK(Tests, LuaOnlyBody->SetTransform(LuaOnlyTransform).has_value());

		std::vector<Entity> DeferredBudgetEntities;
		DeferredBudgetEntities.reserve(BlueprintMaximumEventDispatchesPerFrame);
		BlueprintProgramSource DeferredBudgetSource;
		DeferredBudgetSource.Instructions = { { BlueprintOpcode::Return, 0, 0, UUID(0x5d, 30) } };
		const auto VerifiedDeferredBudget = VerifyBlueprintProgram(std::move(DeferredBudgetSource));
		PF_CHECK(Tests, VerifiedDeferredBudget.has_value());
		if (!VerifiedDeferredBudget) return;
		const auto DeferredBudgetProgram = std::make_shared<const VerifiedBlueprintProgram>(
			std::move(*VerifiedDeferredBudget));
		BlueprintProgramSource DeferredContactSource;
		DeferredContactSource.Constants = { 7.0f };
		DeferredContactSource.ScalarPropertyIds = { "deferred_contact" };
		DeferredContactSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x5d, 31) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x5d, 32) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x5d, 33) }
		};
		const auto VerifiedDeferredContact = VerifyBlueprintProgram(std::move(DeferredContactSource));
		PF_CHECK(Tests, VerifiedDeferredContact.has_value());
		if (!VerifiedDeferredContact) return;
		const auto DeferredContactProgram = std::make_shared<const VerifiedBlueprintProgram>(
			std::move(*VerifiedDeferredContact));
		for (uint64_t Index = 0; Index < BlueprintMaximumEventDispatchesPerFrame; ++Index)
		{
			const UUID Identifier{ 0x5e00000000004000ull, 0x8000000000000001ull + Index };
			auto Filler = DeferredContactScene.CreateEntityWithUUID(Identifier, "Blueprint budget filler");
			PF_CHECK(Tests, Filler.has_value());
			if (!Filler) return;
			DeferredBudgetEntities.push_back(*Filler);
		}
		std::unordered_map<UUID, uint32_t, UUIDHash> LuaDeliveries;
		std::vector<UUID> LuaDeliveryOrder;
		struct LuaContactObservation final
		{
			std::unordered_map<UUID, uint32_t, UUIDHash>* Deliveries = nullptr;
			std::vector<UUID>* Order = nullptr;
		} LuaContactState{ &LuaDeliveries, &LuaDeliveryOrder };
		SceneRuntimeServices DeferredContactServices;
		DeferredContactServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event == BlueprintEventKind::OnUpdate && Target.GetUUID().GetHigh() == 0x5e00000000004000ull)
				return BlueprintProgramBinding{ ProgramAsset, 1, DeferredBudgetProgram };
			if (Target.GetUUID() == DeferredBodyId && Event == BlueprintEventKind::OnTriggerEnter)
				return BlueprintProgramBinding{ ProgramAsset, 2, DeferredContactProgram };
			return std::nullopt;
		};
		uint32_t DeferredContactWrites = 0;
		DeferredContactServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Target.GetUUID() != DeferredBodyId || Writes.size() != 1 ||
				Writes[0].PropertyId != "deferred_contact" || Writes[0].Value != 7.0f) return false;
			++DeferredContactWrites;
			return true;
		};
		DeferredContactServices.ScriptObserver = { &LuaContactState,
			[](void* Context, const ScriptRuntimeObservation& Observation) noexcept
			{
				if (Observation.Kind == ScriptRuntimeObservationKind::CallbackEntered &&
					Observation.Callback == ScriptRuntimeCallback::OnTriggerEnter)
				{
					auto& State = *static_cast<LuaContactObservation*>(Context);
					++(*State.Deliveries)[Observation.Entity];
					State.Order->push_back(Observation.Entity);
				}
			} };
		SceneRuntime DeferredContactRuntime(*ProjectResult, Description, DeferredContactServices);
		PF_CHECK(Tests, DeferredContactRuntime.Start(DeferredContactScene).has_value());
		const auto DeferredLuaFrame = DeferredContactRuntime.Advance(DeferredContactScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, DeferredLuaFrame.has_value());
		if (DeferredLuaFrame)
			PF_CHECK(Tests, DeferredLuaFrame->BlueprintInstructionsExecuted == BlueprintMaximumEventDispatchesPerFrame);
		const std::vector<UUID> ExpectedLuaDeliveryOrder{ DeferredBodyId, LuaOnlyBodyId };
		PF_CHECK(Tests, LuaDeliveries[DeferredBodyId] == 1 && DeferredContactWrites == 0);
		PF_CHECK(Tests, LuaDeliveries[LuaOnlyBodyId] == 1 &&
			LuaDeliveryOrder == ExpectedLuaDeliveryOrder);
		for (const Entity& Filler : DeferredBudgetEntities)
			PF_CHECK(Tests, DeferredContactScene.DestroyEntity(Filler).has_value());
		const auto ResumedBlueprintFrame = DeferredContactRuntime.Advance(DeferredContactScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, ResumedBlueprintFrame && DeferredContactWrites == 1 &&
			LuaDeliveries[DeferredBodyId] == 1 && LuaDeliveries[LuaOnlyBodyId] == 1 &&
			LuaDeliveryOrder == ExpectedLuaDeliveryOrder);
		DeferredContactRuntime.Stop();
	}

	void TestSceneRuntimeBlueprintDeferredStop(TestRunner& Tests)
	{
		std::error_code Error;
		const auto ProjectId = UUID::Generate();
		PF_CHECK(Tests, ProjectId.has_value());
		if (!ProjectId) return;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(Error) /
			("PulseForgeBlueprintDeferredStop-" + ProjectId->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Ignore; std::filesystem::remove_all(Root, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "BlueprintDeferredStop.pfproj", "Blueprint Deferred Stop");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		Scene TestScene;
		constexpr UUID StopperId{ 0x5700000000004000ull, 0x8000000000000001ull };
		constexpr UUID LaterId{ 0x5700000000004000ull, 0x8000000000000002ull };
		PF_CHECK(Tests, TestScene.CreateEntityWithUUID(StopperId, "Stop request source").has_value());
		PF_CHECK(Tests, TestScene.CreateEntityWithUUID(LaterId, "Later entity").has_value());
		BlueprintProgramSource Source;
		Source.Instructions = {
			{ BlueprintOpcode::RequestStop, 0, 0, UUID(60, 1) },
			{ BlueprintOpcode::RequestPause, 1, 0, UUID(60, 2) },
			{ BlueprintOpcode::Return, 0, 0, UUID(60, 3) }
		};
		const auto Verified = VerifyBlueprintProgram(std::move(Source));
		PF_CHECK(Tests, Verified.has_value());
		if (!Verified) return;
		const auto Program = std::make_shared<const VerifiedBlueprintProgram>(std::move(*Verified));
		constexpr AssetID ProgramAsset{ 0x5800000000004000ull, 0x8000000000000001ull };
		uint32_t UpdateResolutionAttempts = 0;
		uint32_t QueueAttempts = 0;
		bool AcceptStop = true;
		SceneRuntimeServices Services;
		Services.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event == BlueprintEventKind::OnUpdate) ++UpdateResolutionAttempts;
			if (Event != BlueprintEventKind::OnUpdate || Target.GetUUID() != StopperId) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 1, Program };
		};
		Services.QueueStop = [&]
		{
			++QueueAttempts;
			return AcceptStop;
		};
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(TestScene).has_value());
		const auto Frame = Runtime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, Frame && Frame->BlueprintInstructionsExecuted == 3 && UpdateResolutionAttempts == 1 &&
			QueueAttempts == 1 && !Runtime.IsPaused());
		const auto Pending = Runtime.GetPendingBoundaryRequest();
		PF_CHECK(Tests, Pending && Pending->Kind == SceneRuntimeBoundaryRequestKind::Stop && !Pending->Scene);
		PF_CHECK(Tests, Runtime.ResolveBoundaryRequest(*Pending, SceneRuntimeBoundaryResolution::Cancelled));
		PF_CHECK(Tests, !Runtime.GetPendingBoundaryRequest().has_value());
		AcceptStop = false;
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, QueueAttempts == 2);
		PF_CHECK(Tests, UpdateResolutionAttempts == 2);
		PF_CHECK(Tests, !Runtime.GetPendingBoundaryRequest().has_value());
		const auto Diagnostics = Runtime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, Diagnostics.size() == 1 && Diagnostics[0].Entity == StopperId &&
			Diagnostics[0].Code == BlueprintProgramErrorCode::HostRejectedDeferredCall &&
			Diagnostics[0].SourceNode == UUID(60, 1));
		Runtime.Stop();

		Scene PauseScene;
		constexpr UUID PauseTarget{ 0x5900000000004000ull, 0x8000000000000001ull };
		PF_CHECK(Tests, PauseScene.CreateEntityWithUUID(PauseTarget, "Pause request source").has_value());
		BlueprintProgramSource PauseSource;
		PauseSource.Instructions = {
			{ BlueprintOpcode::RequestPause, 1, 0, UUID(61, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(61, 2) }
		};
		const auto VerifiedPause = VerifyBlueprintProgram(std::move(PauseSource));
		PF_CHECK(Tests, VerifiedPause.has_value());
		if (!VerifiedPause) return;
		const auto PauseProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedPause));
		SceneRuntimeServices PauseServices;
		PauseServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target.GetUUID() != PauseTarget || Event != BlueprintEventKind::OnUpdate) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 3, PauseProgram };
		};
		SceneRuntime PauseRuntime(*ProjectResult, Description, PauseServices);
		PF_CHECK(Tests, PauseRuntime.Start(PauseScene).has_value());
		const auto PauseFrame = PauseRuntime.Advance(PauseScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, PauseFrame && PauseFrame->BlueprintInstructionsExecuted == 2 && PauseRuntime.IsPaused());
		const auto PausedFrame = PauseRuntime.Advance(PauseScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, PausedFrame && PausedFrame->BlueprintInstructionsExecuted == 0 && PauseRuntime.IsPaused());
		PauseRuntime.Stop();

		Scene TransitionSceneState;
		constexpr UUID TransitionTarget{ 0x5a00000000004000ull, 0x8000000000000001ull };
		PF_CHECK(Tests, TransitionSceneState.CreateEntityWithUUID(TransitionTarget, "Transition request source").has_value());
		constexpr AssetID TransitionAsset{ 0x5b00000000004000ull, 0x8000000000000001ull };
		BlueprintProgramSource TransitionSource;
		TransitionSource.SceneTransitionAssets = { TransitionAsset };
		TransitionSource.Instructions = {
			{ BlueprintOpcode::RequestSceneTransition, 0, 0, UUID(62, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(62, 2) }
		};
		const auto VerifiedTransition = VerifyBlueprintProgram(std::move(TransitionSource));
		PF_CHECK(Tests, VerifiedTransition.has_value());
		if (!VerifiedTransition) return;
		const auto TransitionProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedTransition));
		uint32_t TransitionRequests = 0;
		SceneRuntimeServices TransitionServices;
		TransitionServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target.GetUUID() != TransitionTarget || Event != BlueprintEventKind::OnUpdate) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 4, TransitionProgram };
		};
		TransitionServices.QueueSceneTransition = [&](const AssetID& Requested)
		{
			++TransitionRequests;
			return Requested == TransitionAsset;
		};
		SceneRuntime TransitionRuntime(*ProjectResult, Description, TransitionServices);
		PF_CHECK(Tests, TransitionRuntime.Start(TransitionSceneState).has_value());
		const auto TransitionFrame = TransitionRuntime.Advance(TransitionSceneState, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, TransitionFrame && TransitionFrame->BlueprintInstructionsExecuted == 2 && TransitionRequests == 1);
		const auto TransitionRequest = TransitionRuntime.GetPendingBoundaryRequest();
		PF_CHECK(Tests, TransitionRequest && TransitionRequest->Kind == SceneRuntimeBoundaryRequestKind::SceneTransition &&
			TransitionRequest->Scene == TransitionAsset);
		if (TransitionRequest)
			PF_CHECK(Tests, TransitionRuntime.ResolveBoundaryRequest(
				*TransitionRequest, SceneRuntimeBoundaryResolution::Rejected));
		TransitionRuntime.Stop();

		Scene DestroyScene;
		constexpr UUID DestroyTarget{ 0x5c00000000004000ull, 0x8000000000000001ull };
		const auto DestroyEntity = DestroyScene.CreateEntityWithUUID(DestroyTarget, "Deferred destruction target");
		PF_CHECK(Tests, DestroyEntity.has_value());
		BlueprintProgramSource DestroySource;
		DestroySource.Instructions = {
			{ BlueprintOpcode::RequestDestroySelf, 0, 0, UUID(63, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(63, 2) }
		};
		const auto VerifiedDestroy = VerifyBlueprintProgram(std::move(DestroySource));
		PF_CHECK(Tests, VerifiedDestroy.has_value());
		if (!DestroyEntity || !VerifiedDestroy) return;
		const auto DestroyProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedDestroy));
		BlueprintProgramSource DestroyCallbackSource;
		DestroyCallbackSource.Constants = { 7.0f };
		DestroyCallbackSource.ScalarPropertyIds = { "destroyed" };
		DestroyCallbackSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(64, 1) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(64, 2) },
			{ BlueprintOpcode::Return, 0, 0, UUID(64, 3) }
		};
		const auto VerifiedDestroyCallback = VerifyBlueprintProgram(std::move(DestroyCallbackSource));
		PF_CHECK(Tests, VerifiedDestroyCallback.has_value());
		if (!VerifiedDestroyCallback) return;
		const auto DestroyCallbackProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedDestroyCallback));
		uint32_t DestroyCallbacks = 0;
		SceneRuntimeServices DestroyServices;
		DestroyServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target.GetUUID() != DestroyTarget) return std::nullopt;
			if (Event == BlueprintEventKind::OnUpdate) return BlueprintProgramBinding{ ProgramAsset, 5, DestroyProgram };
			if (Event == BlueprintEventKind::OnDestroy) return BlueprintProgramBinding{ ProgramAsset, 6, DestroyCallbackProgram };
			return std::nullopt;
		};
		DestroyServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Target != *DestroyEntity || Writes.size() != 1 || Writes.front().PropertyId != "destroyed" ||
				Writes.front().Value != 7.0f) return false;
			++DestroyCallbacks;
			return true;
		};
		SceneRuntime DestroyRuntime(*ProjectResult, Description, DestroyServices);
		PF_CHECK(Tests, DestroyRuntime.Start(DestroyScene).has_value());
		const auto DestroyFrame = DestroyRuntime.Advance(DestroyScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, DestroyFrame && DestroyFrame->BlueprintInstructionsExecuted == 5 && DestroyCallbacks == 1 &&
			!DestroyEntity->IsValid());
		DestroyRuntime.Stop();

		BlueprintProgramSource ForceSource;
		ForceSource.Constants = { 0.0f, 120.0f, 0.0f };
		ForceSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(65, 1) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(65, 2) },
			{ BlueprintOpcode::PushConstant, 2, 0, UUID(65, 3) },
			{ BlueprintOpcode::RequestApplyForceSelf, 0, 0, UUID(65, 4) },
			{ BlueprintOpcode::Return, 0, 0, UUID(65, 5) }
		};
		const auto VerifiedForce = VerifyBlueprintProgram(std::move(ForceSource));
		PF_CHECK(Tests, VerifiedForce.has_value());
		if (!VerifiedForce) return;
		const auto ForceProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedForce));
		SceneRuntimeDesc ForceDescription = Description;
		ForceDescription.Physics.Gravity = glm::vec3(0.0f);
		constexpr UUID ForceTarget{ 0x5d00000000004000ull, 0x8000000000000001ull };
		const auto AddPhysicsBody = [&](Scene& TargetScene, UUID Identifier, float X = 0.0f)
		{
			const auto Created = TargetScene.CreateEntityWithUUID(Identifier, "Blueprint force target");
			PF_CHECK(Tests, Created.has_value());
			if (!Created) return Entity{};
			PF_CHECK(Tests, Created->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f }).has_value());
			PF_CHECK(Tests, Created->SetBoxCollider(BoxColliderComponent{}).has_value());
			if (X != 0.0f)
			{
				TransformComponent Transform;
				Transform.Translation.x = X;
				PF_CHECK(Tests, Created->SetTransform(Transform).has_value());
			}
			return *Created;
		};
		Scene ForceScene;
		const Entity ForceEntity = AddPhysicsBody(ForceScene, ForceTarget);
		if (!ForceEntity.IsValid()) return;
		SceneRuntimeServices ForceServices;
		ForceServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != ForceEntity || Event != BlueprintEventKind::OnCreate) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 7, ForceProgram };
		};
		SceneRuntime ForceRuntime(*ProjectResult, ForceDescription, ForceServices);
		PF_CHECK(Tests, ForceRuntime.Start(ForceScene).has_value());
		const auto ForceFrame = ForceRuntime.Advance(ForceScene, Timestep(1.0 / 60.0));
		const auto ForcePosition = ForceEntity.GetTransform();
		PF_CHECK(Tests, ForceFrame.has_value());
		if (ForceFrame) PF_CHECK(Tests, ForceFrame->BlueprintInstructionsExecuted == 0);
		PF_CHECK(Tests, ForcePosition.has_value());
		if (ForcePosition) PF_CHECK(Tests, ForcePosition->Translation.y > 0.0f);
		PF_CHECK(Tests, ForceRuntime.GetBlueprintDiagnostics().empty());
		ForceRuntime.Stop();

		Scene StaleForceScene;
		const Entity StaleForceEntity = AddPhysicsBody(StaleForceScene, ForceTarget);
		if (!StaleForceEntity.IsValid()) return;
		SceneRuntimeServices StaleForceServices;
		StaleForceServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != StaleForceEntity || Event != BlueprintEventKind::OnCreate) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 8, ForceProgram };
		};
		SceneRuntime StaleForceRuntime(*ProjectResult, ForceDescription, StaleForceServices);
		PF_CHECK(Tests, StaleForceRuntime.Start(StaleForceScene).has_value());
		PF_CHECK(Tests, StaleForceScene.DestroyEntity(StaleForceEntity).has_value());
		const Entity ReplacementForceEntity = AddPhysicsBody(StaleForceScene, ForceTarget);
		PF_CHECK(Tests, ReplacementForceEntity.IsValid() && ReplacementForceEntity != StaleForceEntity);
		const auto StaleForceFrame = StaleForceRuntime.Advance(StaleForceScene, Timestep(1.0 / 60.0));
		const auto ReplacementPosition = ReplacementForceEntity.GetTransform();
		PF_CHECK(Tests, StaleForceFrame.has_value());
		PF_CHECK(Tests, ReplacementPosition.has_value());
		if (ReplacementPosition) PF_CHECK(Tests, ReplacementPosition->Translation.y == 0.0f);
		PF_CHECK(Tests, StaleForceRuntime.GetBlueprintDiagnostics().empty());
		StaleForceRuntime.Stop();

		BlueprintProgramSource BulkForceSource;
		BulkForceSource.Constants = { 0.0f, 1.0f, 0.0f };
		for (size_t Index = 0; Index < BlueprintMaximumDeferredPhysicsCallsPerEvent - 1; ++Index)
		{
			BulkForceSource.Instructions.push_back({ BlueprintOpcode::PushConstant, 0, 0, UUID(66, Index * 4 + 1) });
			BulkForceSource.Instructions.push_back({ BlueprintOpcode::PushConstant, 1, 0, UUID(66, Index * 4 + 2) });
			BulkForceSource.Instructions.push_back({ BlueprintOpcode::PushConstant, 2, 0, UUID(66, Index * 4 + 3) });
			BulkForceSource.Instructions.push_back({ BlueprintOpcode::RequestApplyForceSelf, 0, 0, UUID(66, Index * 4 + 4) });
		}
		BulkForceSource.Instructions.push_back({ BlueprintOpcode::Return, 0, 0, UUID(66, 2000) });
		const auto VerifiedBulkForce = VerifyBlueprintProgram(std::move(BulkForceSource));
		PF_CHECK(Tests, VerifiedBulkForce.has_value());
		if (!VerifiedBulkForce) return;
		const auto BulkForceProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedBulkForce));
		BlueprintProgramSource OverflowForceSource;
		OverflowForceSource.Constants = { 0.0f, 1.0f, 0.0f };
		OverflowForceSource.ScalarPropertyIds = { "health" };
		OverflowForceSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(67, 10) },
			{ BlueprintOpcode::StoreScalar, 0, 0, UUID(67, 11) },
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(67, 12) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(67, 13) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(67, 1) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(67, 2) },
			{ BlueprintOpcode::PushConstant, 2, 0, UUID(67, 3) },
			{ BlueprintOpcode::RequestApplyForceSelf, 0, 0, UUID(67, 4) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(67, 5) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(67, 6) },
			{ BlueprintOpcode::PushConstant, 2, 0, UUID(67, 7) },
			{ BlueprintOpcode::RequestApplyForceSelf, 0, 0, UUID(67, 8) },
			{ BlueprintOpcode::Return, 0, 0, UUID(67, 9) }
		};
		const auto VerifiedOverflowForce = VerifyBlueprintProgram(std::move(OverflowForceSource));
		PF_CHECK(Tests, VerifiedOverflowForce.has_value());
		if (!VerifiedOverflowForce) return;
		const auto OverflowForceProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedOverflowForce));
		constexpr UUID BulkForceTarget{ 0x5e00000000004000ull, 0x8000000000000001ull };
		constexpr UUID OverflowForceTarget{ 0x5e00000000004000ull, 0x8000000000000002ull };
		Scene OverflowForceScene;
		const Entity BulkForceEntity = AddPhysicsBody(OverflowForceScene, BulkForceTarget);
		const Entity OverflowForceEntity = AddPhysicsBody(OverflowForceScene, OverflowForceTarget, 4.0f);
		uint32_t OverflowPropertyTransactions = 0;
		SceneRuntimeServices OverflowForceServices;
		OverflowForceServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Target == OverflowForceEntity && Writes.size() == 1 && Writes.front().Value == 1.0f)
				++OverflowPropertyTransactions;
			return true;
		};
		OverflowForceServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event != BlueprintEventKind::OnCreate) return std::nullopt;
			if (Target == BulkForceEntity) return BlueprintProgramBinding{ ProgramAsset, 9, BulkForceProgram };
			if (Target == OverflowForceEntity) return BlueprintProgramBinding{ ProgramAsset, 10, OverflowForceProgram };
			return std::nullopt;
		};
		SceneRuntime OverflowForceRuntime(*ProjectResult, ForceDescription, OverflowForceServices);
		PF_CHECK(Tests, OverflowForceRuntime.Start(OverflowForceScene).has_value());
		const auto OverflowForceFrame = OverflowForceRuntime.Advance(OverflowForceScene, Timestep(1.0 / 60.0));
		const auto BulkPosition = BulkForceEntity.GetTransform();
		const auto OverflowPosition = OverflowForceEntity.GetTransform();
		PF_CHECK(Tests, OverflowForceFrame && BulkPosition && BulkPosition->Translation.y > 0.0f && OverflowPosition &&
			OverflowPosition->Translation.y == 0.0f);
		const auto OverflowDiagnostics = OverflowForceRuntime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, OverflowDiagnostics.size() == 1 && OverflowDiagnostics.front().Entity == OverflowForceTarget &&
			OverflowDiagnostics.front().Code == BlueprintProgramErrorCode::HostRejectedDeferredCall &&
			OverflowDiagnostics.front().SourceNode == UUID(67, 4));
		PF_CHECK(Tests, OverflowPropertyTransactions == 0);
		OverflowForceRuntime.Stop();

		constexpr UUID SpawnTarget{ 0x5f00000000004000ull, 0x8000000000000013ull };
		constexpr AssetID SpawnProgramAsset{ 0x5f00000000004000ull, 0x8000000000000014ull };
		BlueprintProgramSource SpawnSource;
		SpawnSource.Constants = { 3.0f, 4.0f, 5.0f };
		SpawnSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(68, 1) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(68, 2) },
			{ BlueprintOpcode::PushConstant, 2, 0, UUID(68, 3) },
			{ BlueprintOpcode::RequestSpawnEntity, 0, 0, UUID(68, 4) },
			{ BlueprintOpcode::Return, 0, 0, UUID(68, 5) }
		};
		const auto VerifiedSpawn = VerifyBlueprintProgram(std::move(SpawnSource));
		PF_CHECK(Tests, VerifiedSpawn.has_value());
		if (!VerifiedSpawn) return;
		const auto SpawnProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedSpawn));
		Scene SpawnScene;
		const auto SpawnEntity = SpawnScene.CreateEntityWithUUID(SpawnTarget, "Blueprint spawn request owner");
		PF_CHECK(Tests, SpawnEntity.has_value());
		if (!SpawnEntity) return;
		Entity CurrentSpawnTarget = *SpawnEntity;
		SceneRuntimeServices SpawnServices;
		SpawnServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target == CurrentSpawnTarget && Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ SpawnProgramAsset, 1, SpawnProgram };
			return std::nullopt;
		};
		SceneRuntime SpawnRuntime(*ProjectResult, {}, SpawnServices);
		PF_CHECK(Tests, SpawnRuntime.Start(SpawnScene).has_value());
		PF_CHECK(Tests, SpawnScene.GetEntityCount() == 1);
		PF_CHECK(Tests, SpawnRuntime.Advance(SpawnScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, SpawnScene.GetEntityCount() == 2);
		for (const Entity& Spawned : SpawnScene.GetEntities())
		{
			if (Spawned == *SpawnEntity) continue;
			const auto Tag = Spawned.GetTag();
			const auto Transform = Spawned.GetTransform();
			PF_CHECK(Tests, Tag && Tag->Name == "Blueprint Spawned Entity" && Transform &&
				Transform->Translation == glm::vec3(3.0f, 4.0f, 5.0f));
		}
		SpawnRuntime.Stop();
		Scene CancelledSpawnScene;
		const auto CancelledSpawnEntity = CancelledSpawnScene.CreateEntityWithUUID(SpawnTarget, "Cancelled Blueprint spawn owner");
		PF_CHECK(Tests, CancelledSpawnEntity.has_value());
		if (!CancelledSpawnEntity) return;
		CurrentSpawnTarget = *CancelledSpawnEntity;
		SceneRuntime CancelledSpawnRuntime(*ProjectResult, {}, SpawnServices);
		PF_CHECK(Tests, CancelledSpawnRuntime.Start(CancelledSpawnScene).has_value());
		PF_CHECK(Tests, CancelledSpawnScene.GetEntityCount() == 1);
		CancelledSpawnRuntime.Stop();
		PF_CHECK(Tests, CancelledSpawnScene.GetEntityCount() == 1);

		Scene StaleSpawnScene;
		const auto StaleSpawnEntity = StaleSpawnScene.CreateEntityWithUUID(SpawnTarget, "Stale Blueprint spawn owner");
		PF_CHECK(Tests, StaleSpawnEntity.has_value());
		if (!StaleSpawnEntity) return;
		CurrentSpawnTarget = *StaleSpawnEntity;
		SceneRuntime StaleSpawnRuntime(*ProjectResult, {}, SpawnServices);
		PF_CHECK(Tests, StaleSpawnRuntime.Start(StaleSpawnScene).has_value());
		PF_CHECK(Tests, StaleSpawnScene.DestroyEntity(*StaleSpawnEntity).has_value());
		PF_CHECK(Tests, StaleSpawnRuntime.Advance(StaleSpawnScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, StaleSpawnScene.GetEntityCount() == 0);
		StaleSpawnRuntime.Stop();

		BlueprintProgramSource FullSpawnBatchSource;
		FullSpawnBatchSource.Constants = { 8.0f, 9.0f, 10.0f };
		for (size_t SpawnIndex = 0; SpawnIndex < BlueprintMaximumEntitySpawnsPerEvent; ++SpawnIndex)
		{
			const size_t Instruction = SpawnIndex * 4;
			FullSpawnBatchSource.Instructions.push_back({ BlueprintOpcode::PushConstant, 0, 0, UUID(74, Instruction + 1) });
			FullSpawnBatchSource.Instructions.push_back({ BlueprintOpcode::PushConstant, 1, 0, UUID(74, Instruction + 2) });
			FullSpawnBatchSource.Instructions.push_back({ BlueprintOpcode::PushConstant, 2, 0, UUID(74, Instruction + 3) });
			FullSpawnBatchSource.Instructions.push_back({ BlueprintOpcode::RequestSpawnEntity, 0, 0, UUID(74, Instruction + 4) });
		}
		FullSpawnBatchSource.Instructions.push_back({ BlueprintOpcode::Return, 0, 0, UUID(74, 257) });
		const auto VerifiedFullSpawnBatch = VerifyBlueprintProgram(std::move(FullSpawnBatchSource));
		PF_CHECK(Tests, VerifiedFullSpawnBatch.has_value());
		if (!VerifiedFullSpawnBatch) return;
		const auto FullSpawnBatchProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedFullSpawnBatch));
		constexpr AssetID SpawnBatchAsset{ 0x5f00000000004000ull, 0x8000000000000005ull };
		std::array<Entity, 5> SpawnBatchOwners;
		Scene SpawnBatchScene;
		for (size_t OwnerIndex = 0; OwnerIndex < SpawnBatchOwners.size(); ++OwnerIndex)
		{
			auto Owner = SpawnBatchScene.CreateEntityWithUUID(UUID(0x5f00000000004000ull, 0x8000000000000100ull + OwnerIndex),
				"Blueprint spawn budget owner");
			PF_CHECK(Tests, Owner.has_value());
			if (!Owner) return;
			SpawnBatchOwners[OwnerIndex] = *Owner;
		}
		SceneRuntimeServices SpawnBatchServices;
		SpawnBatchServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event != BlueprintEventKind::OnCreate ||
				std::find(SpawnBatchOwners.begin(), SpawnBatchOwners.end(), Target) == SpawnBatchOwners.end()) return std::nullopt;
			return BlueprintProgramBinding{ SpawnBatchAsset, 1, FullSpawnBatchProgram };
		};
		SceneRuntime SpawnBatchRuntime(*ProjectResult, {}, SpawnBatchServices);
		PF_CHECK(Tests, SpawnBatchRuntime.Start(SpawnBatchScene).has_value());
		PF_CHECK(Tests, SpawnBatchRuntime.Advance(SpawnBatchScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, SpawnBatchScene.GetEntityCount() == SpawnBatchOwners.size() + 4 * BlueprintMaximumEntitySpawnsPerEvent);
		const auto SpawnBatchDiagnostics = SpawnBatchRuntime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, SpawnBatchDiagnostics.size() == 1 &&
			SpawnBatchDiagnostics.front().Entity == SpawnBatchOwners.back().GetUUID() &&
			SpawnBatchDiagnostics.front().Code == BlueprintProgramErrorCode::HostRejectedDeferredCall &&
			SpawnBatchDiagnostics.front().SourceNode == UUID(74, 4));
		SpawnBatchRuntime.Stop();

		constexpr UUID TimerTarget{ 0x5f00000000004000ull, 0x8000000000000003ull };
		constexpr AssetID TimerProgramAsset{ 0x5f00000000004000ull, 0x8000000000000004ull };
		BlueprintProgramSource ScheduleTimerSource;
		ScheduleTimerSource.Constants = { 0.05f };
		ScheduleTimerSource.ScalarPropertyIds = { "health" };
		ScheduleTimerSource.TimerNames = { "cooldown" };
		ScheduleTimerSource.Instructions = {
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(69, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(69, 2) }
		};
		const auto VerifiedScheduleTimer = VerifyBlueprintProgram(std::move(ScheduleTimerSource));
		PF_CHECK(Tests, VerifiedScheduleTimer.has_value());
		if (!VerifiedScheduleTimer) return;
		const auto ScheduleTimerProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedScheduleTimer));
		BlueprintProgramSource TimerCallbackSource;
		TimerCallbackSource.Constants = { 1.0f };
		TimerCallbackSource.ScalarPropertyIds = { "health" };
		TimerCallbackSource.TimerNames = { "cooldown" };
		TimerCallbackSource.Instructions = {
			{ BlueprintOpcode::JumpIfTimer, 0, 2, UUID(70, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(70, 2) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(70, 3) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(70, 4) },
			{ BlueprintOpcode::Return, 0, 0, UUID(70, 5) }
		};
		const auto VerifiedTimerCallback = VerifyBlueprintProgram(std::move(TimerCallbackSource));
		PF_CHECK(Tests, VerifiedTimerCallback.has_value());
		if (!VerifiedTimerCallback) return;
		const auto TimerCallbackProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedTimerCallback));
		Scene TimerScene;
		const auto TimerEntity = TimerScene.CreateEntityWithUUID(TimerTarget, "Blueprint timer target");
		PF_CHECK(Tests, TimerEntity.has_value());
		if (!TimerEntity) return;
		uint64_t TimerCatalogGeneration = 1;
		uint32_t TimerPropertyTransactions = 0;
		SceneRuntimeServices TimerServices;
		TimerServices.GetBlueprintProgramGeneration = [&] { return TimerCatalogGeneration; };
		TimerServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != *TimerEntity) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ TimerProgramAsset, 1, ScheduleTimerProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ TimerProgramAsset, 1, TimerCallbackProgram };
			return std::nullopt;
		};
		TimerServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Target == *TimerEntity && Writes.size() == 1 && Writes.front().PropertyId == "health" &&
				Writes.front().Value == 1.0f)
				++TimerPropertyTransactions;
			return true;
		};
		SceneRuntime TimerRuntime(*ProjectResult, {}, TimerServices);
		PF_CHECK(Tests, TimerRuntime.Start(TimerScene).has_value());
		PF_CHECK(Tests, TimerRuntime.Advance(TimerScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, TimerPropertyTransactions == 0);
		PF_CHECK(Tests, TimerRuntime.Advance(TimerScene, Timestep(0.04)).has_value());
		PF_CHECK(Tests, TimerPropertyTransactions == 1 && TimerRuntime.GetBlueprintDiagnostics().empty());
		TimerRuntime.Stop();

		Scene IsolatedRevisionScene;
		const auto IsolatedTimerEntity = IsolatedRevisionScene.CreateEntityWithUUID(TimerTarget, "Isolated revision timer target");
		constexpr UUID OtherBlueprintTarget{ 0x5f00000000004000ull, 0x8000000000000005ull };
		constexpr AssetID OtherBlueprintAsset{ 0x5f00000000004000ull, 0x8000000000000006ull };
		const auto OtherBlueprintEntity = IsolatedRevisionScene.CreateEntityWithUUID(OtherBlueprintTarget, "Other Blueprint target");
		PF_CHECK(Tests, IsolatedTimerEntity.has_value() && OtherBlueprintEntity.has_value());
		if (!IsolatedTimerEntity || !OtherBlueprintEntity) return;
		BlueprintProgramSource OtherBlueprintSource;
		OtherBlueprintSource.Instructions = { { BlueprintOpcode::Return, 0, 0, UUID(71, 1) } };
		const auto VerifiedOtherBlueprint = VerifyBlueprintProgram(std::move(OtherBlueprintSource));
		PF_CHECK(Tests, VerifiedOtherBlueprint.has_value());
		if (!VerifiedOtherBlueprint) return;
		const auto OtherBlueprintProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedOtherBlueprint));
		uint64_t IsolatedCatalogGeneration = 1;
		std::unordered_map<AssetID, uint64_t, UUIDHash> IsolatedAssetRevisions{
			{ TimerProgramAsset, 1 }, { OtherBlueprintAsset, 1 }
		};
		uint32_t IsolatedTimerTransactions = 0;
		SceneRuntimeServices IsolatedRevisionServices;
		IsolatedRevisionServices.GetBlueprintProgramGeneration = [&] { return IsolatedCatalogGeneration; };
		IsolatedRevisionServices.GetBlueprintProgramRevision = [&](const AssetID& Asset)
			{ return IsolatedAssetRevisions[Asset]; };
		IsolatedRevisionServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target == *IsolatedTimerEntity)
			{
				if (Event == BlueprintEventKind::OnCreate)
					return BlueprintProgramBinding{ TimerProgramAsset, IsolatedAssetRevisions[TimerProgramAsset], ScheduleTimerProgram };
				if (Event == BlueprintEventKind::OnTimer)
					return BlueprintProgramBinding{ TimerProgramAsset, IsolatedAssetRevisions[TimerProgramAsset], TimerCallbackProgram };
			}
			if (Target == *OtherBlueprintEntity && Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ OtherBlueprintAsset, IsolatedAssetRevisions[OtherBlueprintAsset], OtherBlueprintProgram };
			return std::nullopt;
		};
		IsolatedRevisionServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Target == *IsolatedTimerEntity && Writes.size() == 1 && Writes.front().PropertyId == "health" &&
				Writes.front().Value == 1.0f)
				++IsolatedTimerTransactions;
			return true;
		};
		SceneRuntime IsolatedRevisionRuntime(*ProjectResult, {}, IsolatedRevisionServices);
		PF_CHECK(Tests, IsolatedRevisionRuntime.Start(IsolatedRevisionScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(IsolatedRevisionRuntime) == 1);
		PF_CHECK(Tests, IsolatedRevisionRuntime.Advance(IsolatedRevisionScene, Timestep(0.02)).has_value());
		++IsolatedAssetRevisions[OtherBlueprintAsset];
		++IsolatedCatalogGeneration;
		PF_CHECK(Tests, IsolatedRevisionRuntime.Advance(IsolatedRevisionScene, Timestep(0.04)).has_value());
		PF_CHECK(Tests, IsolatedTimerTransactions == 1);
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(IsolatedRevisionRuntime) == 0);
		PF_CHECK(Tests, IsolatedRevisionRuntime.GetBlueprintDiagnostics().empty());
		IsolatedRevisionRuntime.Stop();

		Scene CancelledTimerScene;
		const auto CancelledTimerEntity = CancelledTimerScene.CreateEntityWithUUID(TimerTarget, "Cancelled timer target");
		PF_CHECK(Tests, CancelledTimerEntity.has_value());
		if (!CancelledTimerEntity) return;
		uint64_t CancelledTimerAssetRevision = 1;
		TimerServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != *CancelledTimerEntity) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ TimerProgramAsset, CancelledTimerAssetRevision, ScheduleTimerProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ TimerProgramAsset, CancelledTimerAssetRevision, TimerCallbackProgram };
			return std::nullopt;
		};
		TimerServices.GetBlueprintProgramRevision = [&](const AssetID& Asset)
			{ return Asset == TimerProgramAsset ? CancelledTimerAssetRevision : 0; };
		SceneRuntime CancelledTimerRuntime(*ProjectResult, {}, TimerServices);
		PF_CHECK(Tests, CancelledTimerRuntime.Start(CancelledTimerScene).has_value());
		PF_CHECK(Tests, CancelledTimerRuntime.Advance(CancelledTimerScene, Timestep(0.01)).has_value());
		const uint32_t TransactionsBeforeGenerationChange = TimerPropertyTransactions;
		++CancelledTimerAssetRevision;
		++TimerCatalogGeneration;
		PF_CHECK(Tests, CancelledTimerRuntime.Advance(CancelledTimerScene, Timestep(0.1)).has_value());
		PF_CHECK(Tests, TimerPropertyTransactions == TransactionsBeforeGenerationChange);
		CancelledTimerRuntime.Stop();

		CancelledTimerAssetRevision = 1;
		Scene ReplacedTimerScene;
		const auto OriginalTimerEntity = ReplacedTimerScene.CreateEntityWithUUID(TimerTarget, "Original timer incarnation");
		PF_CHECK(Tests, OriginalTimerEntity.has_value());
		if (!OriginalTimerEntity) return;
		Entity CurrentTimerEntity = *OriginalTimerEntity;
		uint32_t ReplacementTimerTransactions = 0;
		TimerServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != CurrentTimerEntity) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ TimerProgramAsset, 1, ScheduleTimerProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ TimerProgramAsset, 1, TimerCallbackProgram };
			return std::nullopt;
		};
		TimerServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Target == CurrentTimerEntity && Writes.size() == 1 && Writes.front().PropertyId == "health" &&
				Writes.front().Value == 1.0f)
				++ReplacementTimerTransactions;
			return true;
		};
		SceneRuntime ReplacedTimerRuntime(*ProjectResult, {}, TimerServices);
		PF_CHECK(Tests, ReplacedTimerRuntime.Start(ReplacedTimerScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacedTimerRuntime) == 1);
		PF_CHECK(Tests, ReplacedTimerRuntime.Advance(ReplacedTimerScene, Timestep(0.01)).has_value());
		PF_CHECK(Tests, ReplacedTimerScene.DestroyEntity(CurrentTimerEntity).has_value());
		PF_CHECK(Tests, ReplacedTimerRuntime.Advance(ReplacedTimerScene, Timestep(0.04)).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacedTimerRuntime) == 0);
		const auto ReplacementTimerEntity = ReplacedTimerScene.CreateEntityWithUUID(TimerTarget, "Replacement timer incarnation");
		PF_CHECK(Tests, ReplacementTimerEntity.has_value() && *ReplacementTimerEntity != CurrentTimerEntity);
		if (!ReplacementTimerEntity) return;
		CurrentTimerEntity = *ReplacementTimerEntity;
		PF_CHECK(Tests, ReplacedTimerRuntime.Advance(ReplacedTimerScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, ReplacementTimerTransactions == 0);
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacedTimerRuntime) == 1);
		PF_CHECK(Tests, ReplacedTimerRuntime.Advance(ReplacedTimerScene, Timestep(0.06)).has_value());
		PF_CHECK(Tests, ReplacementTimerTransactions == 1 && ReplacedTimerRuntime.GetBlueprintDiagnostics().empty());
		ReplacedTimerRuntime.Stop();

		const std::vector<std::byte> WaveBytes = MakeBlueprintTestWave();
		const auto AudioAsset = AssetOperations::CreateAssetFromBytes(ProjectResult->GetAssetRegistry(),
			ProjectResult->GetRootPath(), WaveBytes, "Assets/BlueprintAudio.wav");
		PF_CHECK(Tests, AudioAsset.has_value());
		if (!AudioAsset) return;
		constexpr UUID AudioTarget{ 0x5f00000000004000ull, 0x8000000000000001ull };
		Scene AudioControlScene;
		const auto AudioEntity = AudioControlScene.CreateEntityWithUUID(AudioTarget, "Blueprint audio control target");
		PF_CHECK(Tests, AudioEntity.has_value());
		if (!AudioEntity) return;
		PF_CHECK(Tests, AudioEntity->SetAudioSource(AudioSourceComponent{ AudioAsset->ID, 1.0f, true, true, false }).has_value());
		PF_CHECK(Tests, AudioEntity->SetAudioListener(AudioListenerComponent{}).has_value());
		BlueprintProgramSource AudioControlSource;
		AudioControlSource.Instructions = {
			{ BlueprintOpcode::RequestAudioControlSelf,
				static_cast<uint32_t>(BlueprintAudioControl::Pause), 0, UUID(68, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(68, 2) }
		};
		const auto VerifiedAudioControl = VerifyBlueprintProgram(std::move(AudioControlSource));
		PF_CHECK(Tests, VerifiedAudioControl.has_value());
		if (!VerifiedAudioControl) return;
		const auto AudioControlProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedAudioControl));
		SceneRuntimeServices AudioControlServices;
		AudioControlServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target.GetUUID() != AudioTarget || Event != BlueprintEventKind::OnCreate) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 11, AudioControlProgram };
		};
		SceneRuntime AudioControlRuntime(*ProjectResult, ForceDescription, AudioControlServices);
		PF_CHECK(Tests, AudioControlRuntime.Start(AudioControlScene).has_value());
		const auto AudioControlFrame = AudioControlRuntime.Advance(AudioControlScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, AudioControlFrame.has_value());
		PF_CHECK(Tests, AudioControlRuntime.GetBlueprintDiagnostics().empty());
		AudioControlRuntime.Stop();
	}

	void TestSceneRuntimeBlueprintPhysicsRaycastParity(TestRunner& Tests)
	{
		std::error_code Error;
		const auto ProjectId = UUID::Generate();
		PF_CHECK(Tests, ProjectId.has_value());
		if (!ProjectId) return;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(Error) /
			("PulseForgeBlueprintRaycastParity-" + ProjectId->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Ignore; std::filesystem::remove_all(Root, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "BlueprintRaycastParity.pfproj", "Blueprint Raycast Parity");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		constexpr UUID TargetID{ 0x5700000000004000ull, 0x8000000000000001ull };
		constexpr UUID BlueprintCallerID{ 0x5700000000004000ull, 0x8000000000000002ull };
		constexpr UUID LuaCallerID{ 0x5700000000004000ull, 0x8000000000000003ull };
		Scene TestScene;
		const auto Target = TestScene.CreateEntityWithUUID(TargetID, "Blueprint raycast target");
		const auto LuaTarget = TestScene.CreateEntityWithUUID(UUID(0x5700000000004000ull, 4), "Lua raycast target");
		const auto BlueprintCaller = TestScene.CreateEntityWithUUID(BlueprintCallerID, "Blueprint raycast caller");
		const auto LuaCaller = TestScene.CreateEntityWithUUID(LuaCallerID, "Lua raycast caller");
		PF_CHECK(Tests, Target && LuaTarget && BlueprintCaller && LuaCaller);
		if (!Target || !LuaTarget || !BlueprintCaller || !LuaCaller) return;
		TransformComponent TargetTransform;
		TargetTransform.Translation.x = 4.0f;
		PF_CHECK(Tests, Target->SetTransform(TargetTransform).has_value());
		PF_CHECK(Tests, Target->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, Target->SetCollider(BoxColliderComponent{}).has_value());
		TransformComponent LuaTargetTransform;
		LuaTargetTransform.Translation.x = 104.0f;
		PF_CHECK(Tests, LuaTarget->SetTransform(LuaTargetTransform).has_value());
		PF_CHECK(Tests, LuaTarget->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, LuaTarget->SetCollider(BoxColliderComponent{}).has_value());
		TransformComponent LuaCallerTransform;
		LuaCallerTransform.Translation.x = 100.0f;
		PF_CHECK(Tests, LuaCaller->SetTransform(LuaCallerTransform).has_value());
		PF_CHECK(Tests, LuaCaller->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, LuaCaller->SetCollider(BoxColliderComponent{}).has_value());
		PF_CHECK(Tests, BlueprintCaller->SetRigidbody({ RigidbodyMotionType::Static }).has_value());
		PF_CHECK(Tests, BlueprintCaller->SetCollider(BoxColliderComponent{}).has_value());

		const std::string LuaSource = "function OnUpdate()\n"
			"  local hit = physics.raycast(100, 0, 0, 1, 0, 0, 20)\n"
			"  assert(hit ~= nil and hit.uuid == '" + LuaTarget->GetUUID().ToString() + "')\n"
			"  assert(hit.entity:uuid() == hit.uuid and hit.fraction > 0)\n"
			"  assert(entity:set_translation(42, 0, 0))\n"
			"end\n";
		std::vector<std::byte> LuaBytes(LuaSource.size());
		std::transform(LuaSource.begin(), LuaSource.end(), LuaBytes.begin(),
			[](char Value) { return static_cast<std::byte>(static_cast<unsigned char>(Value)); });
		const auto LuaAsset = AssetOperations::CreateAssetFromBytes(ProjectResult->GetAssetRegistry(),
			ProjectResult->GetRootPath(), LuaBytes, "Assets/BlueprintRaycastParity.lua");
		PF_CHECK(Tests, LuaAsset.has_value());
		if (!LuaAsset) return;
		PF_CHECK(Tests, LuaCaller->SetScript(ScriptComponent{ LuaAsset->ID }).has_value());

		BlueprintProgramSource Source;
		Source.Constants = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 20.0f,
			0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 20.0f };
		Source.ScalarPropertyIds = { "raycast-target-hit", "raycast-self-excluded" };
		for (uint32_t Index = 0; Index < 7; ++Index)
			Source.Instructions.push_back({ BlueprintOpcode::PushConstant, Index, 0, UUID(71, Index + 1) });
		Source.Instructions.insert(Source.Instructions.end(), {
			{ BlueprintOpcode::Raycast, 0, 0, UUID(71, 8) },
			{ BlueprintOpcode::StoreScalar, 0, 0, UUID(71, 9) }
		});
		for (uint32_t Index = 7; Index < 14; ++Index)
			Source.Instructions.push_back({ BlueprintOpcode::PushConstant, Index, 0, UUID(71, Index + 1) });
		Source.Instructions.insert(Source.Instructions.end(), {
			{ BlueprintOpcode::Raycast, 0, 0, UUID(71, 15) },
			{ BlueprintOpcode::StoreScalar, 1, 0, UUID(71, 16) },
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(71, 17) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(71, 18) },
			{ BlueprintOpcode::LoadScalar, 1, 0, UUID(71, 19) },
			{ BlueprintOpcode::WriteScalarProperty, 1, 0, UUID(71, 20) },
			{ BlueprintOpcode::Return, 0, 0, UUID(71, 21) }
		});
		const auto Verified = VerifyBlueprintProgram(std::move(Source));
		PF_CHECK(Tests, Verified.has_value());
		if (!Verified) return;
		const auto Program = std::make_shared<const VerifiedBlueprintProgram>(std::move(*Verified));
		constexpr AssetID ProgramAsset{ 0x5800000000004000ull, 0x8000000000000001ull };
		float BlueprintTargetHitValue = 0.0f;
		float BlueprintSelfExcludedValue = 1.0f;
		uint32_t BlueprintPropertyTransactions = 0;
		SceneRuntimeServices Services;
		Services.ResolveBlueprintProgram = [&](const Entity& EntityValue, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (EntityValue.GetUUID() != BlueprintCallerID || Event != BlueprintEventKind::OnUpdate) return std::nullopt;
			return BlueprintProgramBinding{ ProgramAsset, 1, Program };
		};
		Services.ApplyBlueprintPropertyWrites = [&](const Entity& EntityValue,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (EntityValue.GetUUID() != BlueprintCallerID || Writes.size() != 2 ||
				Writes[0].PropertyId != "raycast-target-hit" || Writes[1].PropertyId != "raycast-self-excluded") return false;
			BlueprintTargetHitValue = Writes[0].Value;
			BlueprintSelfExcludedValue = Writes[1].Value;
			++BlueprintPropertyTransactions;
			return true;
		};
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		Description.Physics.Gravity = glm::vec3(0.0f);
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(TestScene).has_value());
		PF_CHECK(Tests, Runtime.Advance(TestScene, Timestep(1.0 / 60.0)).has_value());
		const auto LuaPosition = LuaCaller->GetTransform();
		PF_CHECK(Tests, LuaPosition && LuaPosition->Translation.x == 42.0f);
		PF_CHECK(Tests, BlueprintPropertyTransactions == 1 && BlueprintTargetHitValue == 1.0f &&
			BlueprintSelfExcludedValue == 0.0f);
		PF_CHECK(Tests, Runtime.GetScriptDiagnostics().empty() && Runtime.GetBlueprintDiagnostics().empty());
		Runtime.Stop();

		BlueprintProgramSource BudgetSource;
		BudgetSource.Constants = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f };
		BudgetSource.ScalarPropertyIds = { "raycast-budget" };
		for (uint32_t Index = 0; Index < 7; ++Index)
			BudgetSource.Instructions.push_back({ BlueprintOpcode::PushConstant, Index, 0, UUID(72, Index + 1) });
		BudgetSource.Instructions.insert(BudgetSource.Instructions.end(), {
			{ BlueprintOpcode::Raycast, 0, 0, UUID(72, 8) },
			{ BlueprintOpcode::StoreScalar, 0, 0, UUID(72, 9) },
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(72, 10) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(72, 11) },
			{ BlueprintOpcode::Return, 0, 0, UUID(72, 12) }
		});
		const auto VerifiedBudgetProgram = VerifyBlueprintProgram(std::move(BudgetSource));
		PF_CHECK(Tests, VerifiedBudgetProgram.has_value());
		if (!VerifiedBudgetProgram) return;
		const auto BudgetProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedBudgetProgram));
		constexpr AssetID BudgetProgramAsset{ 0x5800000000004000ull, 0x8000000000000002ull };
		std::vector<Entity> BudgetActors;
		BudgetActors.reserve(BlueprintMaximumPhysicsQueriesPerFrame + 1);
		Scene BudgetScene;
		for (uint32_t Index = 0; Index < BlueprintMaximumPhysicsQueriesPerFrame + 1; ++Index)
		{
			const UUID Identifier{ 0x5900000000004000ull, 0x8000000000000001ull + Index };
			const auto Actor = BudgetScene.CreateEntityWithUUID(Identifier, "Blueprint raycast budget actor");
			PF_CHECK(Tests, Actor && Actor->SetBlueprint(BlueprintComponent{ BudgetProgramAsset, true }));
			if (!Actor) return;
			BudgetActors.push_back(*Actor);
		}
		uint32_t BudgetPropertyTransactions = 0;
		SceneRuntimeServices BudgetServices;
		BudgetServices.ResolveBlueprintProgram = [&](const Entity&, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event != BlueprintEventKind::OnUpdate) return std::nullopt;
			return BlueprintProgramBinding{ BudgetProgramAsset, 1, BudgetProgram };
		};
		BudgetServices.ApplyBlueprintPropertyWrites = [&](const Entity&,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Writes.size() != 1 || Writes.front().PropertyId != "raycast-budget") return false;
			++BudgetPropertyTransactions;
			return true;
		};
		SceneRuntime BudgetRuntime(*ProjectResult, Description, BudgetServices);
		PF_CHECK(Tests, BudgetRuntime.Start(BudgetScene).has_value());
		const auto SaturatedFrame = BudgetRuntime.Advance(BudgetScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, SaturatedFrame.has_value());
		PF_CHECK(Tests, BudgetPropertyTransactions == BlueprintMaximumPhysicsQueriesPerFrame);
		PF_CHECK(Tests, SaturatedFrame &&
			SaturatedFrame->BlueprintInstructionsExecuted == BlueprintMaximumPhysicsQueriesPerFrame * 12 + 8);
		const auto SaturatedDiagnostics = BudgetRuntime.GetBlueprintDiagnostics();
		const auto ExhaustedActor = std::find_if(SaturatedDiagnostics.begin(), SaturatedDiagnostics.end(),
			[](const BlueprintRuntimeDiagnostic& Diagnostic)
			{
				return Diagnostic.Code == BlueprintProgramErrorCode::EventBudgetExceeded &&
				Diagnostic.SourceNode == UUID(72, 8);
			});
		PF_CHECK(Tests, SaturatedDiagnostics.size() == 1 && ExhaustedActor != SaturatedDiagnostics.end());
		if (ExhaustedActor != SaturatedDiagnostics.end())
		{
			for (const Entity& Actor : BudgetActors)
			{
				if (Actor.GetUUID() == ExhaustedActor->Entity) continue;
				PF_CHECK(Tests, BudgetScene.DestroyEntity(Actor).has_value());
			}
			const auto RecoveredFrame = BudgetRuntime.Advance(BudgetScene, Timestep(1.0 / 60.0));
			PF_CHECK(Tests, RecoveredFrame.has_value());
			PF_CHECK(Tests, BudgetPropertyTransactions == BlueprintMaximumPhysicsQueriesPerFrame + 1);
			PF_CHECK(Tests, RecoveredFrame && RecoveredFrame->BlueprintInstructionsExecuted == 12);
			const auto RecoveredDiagnostics = BudgetRuntime.GetBlueprintDiagnostics();
			PF_CHECK(Tests, RecoveredDiagnostics.size() == 1 &&
				RecoveredDiagnostics.front().Entity == ExhaustedActor->Entity &&
				RecoveredDiagnostics.front().Code == BlueprintProgramErrorCode::EventBudgetExceeded);
		}
		BudgetRuntime.Stop();
	}

	void TestBlueprintTimerOwnershipAndCapacity(TestRunner& Tests)
	{
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) /
			("PulseForge Blueprint Timer Ownership " + Identifier->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct DirectoryCleanup final
		{
			std::filesystem::path Path;
			~DirectoryCleanup()
			{
				std::error_code Ignore;
				std::filesystem::remove_all(Path, Ignore);
			}
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "TimerOwnership.pfproj", "Timer Ownership");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		const auto Verify = [&](BlueprintProgramSource Source)
			-> std::shared_ptr<const VerifiedBlueprintProgram>
		{
			auto Result = VerifyBlueprintProgram(std::move(Source));
			PF_CHECK(Tests, Result.has_value());
			if (!Result) return {};
			return std::make_shared<const VerifiedBlueprintProgram>(std::move(*Result));
		};

		// The second timer must remain queued while the first requests a transition. Rejecting that
		// boundary resumes this same runtime, where the preserved timer gets its one callback.
		const UUID BoundaryTarget{ 0x7400000000004000ull, 0x8000000000000001ull };
		const AssetID BoundaryProgramAsset{ 0x7400000000004000ull, 0x8000000000000002ull };
		const AssetID MissingDestination{ 0x7400000000004000ull, 0xdeadbeefull };
		BlueprintProgramSource ScheduleBoundaryTimers;
		ScheduleBoundaryTimers.Constants = { 0.05f };
		ScheduleBoundaryTimers.ScalarPropertyIds = { "transition_effect", "deferred_effect" };
		ScheduleBoundaryTimers.TimerNames = { "request_transition", "deferred_effect" };
		ScheduleBoundaryTimers.Instructions = {
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(0x74, 1) },
			{ BlueprintOpcode::RequestTimerSelf, 1, 0, UUID(0x74, 2) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x74, 3) }
		};
		const auto BoundaryCreateProgram = Verify(std::move(ScheduleBoundaryTimers));
		BlueprintProgramSource BoundaryTimerCallbacks;
		BoundaryTimerCallbacks.Constants = { 1.0f, 2.0f };
		BoundaryTimerCallbacks.ScalarPropertyIds = { "transition_effect", "deferred_effect" };
		BoundaryTimerCallbacks.TimerNames = { "request_transition", "deferred_effect" };
		BoundaryTimerCallbacks.SceneTransitionAssets = { MissingDestination };
		BoundaryTimerCallbacks.Instructions = {
			{ BlueprintOpcode::JumpIfTimer, 0, 3, UUID(0x75, 1) },
			{ BlueprintOpcode::JumpIfTimer, 1, 7, UUID(0x75, 2) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 3) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x75, 4) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x75, 5) },
			{ BlueprintOpcode::RequestSceneTransition, 0, 0, UUID(0x75, 6) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 7) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(0x75, 8) },
			{ BlueprintOpcode::WriteScalarProperty, 1, 0, UUID(0x75, 9) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 10) }
		};
		const auto BoundaryTimerProgram = Verify(std::move(BoundaryTimerCallbacks));
		PF_CHECK(Tests, BoundaryCreateProgram && BoundaryTimerProgram);
		if (!BoundaryCreateProgram || !BoundaryTimerProgram) return;
		Scene BoundaryScene;
		const auto BoundaryEntity = BoundaryScene.CreateEntityWithUUID(BoundaryTarget, "Timer boundary target");
		PF_CHECK(Tests, BoundaryEntity.has_value());
		if (!BoundaryEntity) return;
		std::vector<std::string> BoundaryEffects;
		SceneRuntimeServices BoundaryServices;
		BoundaryServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != *BoundaryEntity) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ BoundaryProgramAsset, 1, BoundaryCreateProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ BoundaryProgramAsset, 1, BoundaryTimerProgram };
			return std::nullopt;
		};
		BoundaryServices.QueueSceneTransition = [](const AssetID&) { return true; };
		BoundaryServices.ApplyBlueprintPropertyWrites = [&](const Entity&,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Writes.size() != 1) return false;
			BoundaryEffects.push_back(Writes.front().PropertyId);
			return true;
		};
		SceneRuntime BoundaryRuntime(*ProjectResult, {}, BoundaryServices);
		PF_CHECK(Tests, BoundaryRuntime.Start(BoundaryScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(BoundaryRuntime) == 2);
		PF_CHECK(Tests, BoundaryRuntime.Advance(BoundaryScene, Timestep(0.1)).has_value());
		const auto RejectedRequest = BoundaryRuntime.GetPendingBoundaryRequest();
		PF_CHECK(Tests, RejectedRequest && RejectedRequest->Kind == SceneRuntimeBoundaryRequestKind::SceneTransition);
		PF_CHECK(Tests, BoundaryEffects == std::vector<std::string>{ "transition_effect" });
		if (RejectedRequest)
			PF_CHECK(Tests, BoundaryRuntime.ResolveBoundaryRequest(
				*RejectedRequest, SceneRuntimeBoundaryResolution::Rejected));
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(BoundaryRuntime) == 1);
		PF_CHECK(Tests, BoundaryRuntime.Advance(BoundaryScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, BoundaryEffects == (std::vector<std::string>{ "transition_effect", "deferred_effect" }));
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(BoundaryRuntime) == 0);
		PF_CHECK(Tests, BoundaryRuntime.Advance(BoundaryScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, BoundaryEffects.size() == 2);
		BoundaryRuntime.Stop();
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(BoundaryRuntime) == 0);

		// A committed boundary retires the old runtime's remaining timers when that session stops.
		BoundaryEffects.clear();
		SceneRuntime CommittedBoundaryRuntime(*ProjectResult, {}, BoundaryServices);
		PF_CHECK(Tests, CommittedBoundaryRuntime.Start(BoundaryScene).has_value());
		PF_CHECK(Tests, CommittedBoundaryRuntime.Advance(BoundaryScene, Timestep(0.1)).has_value());
		const auto CommittedRequest = CommittedBoundaryRuntime.GetPendingBoundaryRequest();
		PF_CHECK(Tests, CommittedRequest && SceneRuntimeTimerTestAccess::PendingTimers(CommittedBoundaryRuntime) == 1);
		if (CommittedRequest)
			PF_CHECK(Tests, CommittedBoundaryRuntime.ResolveBoundaryRequest(
				*CommittedRequest, SceneRuntimeBoundaryResolution::Committed));
		PF_CHECK(Tests, BoundaryEffects == std::vector<std::string>{ "transition_effect" });
		CommittedBoundaryRuntime.Stop();
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CommittedBoundaryRuntime) == 0);
		SceneRuntime ReplacementRuntime(*ProjectResult, {});
		PF_CHECK(Tests, ReplacementRuntime.Start(BoundaryScene).has_value());
		PF_CHECK(Tests, ReplacementRuntime.Advance(BoundaryScene, Timestep(1.0)).has_value());
		PF_CHECK(Tests, BoundaryEffects == std::vector<std::string>{ "transition_effect" });
		ReplacementRuntime.Stop();

		// A callback may rearm its own one-shot. The old occurrence is consumed before callback
		// execution, and the newly scheduled occurrence is outside this frame's due snapshot.
		const UUID RearmTarget{ 0x7500000000004000ull, 0x8000000000000001ull };
		const AssetID RearmProgramAsset{ 0x7500000000004000ull, 0x8000000000000002ull };
		BlueprintProgramSource RearmCreateSource;
		RearmCreateSource.Constants = { BlueprintMinimumTimerDelaySeconds };
		RearmCreateSource.ScalarPropertyIds = { "rearm_tick" };
		RearmCreateSource.TimerNames = { "self_rearm" };
		RearmCreateSource.Instructions = {
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(0x75, 11) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 12) }
		};
		BlueprintProgramSource RearmCallbackSource;
		RearmCallbackSource.Constants = { BlueprintMinimumTimerDelaySeconds, 1.0f };
		RearmCallbackSource.ScalarPropertyIds = { "rearm_tick" };
		RearmCallbackSource.TimerNames = { "self_rearm" };
		RearmCallbackSource.Instructions = {
			{ BlueprintOpcode::JumpIfTimer, 0, 2, UUID(0x75, 13) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 14) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(0x75, 15) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x75, 16) },
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(0x75, 17) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 18) }
		};
		const auto RearmCreateProgram = Verify(std::move(RearmCreateSource));
		const auto RearmCallbackProgram = Verify(std::move(RearmCallbackSource));
		PF_CHECK(Tests, RearmCreateProgram && RearmCallbackProgram);
		if (!RearmCreateProgram || !RearmCallbackProgram) return;
		BlueprintProgramSource ZeroDelaySource;
		ZeroDelaySource.Constants = { 0.0f };
		ZeroDelaySource.TimerNames = { "zero_delay" };
		ZeroDelaySource.Instructions = {
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(0x75, 19) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 20) }
		};
		const auto ZeroDelayProgram = VerifyBlueprintProgram(std::move(ZeroDelaySource));
		PF_CHECK(Tests, !ZeroDelayProgram && ZeroDelayProgram.error().Code == BlueprintProgramErrorCode::InvalidOperand);
		Scene RearmScene;
		const auto RearmEntity = RearmScene.CreateEntityWithUUID(RearmTarget, "Blueprint self rearm target");
		PF_CHECK(Tests, RearmEntity.has_value());
		if (!RearmEntity) return;
		uint32_t RearmCallbacks = 0;
		SceneRuntimeServices RearmServices;
		RearmServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != *RearmEntity) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ RearmProgramAsset, 1, RearmCreateProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ RearmProgramAsset, 1, RearmCallbackProgram };
			return std::nullopt;
		};
		RearmServices.ApplyBlueprintPropertyWrites = [&](const Entity&, std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Writes.size() == 1 && Writes.front().PropertyId == "rearm_tick") ++RearmCallbacks;
			return Writes.size() == 1;
		};
		SceneRuntime RearmRuntime(*ProjectResult, {}, RearmServices);
		PF_CHECK(Tests, RearmRuntime.Start(RearmScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(RearmRuntime) == 1);
		PF_CHECK(Tests, RearmRuntime.Advance(RearmScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, RearmCallbacks == 1 && SceneRuntimeTimerTestAccess::PendingTimers(RearmRuntime) == 1);
		PF_CHECK(Tests, RearmRuntime.Advance(RearmScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, RearmCallbacks == 2 && SceneRuntimeTimerTestAccess::PendingTimers(RearmRuntime) == 1);
		RearmRuntime.Stop();
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(RearmRuntime) == 0);

		// A reschedule of an undispatched key gets a new occurrence identity. The old due snapshot
		// cannot deliver it, and the replacement retains its new deadline for a later frame.
		const UUID ReplacementTarget{ 0x7550000000004000ull, 0x8000000000000001ull };
		const AssetID ReplacementProgramAsset{ 0x7550000000004000ull, 0x8000000000000002ull };
		BlueprintProgramSource ReplacementCreateSource;
		ReplacementCreateSource.Constants = { BlueprintMinimumTimerDelaySeconds };
		ReplacementCreateSource.ScalarPropertyIds = { "replacement_callback", "target_callback" };
		ReplacementCreateSource.TimerNames = { "replace_first", "replace_second" };
		ReplacementCreateSource.Instructions = {
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(0x75, 21) },
			{ BlueprintOpcode::RequestTimerSelf, 1, 0, UUID(0x75, 22) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 23) }
		};
		BlueprintProgramSource ReplacementCallbackSource;
		ReplacementCallbackSource.Constants = { 1.0f, 2.0f, 0.05f };
		ReplacementCallbackSource.ScalarPropertyIds = { "replacement_callback", "target_callback" };
		ReplacementCallbackSource.TimerNames = { "replace_first", "replace_second" };
		ReplacementCallbackSource.Instructions = {
			{ BlueprintOpcode::JumpIfTimer, 0, 3, UUID(0x75, 24) },
			{ BlueprintOpcode::JumpIfTimer, 1, 7, UUID(0x75, 25) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 26) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x75, 27) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x75, 28) },
			{ BlueprintOpcode::RequestTimerSelf, 1, 2, UUID(0x75, 29) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 30) },
			{ BlueprintOpcode::PushConstant, 1, 0, UUID(0x75, 31) },
			{ BlueprintOpcode::WriteScalarProperty, 1, 0, UUID(0x75, 32) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x75, 33) }
		};
		const auto ReplacementCreateProgram = Verify(std::move(ReplacementCreateSource));
		const auto ReplacementCallbackProgram = Verify(std::move(ReplacementCallbackSource));
		PF_CHECK(Tests, ReplacementCreateProgram && ReplacementCallbackProgram);
		if (!ReplacementCreateProgram || !ReplacementCallbackProgram) return;
		Scene ReplacementScene;
		const auto ReplacementEntity = ReplacementScene.CreateEntityWithUUID(ReplacementTarget, "Blueprint replacement target");
		PF_CHECK(Tests, ReplacementEntity.has_value());
		if (!ReplacementEntity) return;
		std::vector<std::string> ReplacementEffects;
		SceneRuntimeServices ReplacementServices;
		ReplacementServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Target != *ReplacementEntity) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ ReplacementProgramAsset, 1, ReplacementCreateProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ ReplacementProgramAsset, 1, ReplacementCallbackProgram };
			return std::nullopt;
		};
		ReplacementServices.ApplyBlueprintPropertyWrites = [&](const Entity&,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Writes.size() != 1) return false;
			ReplacementEffects.push_back(Writes.front().PropertyId);
			return true;
		};
		SceneRuntime ReplacementKeyRuntime(*ProjectResult, {}, ReplacementServices);
		PF_CHECK(Tests, ReplacementKeyRuntime.Start(ReplacementScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacementKeyRuntime) == 2);
		PF_CHECK(Tests, ReplacementKeyRuntime.Advance(ReplacementScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, ReplacementEffects == std::vector<std::string>{ "replacement_callback" });
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacementKeyRuntime) == 1);
		PF_CHECK(Tests, ReplacementKeyRuntime.Advance(ReplacementScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, ReplacementEffects == std::vector<std::string>{ "replacement_callback" });
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacementKeyRuntime) == 1);
		PF_CHECK(Tests, ReplacementKeyRuntime.Advance(ReplacementScene, Timestep(0.04)).has_value());
		PF_CHECK(Tests, ReplacementEffects == (std::vector<std::string>{ "replacement_callback", "target_callback" }));
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(ReplacementKeyRuntime) == 0);
		ReplacementKeyRuntime.Stop();

		// Fill the production 1,024 timer limit. On the first due callback, a 32-timer batch must
		// be rejected atomically because only the consumed one-shot's slot is free. A one-dispatch
		// test budget leaves the other 1,023 due occurrences in the runtime for the next frame.
		constexpr size_t TimedActors = 32;
		constexpr size_t TimersPerActor = 32;
		static_assert(TimedActors * TimersPerActor == BlueprintMaximumScheduledTimers);
		const AssetID CapacityProgramAsset{ 0x7600000000004000ull, 0x8000000000000001ull };
		std::vector<std::string> DueNames;
		std::vector<std::string> ReplacementNames;
		for (size_t Index = 0; Index < TimersPerActor; ++Index)
		{
			DueNames.push_back("due_" + std::to_string(Index));
			ReplacementNames.push_back("extra_" + std::to_string(Index));
		}
		BlueprintProgramSource CapacitySchedule;
		CapacitySchedule.Constants = { 0.01f };
		CapacitySchedule.TimerNames = DueNames;
		for (size_t Index = 0; Index < TimersPerActor; ++Index)
			CapacitySchedule.ScalarPropertyIds.push_back("due_effect_" + std::to_string(Index));
		for (size_t Index = 0; Index < TimersPerActor; ++Index)
			CapacitySchedule.Instructions.push_back({ BlueprintOpcode::RequestTimerSelf,
				static_cast<uint32_t>(Index), 0, UUID(0x76, Index + 1) });
		CapacitySchedule.Instructions.push_back({ BlueprintOpcode::Return, 0, 0, UUID(0x76, 100) });
		const auto CapacityCreateProgram = Verify(std::move(CapacitySchedule));
		BlueprintProgramSource CapacityCallbacks;
		CapacityCallbacks.TimerNames = DueNames;
		CapacityCallbacks.TimerNames.insert(CapacityCallbacks.TimerNames.end(),
			ReplacementNames.begin(), ReplacementNames.end());
		CapacityCallbacks.ScalarPropertyIds.reserve(TimersPerActor);
		CapacityCallbacks.Constants.reserve(TimersPerActor + 1);
		for (size_t Index = 0; Index < TimersPerActor; ++Index)
		{
			CapacityCallbacks.ScalarPropertyIds.push_back("due_effect_" + std::to_string(Index));
			CapacityCallbacks.Constants.push_back(static_cast<float>(Index));
			CapacityCallbacks.Instructions.push_back({ BlueprintOpcode::JumpIfTimer,
				static_cast<uint32_t>(Index), 0, UUID(0x77, Index + 1) });
		}
		CapacityCallbacks.Constants.push_back(0.01f);
		CapacityCallbacks.Instructions.push_back({ BlueprintOpcode::Return, 0, 0, UUID(0x77, 100) });
		for (size_t Index = 0; Index < TimersPerActor; ++Index)
		{
			CapacityCallbacks.Instructions[Index].Target = static_cast<uint32_t>(CapacityCallbacks.Instructions.size());
			CapacityCallbacks.Instructions.push_back({ BlueprintOpcode::PushConstant,
				static_cast<uint32_t>(Index), 0, UUID(0x78, Index * 40 + 1) });
			CapacityCallbacks.Instructions.push_back({ BlueprintOpcode::WriteScalarProperty,
				static_cast<uint32_t>(Index), 0, UUID(0x78, Index * 40 + 2) });
			if (Index == 0)
				for (size_t Extra = 0; Extra < TimersPerActor; ++Extra)
					CapacityCallbacks.Instructions.push_back({ BlueprintOpcode::RequestTimerSelf,
						static_cast<uint32_t>(TimersPerActor + Extra), static_cast<uint32_t>(TimersPerActor),
						UUID(0x78, Extra + 10) });
			CapacityCallbacks.Instructions.push_back({ BlueprintOpcode::Return, 0, 0, UUID(0x79, Index + 1) });
		}
		BlueprintProgramSource CapacityCallbacksWithoutBatch = CapacityCallbacks;
		std::vector<size_t> RemovedTimerInstructions;
		for (size_t Index = 0; Index < CapacityCallbacksWithoutBatch.Instructions.size(); ++Index)
			if (CapacityCallbacksWithoutBatch.Instructions[Index].Opcode == BlueprintOpcode::RequestTimerSelf)
				RemovedTimerInstructions.push_back(Index);
		std::erase_if(CapacityCallbacksWithoutBatch.Instructions,
			[](const BlueprintInstruction& Instruction) { return Instruction.Opcode == BlueprintOpcode::RequestTimerSelf; });
		for (BlueprintInstruction& Instruction : CapacityCallbacksWithoutBatch.Instructions)
			if (Instruction.Opcode == BlueprintOpcode::JumpIfTimer)
				Instruction.Target -= static_cast<uint32_t>(std::count_if(RemovedTimerInstructions.begin(),
					RemovedTimerInstructions.end(), [&](size_t RemovedIndex) { return RemovedIndex < Instruction.Target; }));
		BlueprintProgramSource CapacityCallbacksOneForOne = CapacityCallbacksWithoutBatch;
		const auto FirstTimerBranch = std::find_if(CapacityCallbacksOneForOne.Instructions.begin(),
			CapacityCallbacksOneForOne.Instructions.end(), [](const BlueprintInstruction& Instruction)
			{
				return Instruction.Opcode == BlueprintOpcode::JumpIfTimer && Instruction.Operand == 0;
			});
		PF_CHECK(Tests, FirstTimerBranch != CapacityCallbacksOneForOne.Instructions.end());
		if (FirstTimerBranch == CapacityCallbacksOneForOne.Instructions.end()) return;
		const size_t RearmInstructionIndex = FirstTimerBranch->Target + 2;
		CapacityCallbacksOneForOne.Instructions.insert(CapacityCallbacksOneForOne.Instructions.begin() + RearmInstructionIndex,
			{ BlueprintOpcode::RequestTimerSelf, static_cast<uint32_t>(TimersPerActor),
				static_cast<uint32_t>(TimersPerActor), UUID(0x78, 900) });
		for (BlueprintInstruction& Instruction : CapacityCallbacksOneForOne.Instructions)
			if (Instruction.Opcode == BlueprintOpcode::JumpIfTimer && Instruction.Target >= RearmInstructionIndex)
				++Instruction.Target;
		const auto CapacityTimerProgram = Verify(std::move(CapacityCallbacks));
		const auto CapacityTimerProgramWithoutBatch = Verify(std::move(CapacityCallbacksWithoutBatch));
		const auto CapacityTimerProgramOneForOne = Verify(std::move(CapacityCallbacksOneForOne));
		PF_CHECK(Tests, CapacityCreateProgram && CapacityTimerProgram && CapacityTimerProgramWithoutBatch &&
			CapacityTimerProgramOneForOne);
		if (!CapacityCreateProgram || !CapacityTimerProgram || !CapacityTimerProgramWithoutBatch ||
			!CapacityTimerProgramOneForOne) return;
		Scene CapacityScene;
		std::vector<Entity> CapacityEntities;
		CapacityEntities.reserve(TimedActors);
		for (size_t ActorIndex = 0; ActorIndex < TimedActors; ++ActorIndex)
		{
			const UUID ActorID{ 0x7600000000004000ull, static_cast<uint64_t>(ActorIndex + 2) };
			auto Actor = CapacityScene.CreateEntityWithUUID(ActorID, "Timer capacity target");
			PF_CHECK(Tests, Actor.has_value());
			if (!Actor) return;
			CapacityEntities.push_back(*Actor);
		}
		std::vector<std::pair<UUID, float>> CapacityEffects;
		SceneRuntimeServices CapacityServices;
		CapacityServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (std::none_of(CapacityEntities.begin(), CapacityEntities.end(),
				[&](const Entity& Candidate) { return Candidate == Target; })) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ CapacityProgramAsset, 1, CapacityCreateProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ CapacityProgramAsset, 1,
					Target == CapacityEntities.front() ? CapacityTimerProgram : CapacityTimerProgramWithoutBatch };
			return std::nullopt;
		};
		CapacityServices.ApplyBlueprintPropertyWrites = [&](const Entity& Target,
			std::span<const BlueprintScalarPropertyWrite> Writes)
		{
			if (Writes.size() != 1) return false;
			CapacityEffects.emplace_back(Target.GetUUID(), Writes.front().Value);
			return true;
		};
		SceneRuntime CapacityRuntime(*ProjectResult, {}, CapacityServices);
		PF_CHECK(Tests, CapacityRuntime.Start(CapacityScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CapacityRuntime) == BlueprintMaximumScheduledTimers);
		SceneRuntimeTimerTestAccess::LimitNextAdvance(CapacityRuntime, 1);
		PF_CHECK(Tests, CapacityRuntime.Advance(CapacityScene, Timestep(0.02)).has_value());
		const size_t AfterExhaustedPass = SceneRuntimeTimerTestAccess::PendingTimers(CapacityRuntime);
		PF_CHECK(Tests, AfterExhaustedPass == BlueprintMaximumScheduledTimers - 1);
		PF_CHECK(Tests, AfterExhaustedPass <= BlueprintMaximumScheduledTimers);
		PF_CHECK(Tests, CapacityEffects.empty());
		const auto CapacityDiagnostics = CapacityRuntime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, std::any_of(CapacityDiagnostics.begin(), CapacityDiagnostics.end(),
			[](const BlueprintRuntimeDiagnostic& Diagnostic)
			{
				return Diagnostic.Code == BlueprintProgramErrorCode::HostRejectedDeferredCall &&
					Diagnostic.Event == BlueprintEventKind::OnTimer;
			}));
		PF_CHECK(Tests, CapacityRuntime.Advance(CapacityScene, Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CapacityRuntime) == 0);
		PF_CHECK(Tests, CapacityEffects.size() == (TimedActors - 1) * TimersPerActor);
		for (size_t ActorIndex = 1; ActorIndex < TimedActors; ++ActorIndex)
		{
			std::vector<float> Values;
			for (const auto& [TargetID, Value] : CapacityEffects)
				if (TargetID == CapacityEntities[ActorIndex].GetUUID()) Values.push_back(Value);
			PF_CHECK(Tests, Values.size() == TimersPerActor);
			for (size_t TimerIndex = 0; TimerIndex < Values.size(); ++TimerIndex)
				PF_CHECK(Tests, Values[TimerIndex] == static_cast<float>(TimerIndex));
		}
		if (CapacityEffects.size() == (TimedActors - 1) * TimersPerActor)
		{
			size_t ExpectedEffectIndex = 0;
			for (size_t ActorIndex = 1; ActorIndex < TimedActors; ++ActorIndex)
				for (size_t TimerIndex = 0; TimerIndex < TimersPerActor; ++TimerIndex)
				{
					PF_CHECK(Tests, CapacityEffects[ExpectedEffectIndex].first == CapacityEntities[ActorIndex].GetUUID());
					PF_CHECK(Tests, CapacityEffects[ExpectedEffectIndex].second == static_cast<float>(TimerIndex));
					++ExpectedEffectIndex;
				}
		}
		CapacityRuntime.Stop();
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CapacityRuntime) == 0);

		// At saturation, consuming one due occurrence frees exactly one slot. A single distinct
		// callback rearm can use it without exceeding the global limit.
		CapacityEffects.clear();
		CapacityServices.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (std::none_of(CapacityEntities.begin(), CapacityEntities.end(),
				[&](const Entity& Candidate) { return Candidate == Target; })) return std::nullopt;
			if (Event == BlueprintEventKind::OnCreate)
				return BlueprintProgramBinding{ CapacityProgramAsset, 1, CapacityCreateProgram };
			if (Event == BlueprintEventKind::OnTimer)
				return BlueprintProgramBinding{ CapacityProgramAsset, 1,
					Target == CapacityEntities.front() ? CapacityTimerProgramOneForOne : CapacityTimerProgramWithoutBatch };
			return std::nullopt;
		};
		SceneRuntime CapacityRearmRuntime(*ProjectResult, {}, CapacityServices);
		PF_CHECK(Tests, CapacityRearmRuntime.Start(CapacityScene).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CapacityRearmRuntime) == BlueprintMaximumScheduledTimers);
		SceneRuntimeTimerTestAccess::LimitNextAdvance(CapacityRearmRuntime, 1);
		PF_CHECK(Tests, CapacityRearmRuntime.Advance(CapacityScene, Timestep(0.02)).has_value());
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CapacityRearmRuntime) == BlueprintMaximumScheduledTimers);
		PF_CHECK(Tests, CapacityEffects.size() == 1 && CapacityEffects.front().first == CapacityEntities.front().GetUUID() &&
			CapacityEffects.front().second == 0.0f);
		const auto CapacityRearmDiagnostics = CapacityRearmRuntime.GetBlueprintDiagnostics();
		PF_CHECK(Tests, std::none_of(CapacityRearmDiagnostics.begin(), CapacityRearmDiagnostics.end(),
			[](const BlueprintRuntimeDiagnostic& Diagnostic)
			{
				return Diagnostic.Code == BlueprintProgramErrorCode::HostRejectedDeferredCall;
			}));
		CapacityRearmRuntime.Stop();
		PF_CHECK(Tests, SceneRuntimeTimerTestAccess::PendingTimers(CapacityRearmRuntime) == 0);
	}

	void TestBlueprintPendingCreateStopsAtRuntimeBoundary(TestRunner& Tests)
	{
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) /
			("PulseForge Blueprint Create Boundary " + Identifier->ToString());
		struct DirectoryCleanup final
		{
			std::filesystem::path Path;
			~DirectoryCleanup() { std::error_code Ignore; std::filesystem::remove_all(Path, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "CreateBoundary.pfproj", "Create Boundary");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;

		constexpr UUID FirstID{ 0x7600000000004000ull, 0x8000000000000001ull };
		constexpr UUID SecondID{ 0x7600000000004000ull, 0x8000000000000002ull };
		constexpr UUID LuaID{ 0x7600000000004000ull, 0x8000000000000003ull };
		constexpr AssetID FirstAsset{ 0x7610000000004000ull, 0x8000000000000001ull };
		constexpr AssetID SecondAsset{ 0x7610000000004000ull, 0x8000000000000002ull };
		constexpr AssetID Destination{ 0x7610000000004000ull, 0x8000000000000003ull };
		Scene TestScene;
		const auto First = TestScene.CreateEntityWithUUID(FirstID, "Boundary request source");
		const auto Second = TestScene.CreateEntityWithUUID(SecondID, "Deferred OnCreate");
		const auto LuaActor = TestScene.CreateEntityWithUUID(LuaID, "Unrelated Lua actor");
		PF_CHECK(Tests, First && Second && LuaActor);
		if (!First || !Second || !LuaActor) return;
		constexpr std::string_view LuaSource =
			"function OnUpdate() assert(entity:set_translation(1, 0, 0)) end\n";
		const auto ScriptBytes = std::as_bytes(std::span(LuaSource.data(), LuaSource.size()));
		const auto ScriptAsset = AssetOperations::CreateAssetFromBytes(ProjectResult->GetAssetRegistry(),
			ProjectResult->GetRootPath(), ScriptBytes, "Assets/BoundaryObserver.lua");
		PF_CHECK(Tests, ScriptAsset && LuaActor->SetScript(ScriptComponent{ ScriptAsset->ID }).has_value());
		if (!ScriptAsset) return;

		BlueprintProgramSource FirstSource;
		FirstSource.Constants = { 1.0f };
		FirstSource.ScalarPropertyIds = { "first_create" };
		FirstSource.SceneTransitionAssets = { Destination };
		FirstSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x76, 1) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x76, 2) },
			{ BlueprintOpcode::RequestSceneTransition, 0, 0, UUID(0x76, 3) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x76, 4) }
		};
		const auto VerifiedFirst = VerifyBlueprintProgram(std::move(FirstSource));
		PF_CHECK(Tests, VerifiedFirst.has_value());
		if (!VerifiedFirst) return;
		const auto FirstProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedFirst));
		BlueprintProgramSource SecondSource;
		SecondSource.Constants = { 2.0f };
		SecondSource.ScalarPropertyIds = { "second_create" };
		SecondSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x76, 5) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x76, 6) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x76, 7) }
		};
		const auto VerifiedSecond = VerifyBlueprintProgram(std::move(SecondSource));
		PF_CHECK(Tests, VerifiedSecond.has_value());
		if (!VerifiedSecond) return;
		const auto SecondProgram = std::make_shared<const VerifiedBlueprintProgram>(std::move(*VerifiedSecond));
		std::unordered_map<std::string, float> Writes;
		uint32_t FirstCreateResolutions = 0;
		uint32_t SecondCreateResolutions = 0;
		uint32_t QueuedTransitions = 0;
		uint32_t LuaUpdates = 0;
		SceneRuntimeServices Services;
		Services.GetBlueprintBindingAsset = [](const Entity& Target)
		{
			const auto Component = Target.GetBlueprint();
			return Component && Component->has_value() && (**Component).Enabled
				? (**Component).BlueprintAsset : AssetID{};
		};
		Services.ResolveBlueprintProgram = [&](const Entity& Target, BlueprintEventKind Event)
			-> std::optional<BlueprintProgramBinding>
		{
			if (Event != BlueprintEventKind::OnCreate) return std::nullopt;
			const auto Component = Target.GetBlueprint();
			if (!Component || !Component->has_value() || !(**Component).Enabled) return std::nullopt;
			if (Target.GetUUID() == FirstID)
			{
				++FirstCreateResolutions;
				return BlueprintProgramBinding{ FirstAsset, 1, FirstProgram };
			}
			if (Target.GetUUID() == SecondID)
			{
				++SecondCreateResolutions;
				return BlueprintProgramBinding{ SecondAsset, 1, SecondProgram };
			}
			return std::nullopt;
		};
		Services.ApplyBlueprintPropertyWrites = [&](const Entity&, std::span<const BlueprintScalarPropertyWrite> Values)
		{
			for (const BlueprintScalarPropertyWrite& Value : Values) Writes[Value.PropertyId] = Value.Value;
			return !Values.empty();
		};
		Services.QueueSceneTransition = [&](const AssetID& Asset)
		{
			if (Asset != Destination) return false;
			++QueuedTransitions;
			return true;
		};
		Services.ScriptObserver = { &LuaUpdates,
			[](void* Context, const ScriptRuntimeObservation& Observation) noexcept
			{
				if (Observation.Kind == ScriptRuntimeObservationKind::CallbackEntered &&
					Observation.Callback == ScriptRuntimeCallback::OnUpdate)
					++*static_cast<uint32_t*>(Context);
			} };
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(*ProjectResult, Description, Services);
		PF_CHECK(Tests, Runtime.Start(TestScene).has_value());
		PF_CHECK(Tests, First->SetBlueprint(BlueprintComponent{ FirstAsset, true }).has_value());
		PF_CHECK(Tests, Second->SetBlueprint(BlueprintComponent{ SecondAsset, true }).has_value());
		const auto OutgoingBoundaryFrame = Runtime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, OutgoingBoundaryFrame && Runtime.GetPendingBoundaryRequest().has_value());
		PF_CHECK(Tests, FirstCreateResolutions == 1 && SecondCreateResolutions == 0 && QueuedTransitions == 1);
		PF_CHECK(Tests, Writes.contains("first_create") && !Writes.contains("second_create") && LuaUpdates == 0);
		const auto Request = Runtime.GetPendingBoundaryRequest();
		if (!Request) return;
		PF_CHECK(Tests, Runtime.ResolveBoundaryRequest(*Request, SceneRuntimeBoundaryResolution::Rejected));
		const auto ResumedFrame = Runtime.Advance(TestScene, Timestep(1.0 / 60.0));
		PF_CHECK(Tests, ResumedFrame && !Runtime.GetPendingBoundaryRequest());
		PF_CHECK(Tests, FirstCreateResolutions == 1 && SecondCreateResolutions == 1 && QueuedTransitions == 1);
		PF_CHECK(Tests, Writes["first_create"] == 1.0f && Writes["second_create"] == 2.0f && LuaUpdates == 1);
		const auto LuaTransform = LuaActor->GetTransform();
		PF_CHECK(Tests, LuaTransform && LuaTransform->Translation.x == 1.0f);
		Runtime.Stop();
	}

	void TestManagedBlueprintGraphSourceReadContract(TestRunner& Tests)
	{
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) /
			("PulseForge Blueprint Graph Source Contract " + Identifier->ToString());
		struct DirectoryCleanup final
		{
			std::filesystem::path Path;
			~DirectoryCleanup() { std::error_code Ignore; std::filesystem::remove_all(Path, Ignore); }
		} Cleanup{ Root };
		auto ProjectResult = Project::Create(Root / "GraphSourceContract.pfproj", "Graph Source Contract");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;
		const AssetID Asset{ 0x7620000000004000ull, 0x8000000000000001ull };
		const std::filesystem::path ProgramRelativePath = std::filesystem::path("Assets") / "GraphSourceContract.pfblueprint";
		const std::filesystem::path ProgramPath = Root / ProgramRelativePath;
		const std::filesystem::path GraphPath = Root / GetBlueprintGraphSourceRelativePath(Asset);
		std::error_code DirectoryError;
		std::filesystem::create_directories(ProgramPath.parent_path(), DirectoryError);
		PF_CHECK(Tests, !DirectoryError);
		if (DirectoryError) return;
		const auto WriteBytes = [&](const std::filesystem::path& Path, std::span<const std::byte> Bytes)
		{
			std::error_code CreateError;
			std::filesystem::create_directories(Path.parent_path(), CreateError);
			if (CreateError) return false;
			std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
			if (!Output) return false;
			Output.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
			return static_cast<bool>(Output);
		};
		BlueprintProgramSource Source;
		Source.Instructions = { { BlueprintOpcode::Return, 0, 0, UUID(0x76, 20) } };
		const std::array Events{ BlueprintEventProgramSource{ BlueprintEventKind::OnUpdate, Source } };
		const auto LegacyProgram = SerializeBlueprintAsset(Events);
		PF_CHECK(Tests, LegacyProgram.has_value());
		if (!LegacyProgram) return;
		PF_CHECK(Tests, WriteBytes(ProgramPath, *LegacyProgram));
		auto LegacyWithoutGraph = ReadBlueprintSource(Root, ProgramRelativePath, Asset);
		PF_CHECK(Tests, LegacyWithoutGraph && LegacyWithoutGraph->Status == BlueprintSourceVerificationStatus::Verified &&
			LegacyWithoutGraph->Program && LegacyWithoutGraph->Program->GetSourceRevision() == 0 &&
			LegacyWithoutGraph->GraphSourceBytes.empty());

		constexpr std::string_view GraphText = "graph source bytes for verification";
		const auto GraphBytes = std::as_bytes(std::span(GraphText.data(), GraphText.size()));
		PF_CHECK(Tests, WriteBytes(GraphPath, GraphBytes));
		const uint64_t SourceRevision = ComputeBlueprintSourceRevision(GraphBytes);
		const auto TaggedProgram = SerializeBlueprintAsset(Events, SourceRevision);
		PF_CHECK(Tests, TaggedProgram.has_value());
		if (!TaggedProgram) return;
		PF_CHECK(Tests, WriteBytes(ProgramPath, *TaggedProgram));
		auto Tagged = ReadBlueprintSource(Root, ProgramRelativePath, Asset);
		PF_CHECK(Tests, Tagged && Tagged->Status == BlueprintSourceVerificationStatus::Verified &&
			Tagged->GraphSourceBytes == GraphText && Tagged->Program && Tagged->Program->GetSourceRevision() == SourceRevision);
		std::string CorruptText = "corrupt program payload";
		PF_CHECK(Tests, WriteBytes(ProgramPath, std::as_bytes(std::span(CorruptText.data(), CorruptText.size()))));
		auto Corrupt = ReadBlueprintSource(Root, ProgramRelativePath, Asset);
		PF_CHECK(Tests, Corrupt && Corrupt->Status == BlueprintSourceVerificationStatus::InvalidProgram &&
			Corrupt->GraphSourceBytes == GraphText && !Corrupt->Message.empty());
		PF_CHECK(Tests, std::filesystem::remove(ProgramPath));
		auto MissingProgram = ReadBlueprintSource(Root, ProgramRelativePath, Asset);
		PF_CHECK(Tests, MissingProgram && MissingProgram->Status == BlueprintSourceVerificationStatus::MissingProgram &&
			MissingProgram->GraphSourceBytes == GraphText);
		PF_CHECK(Tests, WriteBytes(ProgramPath, *TaggedProgram));
		PF_CHECK(Tests, std::filesystem::remove(GraphPath));
		auto MissingGraph = ReadBlueprintSource(Root, ProgramRelativePath, Asset);
		PF_CHECK(Tests, MissingGraph && MissingGraph->Status == BlueprintSourceVerificationStatus::MissingGraphSource &&
			MissingGraph->GraphSourcePath == GraphPath);
		PF_CHECK(Tests, WriteBytes(ProgramPath, *LegacyProgram));
		auto LegacyAfterRemoval = ReadBlueprintSource(Root, ProgramRelativePath, Asset);
		PF_CHECK(Tests, LegacyAfterRemoval && LegacyAfterRemoval->Status == BlueprintSourceVerificationStatus::Verified &&
			LegacyAfterRemoval->Program && LegacyAfterRemoval->GraphSourceBytes.empty());

		std::filesystem::remove_all(GraphPath.parent_path(), DirectoryError);
		PF_CHECK(Tests, !DirectoryError);
		std::filesystem::create_directories(GraphPath, DirectoryError);
		PF_CHECK(Tests, !DirectoryError);
		auto UnsafeGraph = ReadBlueprintGraphSource(Root, Asset);
		PF_CHECK(Tests, !UnsafeGraph && UnsafeGraph.error().find("regular file") != std::string::npos);
		std::filesystem::remove_all(GraphPath, DirectoryError);
		std::filesystem::create_directories(GraphPath.parent_path(), DirectoryError);
		PF_CHECK(Tests, !DirectoryError);
		std::string OversizedText(16, 'x');
		PF_CHECK(Tests, WriteBytes(GraphPath, std::as_bytes(std::span(OversizedText.data(), OversizedText.size()))));
		auto OversizedGraph = ReadBlueprintGraphSource(Root, Asset, 8);
		PF_CHECK(Tests, !OversizedGraph && OversizedGraph.error().find("supported size") != std::string::npos);
	}
}

void RunBlueprintSceneRuntimeTests(TestRunner& Tests)
{
	TestSceneRuntimeBlueprintEvents(Tests);
	TestSceneRuntimeBoundsGameplayActionFanout(Tests);
	TestBlueprintDispatchBudgetSkipsNonHandlers(Tests);
	TestSceneRuntimeBlueprintContactEvents(Tests);
	TestSceneRuntimeBlueprintDeferredStop(Tests);
	TestSceneRuntimeBlueprintPhysicsRaycastParity(Tests);
	TestBlueprintTimerOwnershipAndCapacity(Tests);
	TestBlueprintPendingCreateStopsAtRuntimeBoundary(Tests);
	TestManagedBlueprintGraphSourceReadContract(Tests);
}
