#include "TestSupport.h"

#include "Assets/AssetTypes.h"
#include "Assets/AssetOperations.h"
#include "Assets/Project.h"
#include "Assets/SceneAssetService.h"
#include "Assets/CookedAssetCatalog.h"
#include "Assets/CookedProductCodec.h"
#include "Audio/AudioEngine.h"
#include "Audio/AudioSession.h"
#include "Input/GameplayInputStore.h"
#include "Runtime/CookedContentProvider.h"
#include "Runtime/PlayerSession.h"
#include "Runtime/SceneRuntime.h"
#include "Scene/Components/AudioSourceComponent.h"
#include "Scene/Components/BlueprintComponent.h"
#include "Scene/Components/BoxColliderComponent.h"
#include "Scene/Components/MeshRendererComponent.h"
#include "Scene/Components/RigidbodyComponent.h"
#include "Scene/SceneSerializer.h"
#include "Scene/Components/ScriptComponent.h"
#include "Scene/Scene.h"
#include "Scripting/BlueprintAsset.h"
#include "Scripting/ScriptRuntime.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace PulseForge
{
	struct SceneRuntimeSkeletalTestAccess final
	{
		static void SetProductByteLimit(SceneRuntime& Runtime, size_t Limit)
		{
			Runtime.SetSkeletalProductByteLimitForTesting(Limit);
		}

		[[nodiscard]] static size_t ProductBytes(const SceneRuntime& Runtime)
		{
			return Runtime.GetSkeletalProductByteCountForTesting();
		}

		[[nodiscard]] static size_t ProductCount(const SceneRuntime& Runtime)
		{
			return Runtime.GetSkeletalProductCountForTesting();
		}

		[[nodiscard]] static size_t ProductLoads(const SceneRuntime& Runtime)
		{
			return Runtime.GetSkeletalProductLoadCountForTesting();
		}

		[[nodiscard]] static size_t InstanceCount(const SceneRuntime& Runtime)
		{
			return Runtime.GetSkeletalInstanceCountForTesting();
		}
	};
}

namespace
{
	PulseForge::UUID MakeSkeletalRuntimeTestEntityID(uint64_t Sequence)
	{
		return { 0x7a00000000004000ull, Sequence };
	}

	PulseForge::MeshRendererComponent MakeSkeletalRuntimeTestComponent(
		const PulseForge::AssetID& Asset,
		std::string_view ProductKey,
		std::string_view ClipKey)
	{
		PulseForge::MeshRendererComponent Component;
		Component.MeshAsset = Asset;
		Component.SkeletalProductKey = std::string(ProductKey);
		Component.AnimationClipKey = std::string(ClipKey);
		Component.AnimationLooping = true;
		return Component;
	}

	std::vector<std::byte> MakeCookedSilentWave()
	{
		// One mono PCM16 sample at 44.1 kHz is sufficient to exercise the production decoder.
		constexpr uint32_t DataSize = 2;
		std::vector<std::byte> Data(44 + DataSize);
		auto WriteFourCC = [&Data](size_t Offset, std::string_view Value)
		{
			for (size_t Index = 0; Index < Value.size(); ++Index)
				Data[Offset + Index] = static_cast<std::byte>(static_cast<unsigned char>(Value[Index]));
		};
		auto Write16 = [&Data](size_t Offset, uint16_t Value)
		{
			Data[Offset] = static_cast<std::byte>(Value & 0xff);
			Data[Offset + 1] = static_cast<std::byte>((Value >> 8) & 0xff);
		};
		auto Write32 = [&Data](size_t Offset, uint32_t Value)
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

	struct ScriptObservationBuffer
	{
		std::array<PulseForge::ScriptRuntimeObservation, 512> Events{};
		size_t Count = 0;
		bool Overflowed = false;
	};

	void StoreScriptObservation(void* Context, const PulseForge::ScriptRuntimeObservation& Observation) noexcept
	{
		auto& Buffer = *static_cast<ScriptObservationBuffer*>(Context);
		if (Buffer.Count == Buffer.Events.size())
		{
			Buffer.Overflowed = true;
			return;
		}
		Buffer.Events[Buffer.Count++] = Observation;
	}

	size_t CountScriptObservations(
		const ScriptObservationBuffer& Buffer,
		PulseForge::ScriptRuntimeObservationKind Kind,
		const PulseForge::AssetID& ScriptAsset,
		PulseForge::UUID Entity,
		std::optional<PulseForge::ScriptRuntimeCallback> Callback = std::nullopt)
	{
		size_t Result = 0;
		for (size_t Index = 0; Index < Buffer.Count; ++Index)
		{
			const auto& Event = Buffer.Events[Index];
			if (Event.Kind == Kind && Event.ScriptAsset == ScriptAsset && Event.Entity == Entity &&
				(!Callback || Event.Callback == *Callback))
			{
				++Result;
			}
		}
		return Result;
	}

	void TestSkeletalRuntimeInstanceReconciliation(
		TestRunner& Tests,
		const std::shared_ptr<const PulseForge::CookedContentProvider>& Provider,
		const PulseForge::AssetID& Asset,
		std::string_view ProductKey,
		std::string_view ClipKey)
	{
		using namespace PulseForge;
		constexpr size_t InstanceLimit = 256;
		const auto RunSwap = [&](bool AddedEntityVisitedFirst, bool RemoveWholeComponent)
		{
			Scene Source;
			const UUID AddedID = MakeSkeletalRuntimeTestEntityID(AddedEntityVisitedFirst ? 1 : 2000);
			const UUID RemovedID = MakeSkeletalRuntimeTestEntityID(AddedEntityVisitedFirst ? 1000 + InstanceLimit - 1 : 1000);
			std::vector<UUID> InstanceIDs;
			InstanceIDs.reserve(InstanceLimit);
			if (AddedEntityVisitedFirst)
			{
				auto AddedActor = Source.CreateEntityWithUUID(AddedID, "Skeletal replacement actor");
				PF_CHECK(Tests, AddedActor.has_value());
				if (!AddedActor) return;
			}
			for (size_t Index = 0; Index < InstanceLimit; ++Index)
			{
				const UUID ID = MakeSkeletalRuntimeTestEntityID(1000 + Index);
				auto Actor = Source.CreateEntityWithUUID(ID, "Skeletal capacity actor");
				PF_CHECK(Tests, Actor.has_value());
				if (!Actor) return;
				PF_CHECK(Tests, Actor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(Asset, ProductKey, ClipKey)).has_value());
				InstanceIDs.push_back(ID);
			}
			if (!AddedEntityVisitedFirst)
			{
				auto AddedActor = Source.CreateEntityWithUUID(AddedID, "Skeletal replacement actor");
				PF_CHECK(Tests, AddedActor.has_value());
				if (!AddedActor) return;
			}
			const std::vector<Entity> VisitOrder = Source.GetEntities();
			PF_CHECK(Tests, VisitOrder.size() == InstanceLimit + 1);
			if (AddedEntityVisitedFirst)
				PF_CHECK(Tests, !VisitOrder.empty() && VisitOrder.front().GetUUID() == AddedID &&
					VisitOrder.back().GetUUID() == RemovedID);
			else
				PF_CHECK(Tests, !VisitOrder.empty() && VisitOrder.front().GetUUID() == RemovedID &&
					VisitOrder.back().GetUUID() == AddedID);

			SceneRuntimeDesc Description;
			Description.Audio.OutputBackend = AudioOutputBackend::Null;
			SceneRuntime Runtime(Provider, Description);
			PF_CHECK(Tests, Runtime.Start(Source).has_value());
			const auto InitialAdvance = Runtime.Advance(Source, Timestep(0.1));
			PF_CHECK(Tests, InitialAdvance.has_value());
			PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::InstanceCount(Runtime) == InstanceLimit);
			PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductCount(Runtime) == 1);
			PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductLoads(Runtime) == 1);
			const UUID UnchangedID = InstanceIDs[InstanceLimit / 2];
			const auto UnchangedBefore = Source.FindEntity(UnchangedID);
			PF_CHECK(Tests, UnchangedBefore.has_value());
			const auto PlaybackBefore = UnchangedBefore ? Runtime.GetSkeletalAnimationPlayback(*UnchangedBefore) : std::nullopt;
			PF_CHECK(Tests, PlaybackBefore && PlaybackBefore->ProductKey == ProductKey && !PlaybackBefore->Paused);
			PF_CHECK(Tests, Source.GetRuntimeSkeletalPose(RemovedID).has_value());

			const auto CurrentAddedActor = Source.FindEntity(AddedID);
			auto RemovedActor = Source.FindEntity(RemovedID);
			PF_CHECK(Tests, CurrentAddedActor.has_value() && RemovedActor.has_value());
			if (!CurrentAddedActor || !RemovedActor) return;
			PF_CHECK(Tests, CurrentAddedActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(Asset, ProductKey, ClipKey)).has_value());
			if (RemoveWholeComponent)
				PF_CHECK(Tests, RemovedActor->RemoveMeshRenderer().has_value());
			else
			{
				auto Component = RemovedActor->GetMeshRenderer();
				PF_CHECK(Tests, Component.has_value() && Component->has_value());
				if (!Component || !*Component) return;
				(**Component).SkeletalProductKey.reset();
				(**Component).AnimationClipKey.reset();
				PF_CHECK(Tests, RemovedActor->SetMeshRenderer(**Component).has_value());
			}

			const auto SwappedAdvance = Runtime.Advance(Source, Timestep(0.1));
			if (!SwappedAdvance) std::cerr << "Full-capacity skeletal swap failed: " << SwappedAdvance.error().Message << '\n';
			PF_CHECK(Tests, SwappedAdvance.has_value());
			if (!SwappedAdvance)
			{
				Runtime.Stop();
				return;
			}
			PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::InstanceCount(Runtime) == InstanceLimit);
			PF_CHECK(Tests, !Source.GetRuntimeSkeletalPose(RemovedID).has_value());
			PF_CHECK(Tests, Source.GetRuntimeSkeletalPose(AddedID).has_value());
			const auto UnchangedAfter = Source.FindEntity(UnchangedID);
			const auto PlaybackAfter = UnchangedAfter ? Runtime.GetSkeletalAnimationPlayback(*UnchangedAfter) : std::nullopt;
			PF_CHECK(Tests, PlaybackAfter && PlaybackBefore && PlaybackAfter->CurrentClipKey == PlaybackBefore->CurrentClipKey &&
				PlaybackAfter->TimeSeconds > PlaybackBefore->TimeSeconds && PlaybackAfter->ProductKey == ProductKey);
			PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductCount(Runtime) == 1);
			PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductLoads(Runtime) == 1);
			Runtime.Stop();
		};

		// Both traversal orders keep demand at exactly 256. The first ordering adds before the old
		// binding is removed; the second removes first and exercises loss of the optional key.
		RunSwap(true, true);
		RunSwap(false, false);

		Scene OverflowScene;
		std::vector<UUID> OverflowIDs;
		OverflowIDs.reserve(InstanceLimit + 1);
		for (size_t Index = 0; Index < InstanceLimit; ++Index)
		{
			const UUID ID = MakeSkeletalRuntimeTestEntityID(4000 + Index);
			auto Actor = OverflowScene.CreateEntityWithUUID(ID, "Skeletal overflow actor");
			PF_CHECK(Tests, Actor.has_value());
			if (!Actor) return;
			PF_CHECK(Tests, Actor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(Asset, ProductKey, ClipKey)).has_value());
			OverflowIDs.push_back(ID);
		}
		SceneRuntimeDesc OverflowDescription;
		OverflowDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime OverflowRuntime(Provider, OverflowDescription);
		PF_CHECK(Tests, OverflowRuntime.Start(OverflowScene).has_value());
		const UUID ExcessID = MakeSkeletalRuntimeTestEntityID(5000);
		auto ExcessActor = OverflowScene.CreateEntityWithUUID(ExcessID, "Skeletal overflow actor");
		PF_CHECK(Tests, ExcessActor.has_value());
		if (!ExcessActor) return;
		PF_CHECK(Tests, ExcessActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(Asset, ProductKey, ClipKey)).has_value());
		OverflowIDs.push_back(ExcessID);
		const auto Overflow = OverflowRuntime.Advance(OverflowScene, Timestep(0.01));
		if (Overflow) std::cerr << "Skeletal 257-instance fixture unexpectedly advanced successfully\n";
		PF_CHECK(Tests, !Overflow && Overflow.error().Message.find("256-instance") != std::string::npos);
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::InstanceCount(OverflowRuntime) == InstanceLimit);
		PF_CHECK(Tests, !OverflowScene.GetRuntimeSkeletalPose(OverflowIDs.back()).has_value());
		PF_CHECK(Tests, OverflowScene.GetRuntimeSkeletalPose(OverflowIDs.front()).has_value());
		const auto CurrentExcessActor = OverflowScene.FindEntity(OverflowIDs.back());
		PF_CHECK(Tests, CurrentExcessActor.has_value());
		if (!CurrentExcessActor) return;
		PF_CHECK(Tests, CurrentExcessActor->RemoveMeshRenderer().has_value());
		const auto Recovered = OverflowRuntime.Advance(OverflowScene, Timestep(0.01));
		if (!Recovered) std::cerr << "Skeletal 256-instance recovery failed: " << Recovered.error().Message << '\n';
		PF_CHECK(Tests, Recovered.has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::InstanceCount(OverflowRuntime) == InstanceLimit);
		PF_CHECK(Tests, !OverflowScene.GetRuntimeSkeletalPose(OverflowIDs.back()).has_value());
		OverflowRuntime.Stop();
	}

	void TestSkeletalRuntimeProductReconciliation(
		TestRunner& Tests,
		const std::shared_ptr<const PulseForge::CookedContentProvider>& Provider,
		const PulseForge::AssetID& AssetA,
		const PulseForge::AssetID& AssetB,
		std::string_view ProductKeyA,
		std::string_view ProductKeyB,
		std::string_view ClipKey)
	{
		using namespace PulseForge;
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		const UUID ReplacingID = MakeSkeletalRuntimeTestEntityID(5000);
		Scene ReplacingScene;
		auto ReplacingActor = ReplacingScene.CreateEntityWithUUID(ReplacingID, "Skeletal product replacement actor");
		PF_CHECK(Tests, ReplacingActor.has_value());
		if (!ReplacingActor) return;
		PF_CHECK(Tests, ReplacingActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyA, ClipKey)).has_value());
		SceneRuntime ReplacingRuntime(Provider, Description);
		PF_CHECK(Tests, ReplacingRuntime.Start(ReplacingScene).has_value());
		PF_CHECK(Tests, ReplacingRuntime.Advance(ReplacingScene, Timestep(0.1)).has_value());
		const size_t ProductABytes = SceneRuntimeSkeletalTestAccess::ProductBytes(ReplacingRuntime);
		PF_CHECK(Tests, ProductABytes > 0 && ProductABytes < std::numeric_limits<size_t>::max() / 2);
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductCount(ReplacingRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::ProductLoads(ReplacingRuntime) == 1);
		if (ProductABytes == 0 || ProductABytes >= std::numeric_limits<size_t>::max() / 2) return;
		const size_t ReplacementBudget = ProductABytes * 2 - 1;
		PF_CHECK(Tests, ProductABytes < ReplacementBudget);
		SceneRuntimeSkeletalTestAccess::SetProductByteLimit(ReplacingRuntime, ReplacementBudget);

		// B is a distinct key over the same encoded mesh, so the production capacity estimator gives
		// it the same measured size. Prove B fits alone before testing A-to-B replacement.
		Scene SingleBScene;
		const UUID SingleBID = MakeSkeletalRuntimeTestEntityID(5100);
		auto SingleBActor = SingleBScene.CreateEntityWithUUID(SingleBID, "Single B product actor");
		PF_CHECK(Tests, SingleBActor.has_value());
		if (!SingleBActor) return;
		PF_CHECK(Tests, SingleBActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyB, ClipKey)).has_value());
		SceneRuntime SingleBRuntime(Provider, Description);
		SceneRuntimeSkeletalTestAccess::SetProductByteLimit(SingleBRuntime, ProductABytes);
		PF_CHECK(Tests, SingleBRuntime.Start(SingleBScene).has_value());
		const auto SingleBAdvance = SingleBRuntime.Advance(SingleBScene, Timestep(0.1));
		if (!SingleBAdvance) std::cerr << "Single skeletal product B did not fit its measured byte budget: " <<
			SingleBAdvance.error().Message << '\n';
		PF_CHECK(Tests, SingleBAdvance.has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(SingleBRuntime) == ProductABytes &&
			SceneRuntimeSkeletalTestAccess::ProductCount(SingleBRuntime) == 1);
		SingleBRuntime.Stop();

		auto CurrentReplacingActor = ReplacingScene.FindEntity(ReplacingID);
		PF_CHECK(Tests, CurrentReplacingActor.has_value());
		if (!CurrentReplacingActor) return;
		PF_CHECK(Tests, CurrentReplacingActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyB, ClipKey)).has_value());
		const auto ReplacedProductAdvance = ReplacingRuntime.Advance(ReplacingScene, Timestep(0.1));
		if (!ReplacedProductAdvance) std::cerr << "Last-owner skeletal product replacement failed: " <<
			ReplacedProductAdvance.error().Message << '\n';
		PF_CHECK(Tests, ReplacedProductAdvance.has_value());
		if (!ReplacedProductAdvance)
		{
			ReplacingRuntime.Stop();
			return;
		}
		const auto ReplacedPlayback = ReplacingRuntime.GetSkeletalAnimationPlayback(*CurrentReplacingActor);
		PF_CHECK(Tests, ReplacedPlayback && ReplacedPlayback->ProductKey == ProductKeyB);
		PF_CHECK(Tests, ReplacingScene.GetRuntimeSkeletalPose(ReplacingID).has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(ReplacingRuntime) == ProductABytes &&
			SceneRuntimeSkeletalTestAccess::ProductCount(ReplacingRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::ProductLoads(ReplacingRuntime) == 2);
		PF_CHECK(Tests, ReplacingRuntime.Advance(ReplacingScene, Timestep(0.1)).has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(ReplacingRuntime) == ProductABytes &&
			SceneRuntimeSkeletalTestAccess::ProductLoads(ReplacingRuntime) == 2);

		// Changing only the mesh asset must reconcile the prior source binding too.
		CurrentReplacingActor = ReplacingScene.FindEntity(ReplacingID);
		PF_CHECK(Tests, CurrentReplacingActor.has_value());
		if (!CurrentReplacingActor) return;
		PF_CHECK(Tests, CurrentReplacingActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetB, ProductKeyA, ClipKey)).has_value());
		const auto ReplacedAssetAdvance = ReplacingRuntime.Advance(ReplacingScene, Timestep(0.1));
		if (!ReplacedAssetAdvance) std::cerr << "Last-owner skeletal asset replacement failed: " <<
			ReplacedAssetAdvance.error().Message << '\n';
		PF_CHECK(Tests, ReplacedAssetAdvance.has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(ReplacingRuntime) == ProductABytes &&
			SceneRuntimeSkeletalTestAccess::ProductCount(ReplacingRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::ProductLoads(ReplacingRuntime) == 3);
		ReplacingRuntime.Stop();

		// A different live entity can release the final A owner before a new entity admits B in the
		// same scene traversal. The old implementation left A cache-only until the pass ended.
		Scene TransferScene;
		const UUID TransferReleasingID = MakeSkeletalRuntimeTestEntityID(5180);
		const UUID TransferAcquiringID = MakeSkeletalRuntimeTestEntityID(5181);
		auto TransferReleasingActor = TransferScene.CreateEntityWithUUID(TransferReleasingID, "Releasing product A actor");
		auto TransferAcquiringActor = TransferScene.CreateEntityWithUUID(TransferAcquiringID, "Acquiring product B actor");
		PF_CHECK(Tests, TransferReleasingActor.has_value() && TransferAcquiringActor.has_value());
		if (!TransferReleasingActor || !TransferAcquiringActor) return;
		PF_CHECK(Tests, TransferReleasingActor->SetMeshRenderer(
			MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyA, ClipKey)).has_value());
		SceneRuntime TransferRuntime(Provider, Description);
		PF_CHECK(Tests, TransferRuntime.Start(TransferScene).has_value());
		PF_CHECK(Tests, TransferRuntime.Advance(TransferScene, Timestep(0.1)).has_value());
		const size_t TransferProductBytes = SceneRuntimeSkeletalTestAccess::ProductBytes(TransferRuntime);
		SceneRuntimeSkeletalTestAccess::SetProductByteLimit(TransferRuntime, TransferProductBytes);
		PF_CHECK(Tests, TransferReleasingActor->RemoveMeshRenderer().has_value());
		PF_CHECK(Tests, TransferAcquiringActor->SetMeshRenderer(
			MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyB, ClipKey)).has_value());
		const auto TransferAdvance = TransferRuntime.Advance(TransferScene, Timestep(0.1));
		if (!TransferAdvance) std::cerr << "Cross-entity skeletal product handoff failed: " <<
			TransferAdvance.error().Message << '\n';
		PF_CHECK(Tests, TransferAdvance.has_value());
		PF_CHECK(Tests, !TransferScene.GetRuntimeSkeletalPose(TransferReleasingID).has_value() &&
			TransferScene.GetRuntimeSkeletalPose(TransferAcquiringID).has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(TransferRuntime) == TransferProductBytes &&
			SceneRuntimeSkeletalTestAccess::ProductCount(TransferRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::ProductLoads(TransferRuntime) == 2);
		TransferRuntime.Stop();

		// A surviving actor retains A's ownership. B is individually valid, but A plus B exceeds
		// the configured test budget; after A's final binding is removed, B must fit on retry.
		Scene SharedScene;
		const UUID OwnerAID = MakeSkeletalRuntimeTestEntityID(5200);
		const UUID SwitchingID = MakeSkeletalRuntimeTestEntityID(5201);
		auto OwnerA = SharedScene.CreateEntityWithUUID(OwnerAID, "Surviving product A owner");
		auto SwitchingActor = SharedScene.CreateEntityWithUUID(SwitchingID, "Switching product actor");
		PF_CHECK(Tests, OwnerA.has_value() && SwitchingActor.has_value());
		if (!OwnerA || !SwitchingActor) return;
		PF_CHECK(Tests, OwnerA->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyA, ClipKey)).has_value());
		PF_CHECK(Tests, SwitchingActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyA, ClipKey)).has_value());
		SceneRuntime SharedRuntime(Provider, Description);
		PF_CHECK(Tests, SharedRuntime.Start(SharedScene).has_value());
		PF_CHECK(Tests, SharedRuntime.Advance(SharedScene, Timestep(0.1)).has_value());
		const size_t SharedABytes = SceneRuntimeSkeletalTestAccess::ProductBytes(SharedRuntime);
		const auto OwnerPlaybackBeforeOverflow = SharedRuntime.GetSkeletalAnimationPlayback(*OwnerA);
		PF_CHECK(Tests, OwnerPlaybackBeforeOverflow && OwnerPlaybackBeforeOverflow->ProductKey == ProductKeyA);
		PF_CHECK(Tests, SharedABytes == ProductABytes && SceneRuntimeSkeletalTestAccess::ProductLoads(SharedRuntime) == 1);
		SceneRuntimeSkeletalTestAccess::SetProductByteLimit(SharedRuntime, SharedABytes * 2 - 1);
		auto CurrentSwitchingActor = SharedScene.FindEntity(SwitchingID);
		PF_CHECK(Tests, CurrentSwitchingActor.has_value());
		if (!CurrentSwitchingActor) return;
		PF_CHECK(Tests, CurrentSwitchingActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyB, ClipKey)).has_value());
		const auto GenuineOverflow = SharedRuntime.Advance(SharedScene, Timestep(0.1));
		if (GenuineOverflow) std::cerr << "A plus B unexpectedly fit the constrained skeletal product budget\n";
		PF_CHECK(Tests, !GenuineOverflow && GenuineOverflow.error().Message.find("retention budget") != std::string::npos);
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(SharedRuntime) == SharedABytes &&
			SceneRuntimeSkeletalTestAccess::ProductCount(SharedRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::InstanceCount(SharedRuntime) == 1);
		PF_CHECK(Tests, SharedScene.GetRuntimeSkeletalPose(OwnerAID).has_value());
		PF_CHECK(Tests, !SharedScene.GetRuntimeSkeletalPose(SwitchingID).has_value());
		const auto OwnerPlaybackAfterOverflow = SharedRuntime.GetSkeletalAnimationPlayback(*OwnerA);
		PF_CHECK(Tests, OwnerPlaybackBeforeOverflow && OwnerPlaybackAfterOverflow &&
			OwnerPlaybackAfterOverflow->ProductKey == ProductKeyA &&
			OwnerPlaybackAfterOverflow->TimeSeconds > OwnerPlaybackBeforeOverflow->TimeSeconds);
		PF_CHECK(Tests, !SharedRuntime.GetSkeletalAnimationPlayback(*CurrentSwitchingActor).has_value());
		PF_CHECK(Tests, OwnerA->RemoveMeshRenderer().has_value());
		const auto ReleasedAAdvance = SharedRuntime.Advance(SharedScene, Timestep(0.1));
		if (!ReleasedAAdvance) std::cerr << "Product B was not admitted after the final A owner retired: " <<
			ReleasedAAdvance.error().Message << '\n';
		PF_CHECK(Tests, ReleasedAAdvance.has_value());
		if (!ReleasedAAdvance)
		{
			SharedRuntime.Stop();
			return;
		}
		PF_CHECK(Tests, !SharedScene.GetRuntimeSkeletalPose(OwnerAID).has_value());
		PF_CHECK(Tests, SharedScene.GetRuntimeSkeletalPose(SwitchingID).has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(SharedRuntime) == SharedABytes &&
			SceneRuntimeSkeletalTestAccess::ProductCount(SharedRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::InstanceCount(SharedRuntime) == 1);
		PF_CHECK(Tests, SharedRuntime.Advance(SharedScene, Timestep(0.1)).has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductBytes(SharedRuntime) == SharedABytes &&
			SceneRuntimeSkeletalTestAccess::ProductLoads(SharedRuntime) == 3);
		SharedRuntime.Stop();

		// A new same-key user in this update prevents pruning a cache-only product during the
		// ownership handoff, so it reuses the existing decoded product and byte charge.
		Scene ReuseScene;
		const UUID ReleasingID = MakeSkeletalRuntimeTestEntityID(5300);
		const UUID AcquiringID = MakeSkeletalRuntimeTestEntityID(5301);
		auto ReleasingActor = ReuseScene.CreateEntityWithUUID(ReleasingID, "Releasing skeletal owner");
		auto AcquiringActor = ReuseScene.CreateEntityWithUUID(AcquiringID, "New skeletal cache user");
		PF_CHECK(Tests, ReleasingActor.has_value() && AcquiringActor.has_value());
		if (!ReleasingActor || !AcquiringActor) return;
		PF_CHECK(Tests, ReleasingActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyA, ClipKey)).has_value());
		SceneRuntime ReuseRuntime(Provider, Description);
		PF_CHECK(Tests, ReuseRuntime.Start(ReuseScene).has_value());
		PF_CHECK(Tests, ReuseRuntime.Advance(ReuseScene, Timestep(0.1)).has_value());
		const size_t ReuseBytes = SceneRuntimeSkeletalTestAccess::ProductBytes(ReuseRuntime);
		PF_CHECK(Tests, ReleasingActor->RemoveMeshRenderer().has_value());
		PF_CHECK(Tests, AcquiringActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKeyA, ClipKey)).has_value());
		PF_CHECK(Tests, ReuseRuntime.Advance(ReuseScene, Timestep(0.1)).has_value());
		PF_CHECK(Tests, SceneRuntimeSkeletalTestAccess::ProductLoads(ReuseRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::ProductCount(ReuseRuntime) == 1 &&
			SceneRuntimeSkeletalTestAccess::ProductBytes(ReuseRuntime) == ReuseBytes);
		PF_CHECK(Tests, !ReuseScene.GetRuntimeSkeletalPose(ReleasingID).has_value() &&
			ReuseScene.GetRuntimeSkeletalPose(AcquiringID).has_value());
		ReuseRuntime.Stop();
	}

	void TestSkeletalRuntimeInvalidationRetiresEvents(
		TestRunner& Tests,
		const std::shared_ptr<const PulseForge::CookedContentProvider>& Provider,
		const PulseForge::AssetID& AssetA,
		const PulseForge::AssetID& AssetB,
		std::string_view ProductKey,
		std::string_view ClipKey)
	{
		using namespace PulseForge;
		Scene Source;
		std::array<Entity, 4> Actors;
		for (size_t Index = 0; Index < Actors.size(); ++Index)
		{
			auto Created = Source.CreateEntityWithUUID(MakeSkeletalRuntimeTestEntityID(6000 + Index), "Skeletal event actor");
			PF_CHECK(Tests, Created.has_value());
			if (!Created) return;
			PF_CHECK(Tests, Created->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKey, ClipKey)).has_value());
			Actors[Index] = *Created;
		}
		SceneRuntimeDesc Description;
		Description.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntime Runtime(Provider, Description);
		PF_CHECK(Tests, Runtime.Start(Source).has_value());
		PF_CHECK(Tests, Runtime.Advance(Source, Timestep(0.91)).has_value());
		PF_CHECK(Tests, Actors[0].RemoveMeshRenderer().has_value());
		auto KeylessComponent = Actors[1].GetMeshRenderer();
		PF_CHECK(Tests, KeylessComponent.has_value() && KeylessComponent->has_value());
		if (!KeylessComponent || !*KeylessComponent) return;
		(**KeylessComponent).SkeletalProductKey.reset();
		(**KeylessComponent).AnimationClipKey.reset();
		PF_CHECK(Tests, Actors[1].SetMeshRenderer(**KeylessComponent).has_value());
		PF_CHECK(Tests, Actors[2].SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetB, ProductKey, ClipKey)).has_value());
		PF_CHECK(Tests, Runtime.Advance(Source, Timestep(0.01)).has_value());
		PF_CHECK(Tests, !Source.GetRuntimeSkeletalPose(Actors[0].GetUUID()).has_value() &&
			!Source.GetRuntimeSkeletalPose(Actors[1].GetUUID()).has_value());
		PF_CHECK(Tests, Source.GetRuntimeSkeletalPose(Actors[2].GetUUID()).has_value() &&
			Source.GetRuntimeSkeletalPose(Actors[3].GetUUID()).has_value());
		const std::vector<SkeletalAnimationEvent> Events = Runtime.TakeSkeletalAnimationEvents();
		PF_CHECK(Tests, Events.size() == 1 && Events.front().Target == Actors[3] &&
			Events.front().SourceAsset == AssetA && Events.front().ProductKey == ProductKey && Events.front().Name == "FirstClipEnd");
		Runtime.Stop();

		// Reusing a UUID with a new entity incarnation retires the old binding's queued event and pose.
		Scene RecreatedScene;
		const UUID RecreatedID = MakeSkeletalRuntimeTestEntityID(6100);
		auto OldActor = RecreatedScene.CreateEntityWithUUID(RecreatedID, "Old skeletal incarnation");
		PF_CHECK(Tests, OldActor.has_value());
		if (!OldActor) return;
		PF_CHECK(Tests, OldActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetA, ProductKey, ClipKey)).has_value());
		SceneRuntime RecreatedRuntime(Provider, Description);
		PF_CHECK(Tests, RecreatedRuntime.Start(RecreatedScene).has_value());
		PF_CHECK(Tests, RecreatedRuntime.Advance(RecreatedScene, Timestep(0.91)).has_value());
		PF_CHECK(Tests, RecreatedScene.GetRuntimeSkeletalPose(RecreatedID).has_value());
		PF_CHECK(Tests, RecreatedScene.DestroyEntity(*OldActor).has_value());
		auto NewActor = RecreatedScene.CreateEntityWithUUID(RecreatedID, "New skeletal incarnation");
		PF_CHECK(Tests, NewActor.has_value());
		if (!NewActor) return;
		PF_CHECK(Tests, NewActor->SetMeshRenderer(MakeSkeletalRuntimeTestComponent(AssetB, ProductKey, ClipKey)).has_value());
		PF_CHECK(Tests, RecreatedRuntime.Advance(RecreatedScene, Timestep(0.01)).has_value());
		PF_CHECK(Tests, RecreatedScene.GetRuntimeSkeletalPose(RecreatedID).has_value());
		PF_CHECK(Tests, RecreatedRuntime.TakeSkeletalAnimationEvents().empty());
		RecreatedRuntime.Stop();
	}

	std::string ReadFile(const std::filesystem::path& Path)
	{
		std::ifstream Input(Path, std::ios::binary);
		return { std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>() };
	}

	void TestPlayerSessionLifecycleAndTransitions(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;

		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) / ("PulseForge Player Session " + Identifier->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct DirectoryCleanup
		{
			std::filesystem::path Path;
			~DirectoryCleanup()
			{
				std::error_code CleanupError;
				std::filesystem::remove_all(Path, CleanupError);
			}
		} Cleanup{ Root };

		const auto ProjectFile = Root / "Player Project.pfproj";
		auto CreatedProjectResult = Project::Create(ProjectFile, "Player Project");
		PF_CHECK(Tests, CreatedProjectResult.has_value());
		if (!CreatedProjectResult) return;
		std::optional<Project> CreatedProject(std::move(*CreatedProjectResult));
		std::filesystem::create_directories(Root / "Assets" / "Scripts", Error);
		PF_CHECK(Tests, !Error);
		const std::string TimeScaleScript = "function OnUpdate(dt) assert(entity:set_translation(dt, 0, 0)) end\n"
			"function OnDestroy()\n"
			"  local marker, message = scene.create_entity('original session teardown marker')\n"
			"  assert(marker, message)\n"
			"end\n";
		const auto ScriptAsset = AssetOperations::CreateAssetFromBytes(CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			std::as_bytes(std::span(TimeScaleScript.data(), TimeScaleScript.size())), "Assets/Scripts/time_scale.lua");
		PF_CHECK(Tests, ScriptAsset.has_value());
		if (!ScriptAsset) return;
		const AssetID MissingTransitionAsset{ 0x7600000000000000ull, 0xdeadbeefull };
		const std::string MissingTransitionText = MissingTransitionAsset.ToString();
		const std::string TeardownScript = "function OnCreate()\n"
			"  local marker, message = scene.create_entity('rejected candidate initialization marker')\n"
			"  assert(marker, message)\n"
			"end\n"
			"function OnDestroy()\n"
			"  local marker, message = scene.create_entity('rejected candidate teardown marker')\n"
			"  assert(marker, message)\n"
			"end\n";
		const auto TeardownScriptAsset = AssetOperations::CreateAssetFromBytes(CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			std::as_bytes(std::span(TeardownScript.data(), TeardownScript.size())), "Assets/Scripts/teardown.lua");
		PF_CHECK(Tests, TeardownScriptAsset.has_value());
		if (!TeardownScriptAsset) return;
		const std::string RetryScript = "function OnCreate()\n"
			"  local marker, message = scene.create_entity('retry candidate initialization marker')\n"
			"  assert(marker, message)\n"
			"end\n"
			"function OnDestroy()\n"
			"  local marker, message = scene.create_entity('retry candidate teardown marker')\n"
			"  assert(marker, message)\n"
			"end\n";
		const auto RetryScriptAsset = AssetOperations::CreateAssetFromBytes(CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			std::as_bytes(std::span(RetryScript.data(), RetryScript.size())), "Assets/Scripts/retry_teardown.lua");
		PF_CHECK(Tests, RetryScriptAsset.has_value());
		if (!RetryScriptAsset) return;
		const std::string CandidateRequestScript = "function OnCreate()\n"
			"  local queued, message = scene.request_transition('" + MissingTransitionText + "')\n"
			"  assert(queued, message)\n"
			"end\n";
		const auto CandidateRequestScriptAsset = AssetOperations::CreateAssetFromBytes(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			std::as_bytes(std::span(CandidateRequestScript.data(), CandidateRequestScript.size())),
			"Assets/Scripts/candidate_request.lua");
		PF_CHECK(Tests, CandidateRequestScriptAsset.has_value());
		if (!CandidateRequestScriptAsset) return;
		const std::string TeardownRequestScript = "function OnDestroy()\n"
			"  local queued, message = scene.request_stop()\n"
			"  assert(queued, message)\n"
			"end\n";
		const auto TeardownRequestScriptAsset = AssetOperations::CreateAssetFromBytes(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			std::as_bytes(std::span(TeardownRequestScript.data(), TeardownRequestScript.size())),
			"Assets/Scripts/teardown_request.lua");
		PF_CHECK(Tests, TeardownRequestScriptAsset.has_value());
		if (!TeardownRequestScriptAsset) return;

		Scene StartupScene;
		auto StartupEntity = StartupScene.CreateEntity("Startup Entity");
		PF_CHECK(Tests, StartupEntity.has_value());
		if (!StartupEntity) return;
		PF_CHECK(Tests, StartupEntity->SetScript(ScriptComponent{ ScriptAsset->ID }).has_value());
		auto StartupAsset = SceneAssetService::Create(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(), "Assets/Startup.scene", StartupScene);
		PF_CHECK(Tests, StartupAsset.has_value());
		if (!StartupAsset) return;
		PF_CHECK(Tests, CreatedProject->SetStartScene(StartupAsset->ID).has_value());

		Scene SecondScene;
		auto SecondEntity = SecondScene.CreateEntity("Second Entity");
		PF_CHECK(Tests, SecondEntity.has_value());
		if (!SecondEntity) return;
		PF_CHECK(Tests, SecondEntity->SetScript(ScriptComponent{ TeardownScriptAsset->ID }).has_value());
		auto SecondAsset = SceneAssetService::Create(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(), "Assets/Second.scene", SecondScene);
		PF_CHECK(Tests, SecondAsset.has_value());
		if (!SecondAsset) return;
		Scene RetryScene;
		auto RetryEntity = RetryScene.CreateEntity("Retry Entity");
		PF_CHECK(Tests, RetryEntity.has_value());
		if (!RetryEntity) return;
		PF_CHECK(Tests, RetryEntity->SetScript(ScriptComponent{ RetryScriptAsset->ID }).has_value());
		auto CandidateRequestEntity = RetryScene.CreateEntity("Candidate request isolation probe");
		PF_CHECK(Tests, CandidateRequestEntity.has_value());
		if (!CandidateRequestEntity) return;
		PF_CHECK(Tests, CandidateRequestEntity->SetScript(ScriptComponent{ CandidateRequestScriptAsset->ID }).has_value());
		auto RetryAsset = SceneAssetService::Create(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(), "Assets/Retry.scene", RetryScene);
		PF_CHECK(Tests, RetryAsset.has_value());
		if (!RetryAsset) return;
		Scene InvalidPhysicsTransitionScene;
		const auto InvalidPhysicsEntity = InvalidPhysicsTransitionScene.CreateEntity("Invalid destination body");
		PF_CHECK(Tests, InvalidPhysicsEntity.has_value());
		if (!InvalidPhysicsEntity) return;
		PF_CHECK(Tests, InvalidPhysicsEntity->SetRigidbody(RigidbodyComponent{}).has_value());
		auto InvalidPhysicsTransitionAsset = SceneAssetService::Create(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			"Assets/InvalidPhysicsTransition.scene", InvalidPhysicsTransitionScene);
		PF_CHECK(Tests, InvalidPhysicsTransitionAsset.has_value());
		if (!InvalidPhysicsTransitionAsset) return;
		const std::string InvalidPhysicsTransitionText = InvalidPhysicsTransitionAsset->ID.ToString();
		const std::string DeferredTransitionScript = "local updates = 0\n"
			"function OnUpdate()\n"
			"  updates = updates + 1\n"
			"  assert(entity:set_translation(updates, 10, 0))\n"
			"  if updates == 1 then\n"
			"    local queued, message = scene.request_transition('" + MissingTransitionText + "')\n"
			"    assert(queued, message)\n"
			"  elseif updates == 2 then\n"
			"    local queued, message = scene.request_transition('" + InvalidPhysicsTransitionText + "')\n"
			"    assert(queued, message)\n"
			"  end\n"
			"end\n";
		const auto DeferredTransitionScriptAsset = AssetOperations::CreateAssetFromBytes(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			std::as_bytes(std::span(DeferredTransitionScript.data(), DeferredTransitionScript.size())),
			"Assets/Scripts/deferred_transition.lua");
		PF_CHECK(Tests, DeferredTransitionScriptAsset.has_value());
		if (!DeferredTransitionScriptAsset) return;
		Scene DeferredTransitionScene;
		auto DeferredTransitionEntity = DeferredTransitionScene.CreateEntity("Deferred transition source");
		PF_CHECK(Tests, DeferredTransitionEntity.has_value());
		if (!DeferredTransitionEntity) return;
		PF_CHECK(Tests, DeferredTransitionEntity->SetScript(ScriptComponent{ DeferredTransitionScriptAsset->ID }).has_value());
		auto TeardownRequestEntity = DeferredTransitionScene.CreateEntity("Old teardown request isolation probe");
		PF_CHECK(Tests, TeardownRequestEntity.has_value());
		if (!TeardownRequestEntity) return;
		PF_CHECK(Tests, TeardownRequestEntity->SetScript(ScriptComponent{ TeardownRequestScriptAsset->ID }).has_value());
		auto DeferredPhysicsEntity = DeferredTransitionScene.CreateEntity("Deferred transition physics witness");
		PF_CHECK(Tests, DeferredPhysicsEntity.has_value());
		if (!DeferredPhysicsEntity) return;
		TransformComponent DeferredPhysicsTransform;
		DeferredPhysicsTransform.Translation.y = 10.0f;
		PF_CHECK(Tests, DeferredPhysicsEntity->SetTransform(DeferredPhysicsTransform).has_value());
		PF_CHECK(Tests, DeferredPhysicsEntity->SetRigidbody(
			{ RigidbodyMotionType::Dynamic, 1.0f, 0.5f, 0.0f, false }).has_value());
		PF_CHECK(Tests, DeferredPhysicsEntity->SetBoxCollider(BoxColliderComponent{}).has_value());
		auto DeferredTransitionAsset = SceneAssetService::Create(
			CreatedProject->GetAssetRegistry(), CreatedProject->GetRootPath(),
			"Assets/DeferredTransition.scene", DeferredTransitionScene);
		PF_CHECK(Tests, DeferredTransitionAsset.has_value());
		if (!DeferredTransitionAsset) return;
		const auto StartupBytes = ReadFile(Root / "Assets/Startup.scene");
		const auto SecondBytes = ReadFile(Root / "Assets/Second.scene");
		const auto RetryBytes = ReadFile(Root / "Assets/Retry.scene");
		CreatedProject.reset();

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		RuntimeDescription.Physics.Gravity = glm::vec3(0.0f, -9.81f, 0.0f);
		int PauseAttempts = 0;
		ScriptObservationBuffer ScriptObservations;
		SceneRuntimeServices RuntimeServices;
		RuntimeServices.AudioPauseGuard = [&PauseAttempts](bool Paused) -> std::optional<std::string>
		{
			if (Paused && ++PauseAttempts == 2) return "deterministic candidate activation failure";
			return std::nullopt;
		};
		RuntimeServices.ScriptObserver = { .Context = &ScriptObservations, .Observe = StoreScriptObservation };
		PlayerSession Session(ProjectFile, RuntimeDescription, RuntimeServices);
		PF_CHECK(Tests, !Session.IsRunning());
		const auto TransitionBeforeStart = Session.RequestSceneTransition(SecondAsset->ID);
		PF_CHECK(Tests, !TransitionBeforeStart && TransitionBeforeStart.error().Code == PlayerSessionErrorCode::NotStarted);
		PF_CHECK(Tests, Session.Start().has_value());
		PF_CHECK(Tests, Session.IsRunning());
		PF_CHECK(Tests, Session.GetTimeScale() == 1.0);
		const auto ZeroTimeScale = Session.SetTimeScale(0.0);
		PF_CHECK(Tests, !ZeroTimeScale && ZeroTimeScale.error().Code == PlayerSessionErrorCode::InvalidTimeScale);
		PF_CHECK(Tests, Session.SetTimeScale(0.5).has_value());
		PF_CHECK(Tests, Session.GetTimeScale() == 0.5);
		PF_CHECK(Tests, Session.Advance(Timestep(0.2)).has_value());
		const auto ActiveStartupEntity = Session.GetActiveScene()->FindEntity(StartupEntity->GetUUID());
		PF_CHECK(Tests, ActiveStartupEntity.has_value());
		if (!ActiveStartupEntity) return;
		const auto ScaledTransform = ActiveStartupEntity->GetTransform();
		PF_CHECK(Tests, ScaledTransform && std::abs(ScaledTransform->Translation.x - 0.1f) < 0.0001f);
		PF_CHECK(Tests, Session.SetTimeScale(1.0).has_value());
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == StartupAsset->ID);
		PF_CHECK(Tests, Session.GetActiveScene() && Session.GetActiveScene()->GetEntityCount() == 1);
		const auto DuplicateStart = Session.Start();
		PF_CHECK(Tests, !DuplicateStart && DuplicateStart.error().Code == PlayerSessionErrorCode::AlreadyStarted);

		const Scene* OriginalScene = Session.GetActiveScene();
		const auto NilTransition = Session.RequestSceneTransition(UUID{ 0, 0 });
		PF_CHECK(Tests, !NilTransition && NilTransition.error().Code == PlayerSessionErrorCode::InvalidSceneAsset);
		const auto MissingTransition = Session.RequestSceneTransition(UUID{ 44, 55 });
		PF_CHECK(Tests, !MissingTransition && MissingTransition.error().Code == PlayerSessionErrorCode::SceneLoadFailed);
		PF_CHECK(Tests, Session.GetActiveScene() == OriginalScene);
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == StartupAsset->ID);

		PF_CHECK(Tests, Session.RequestSceneTransition(SecondAsset->ID).has_value());
		PF_CHECK(Tests, Session.GetActiveScene() == OriginalScene);
		PF_CHECK(Tests, Session.Pause().has_value());
		PF_CHECK(Tests, Session.IsPaused());
		const auto FailedCandidateAdvance = Session.Advance(Timestep(0.1));
		PF_CHECK(Tests, !FailedCandidateAdvance && FailedCandidateAdvance.error().Code == PlayerSessionErrorCode::RuntimeOperationFailed);
		PF_CHECK(Tests, !FailedCandidateAdvance &&
			FailedCandidateAdvance.error().Message.find("deterministic candidate activation failure") != std::string::npos);
		const auto RejectedEntity = SecondEntity->GetUUID();
		const auto RejectedAttached = CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::ScriptAttached,
			TeardownScriptAsset->ID, RejectedEntity);
		const auto RejectedCreateEntered = CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackEntered,
			TeardownScriptAsset->ID, RejectedEntity, ScriptRuntimeCallback::OnCreate);
		const auto RejectedCreateCompleted = CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			TeardownScriptAsset->ID, RejectedEntity, ScriptRuntimeCallback::OnCreate);
		const auto RejectedDestroyEntered = CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackEntered,
			TeardownScriptAsset->ID, RejectedEntity, ScriptRuntimeCallback::OnDestroy);
		const auto RejectedDestroyCompleted = CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			TeardownScriptAsset->ID, RejectedEntity, ScriptRuntimeCallback::OnDestroy);
		const auto RejectedDiagnostics = CountScriptObservations(
			ScriptObservations, ScriptRuntimeObservationKind::Diagnostic, TeardownScriptAsset->ID, RejectedEntity);
		PF_CHECK(Tests, RejectedAttached == 1);
		PF_CHECK(Tests, RejectedCreateEntered == 1);
		PF_CHECK(Tests, RejectedCreateCompleted == 1);
		PF_CHECK(Tests, RejectedDestroyEntered == 1);
		PF_CHECK(Tests, RejectedDestroyCompleted == 1);
		PF_CHECK(Tests, RejectedDiagnostics == 0);
		PF_CHECK(Tests, Session.GetActiveScene() == OriginalScene);
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == StartupAsset->ID);
		PF_CHECK(Tests, Session.IsPaused());
		PF_CHECK(Tests, Session.Resume().has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Session.Pause().has_value());
		PF_CHECK(Tests, Session.RequestSceneTransition(RetryAsset->ID).has_value());
		const auto PausedAdvance = Session.Advance(Timestep(0.1));
		PF_CHECK(Tests, PausedAdvance && PausedAdvance->PhysicsSteps == 0);
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == RetryAsset->ID);
		PF_CHECK(Tests, Session.GetActiveScene() != OriginalScene);
		PF_CHECK(Tests, Session.GetActiveScene() && Session.GetActiveScene()->GetEntityCount() == 3);
		const auto RetryEntityID = RetryEntity->GetUUID();
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::ScriptAttached,
			RetryScriptAsset->ID, RetryEntityID) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			RetryScriptAsset->ID, RetryEntityID, ScriptRuntimeCallback::OnCreate) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackEntered,
			ScriptAsset->ID, StartupEntity->GetUUID(), ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			ScriptAsset->ID, StartupEntity->GetUUID(), ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::Diagnostic,
			ScriptAsset->ID, StartupEntity->GetUUID()) == 0);
		PF_CHECK(Tests, Session.Resume().has_value());
		PF_CHECK(Tests, !Session.IsPaused());
		PF_CHECK(Tests, Session.Advance(Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == RetryAsset->ID);
		PF_CHECK(Tests, Session.Advance(Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == RetryAsset->ID);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::Diagnostic,
			CandidateRequestScriptAsset->ID, CandidateRequestEntity->GetUUID()) > 0);

		PF_CHECK(Tests, !StartupBytes.empty());
		PF_CHECK(Tests, Session.GetActiveScene()->CreateEntity("Runtime Only Mutation").has_value());
		Session.Stop();
		PF_CHECK(Tests, !Session.IsRunning());
		PF_CHECK(Tests, !Session.GetActiveScene());
		PF_CHECK(Tests, !Session.GetActiveSceneAsset());
		PF_CHECK(Tests, ReadFile(Root / "Assets/Startup.scene") == StartupBytes);
		PF_CHECK(Tests, ReadFile(Root / "Assets/Second.scene") == SecondBytes);
		PF_CHECK(Tests, ReadFile(Root / "Assets/Retry.scene") == RetryBytes);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackEntered,
			RetryScriptAsset->ID, RetryEntityID, ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			RetryScriptAsset->ID, RetryEntityID, ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::Diagnostic,
			RetryScriptAsset->ID, RetryEntityID) == 0);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackEntered,
			TeardownScriptAsset->ID, RejectedEntity, ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			TeardownScriptAsset->ID, RejectedEntity, ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::Diagnostic,
			TeardownScriptAsset->ID, RejectedEntity) == 0);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackEntered,
			ScriptAsset->ID, StartupEntity->GetUUID(), ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			ScriptAsset->ID, StartupEntity->GetUUID(), ScriptRuntimeCallback::OnDestroy) == 1);
		PF_CHECK(Tests, !ScriptObservations.Overflowed);
		const auto AdvanceAfterStop = Session.Advance(Timestep(0.01));
		PF_CHECK(Tests, !AdvanceAfterStop && AdvanceAfterStop.error().Code == PlayerSessionErrorCode::NotStarted);

		PlayerSession RejectedTransitionSession(ProjectFile, RuntimeDescription, RuntimeServices);
		PF_CHECK(Tests, RejectedTransitionSession.Start(DeferredTransitionAsset->ID).has_value());
		const Scene* DeferredSceneBeforeFailure = RejectedTransitionSession.GetActiveScene();
		const auto DeferredEntityBefore = DeferredSceneBeforeFailure->FindEntity(DeferredTransitionEntity->GetUUID());
		const auto DeferredPhysicsBefore = DeferredSceneBeforeFailure->FindEntity(DeferredPhysicsEntity->GetUUID());
		PF_CHECK(Tests, DeferredEntityBefore.has_value() && DeferredPhysicsBefore.has_value());
		if (!DeferredEntityBefore || !DeferredPhysicsBefore) return;
		const auto DeferredTransformBefore = DeferredEntityBefore->GetTransform();
		const auto DeferredPhysicsTransformBefore = DeferredPhysicsBefore->GetTransform();
		PF_CHECK(Tests, DeferredTransformBefore.has_value() && DeferredPhysicsTransformBefore.has_value());
		const auto RejectedDeferredLoad = RejectedTransitionSession.Advance(Timestep(0.1));
		PF_CHECK(Tests, !RejectedDeferredLoad && RejectedDeferredLoad.error().Code == PlayerSessionErrorCode::SceneLoadFailed);
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveScene() == DeferredSceneBeforeFailure);
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveSceneAsset() == DeferredTransitionAsset->ID);
		const auto QueuedRuntimeFailure = RejectedTransitionSession.Advance(Timestep(0.1));
		PF_CHECK(Tests, QueuedRuntimeFailure.has_value());
		if (!QueuedRuntimeFailure) return;
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveScene() == DeferredSceneBeforeFailure);
		const auto CandidateRuntimeFailure = RejectedTransitionSession.Advance(Timestep(0.1));
		PF_CHECK(Tests, !CandidateRuntimeFailure &&
			CandidateRuntimeFailure.error().Code == PlayerSessionErrorCode::RuntimeStartFailed);
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveScene() == DeferredSceneBeforeFailure);
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveSceneAsset() == DeferredTransitionAsset->ID);
		const auto ResumedDeferredFrame = RejectedTransitionSession.Advance(Timestep(0.1));
		PF_CHECK(Tests, ResumedDeferredFrame.has_value());
		if (!ResumedDeferredFrame) return;
		const auto DeferredEntityAfter = RejectedTransitionSession.GetActiveScene()->FindEntity(DeferredTransitionEntity->GetUUID());
		const auto DeferredPhysicsAfter = RejectedTransitionSession.GetActiveScene()->FindEntity(DeferredPhysicsEntity->GetUUID());
		PF_CHECK(Tests, DeferredEntityAfter.has_value() && DeferredPhysicsAfter.has_value());
		if (!DeferredEntityAfter || !DeferredPhysicsAfter) return;
		const auto DeferredTransformAfter = DeferredEntityAfter->GetTransform();
		const auto DeferredPhysicsTransformAfter = DeferredPhysicsAfter->GetTransform();
		PF_CHECK(Tests, DeferredTransformAfter.has_value() && DeferredPhysicsTransformAfter.has_value());
		if (DeferredTransformBefore && DeferredTransformAfter)
			PF_CHECK(Tests, DeferredTransformAfter->Translation.x > DeferredTransformBefore->Translation.x);
		if (DeferredPhysicsTransformBefore && DeferredPhysicsTransformAfter)
			PF_CHECK(Tests, DeferredPhysicsTransformAfter->Translation.y < DeferredPhysicsTransformBefore->Translation.y);
		PF_CHECK(Tests, RejectedTransitionSession.RequestSceneTransition(RetryAsset->ID).has_value());
		PF_CHECK(Tests, RejectedTransitionSession.Advance(Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveSceneAsset() == RetryAsset->ID);
		PF_CHECK(Tests, RejectedTransitionSession.Advance(Timestep(1.0 / 60.0)).has_value());
		PF_CHECK(Tests, RejectedTransitionSession.GetActiveSceneAsset() == RetryAsset->ID);
		PF_CHECK(Tests, RejectedTransitionSession.IsRunning());
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::Diagnostic,
			TeardownRequestScriptAsset->ID, TeardownRequestEntity->GetUUID()) > 0);
		RejectedTransitionSession.Stop();

		const std::array Override = { SecondAsset->ID };
		PlayerSession OverrideSession(ProjectFile, RuntimeDescription);
		PF_CHECK(Tests, OverrideSession.Start(Override.front()).has_value());
		PF_CHECK(Tests, OverrideSession.GetActiveSceneAsset() == SecondAsset->ID);
		OverrideSession.Stop();

		std::filesystem::create_directories(Root / "Other Project", Error);
		PF_CHECK(Tests, !Error);
		auto SecondProjectResult = Project::Create(Root / "Other Project" / "Other.pfproj", "Other Project");
		PF_CHECK(Tests, SecondProjectResult.has_value());
		if (!SecondProjectResult) return;
		std::optional<Project> SecondProject(std::move(*SecondProjectResult));
		Scene OtherProjectScene;
		PF_CHECK(Tests, OtherProjectScene.CreateEntity("Other Project Entity").has_value());
		std::filesystem::create_directories(SecondProject->GetRootPath() / "Assets" / "Levels", Error);
		PF_CHECK(Tests, !Error);
		auto OtherProjectAsset = SceneAssetService::Create(
			SecondProject->GetAssetRegistry(), SecondProject->GetRootPath(), "Assets/Levels/Other.scene", OtherProjectScene);
		PF_CHECK(Tests, OtherProjectAsset.has_value());
		if (!OtherProjectAsset) return;
		PF_CHECK(Tests, SecondProject->SetStartScene(OtherProjectAsset->ID).has_value());
		const auto SecondProjectID = SecondProject->GetDescription().ID;
		SecondProject.reset();
		PlayerSession OtherProjectSession(Root / "Other Project" / "Other.pfproj", RuntimeDescription);
		PF_CHECK(Tests, OtherProjectSession.Start().has_value());
		PF_CHECK(Tests, OtherProjectSession.GetProject() && OtherProjectSession.GetProject()->GetDescription().ID == SecondProjectID);
		PF_CHECK(Tests, OtherProjectSession.GetActiveSceneAsset() == OtherProjectAsset->ID);
		OtherProjectSession.Stop();

		std::filesystem::create_directories(Root / "Empty Project", Error);
		PF_CHECK(Tests, !Error);
		auto EmptyProjectResult = Project::Create(Root / "Empty Project" / "Empty.pfproj", "Empty Project");
		PF_CHECK(Tests, EmptyProjectResult.has_value());
		if (!EmptyProjectResult) return;
		std::optional<Project> EmptyProject(std::move(*EmptyProjectResult));
		EmptyProject.reset();
		PlayerSession MissingStartupSession(Root / "Empty Project" / "Empty.pfproj", RuntimeDescription);
		const auto MissingStartup = MissingStartupSession.Start();
		PF_CHECK(Tests, !MissingStartup && MissingStartup.error().Code == PlayerSessionErrorCode::MissingStartupScene);
	}

	void TestSourcePlayerRejectsStaleBlueprintGraphPair(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) /
			("PulseForge Stale Blueprint Player " + Identifier->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct DirectoryCleanup
		{
			std::filesystem::path Path;
			~DirectoryCleanup() { std::error_code CleanupError; std::filesystem::remove_all(Path, CleanupError); }
		} Cleanup{ Root };

		auto ProjectResult = Project::Create(Root / "Source.pfproj", "Stale Blueprint Player");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;
		std::optional<Project> ProjectValue(std::move(*ProjectResult));
		const std::string SavedGraph = "graph source revision 1";
		const std::string InterruptedGraph = "graph source revision 0";
		BlueprintProgramSource ProgramSource;
		ProgramSource.Constants = { 1.0f };
		ProgramSource.ScalarPropertyIds = { "score" };
		ProgramSource.Instructions = {
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(0x91, 1) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x91, 2) },
			{ BlueprintOpcode::Add, 0, 0, UUID(0x91, 3) },
			{ BlueprintOpcode::StoreScalar, 0, 0, UUID(0x91, 4) },
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(0x91, 5) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x91, 6) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x91, 7) }
		};
		const std::array Events{ BlueprintEventProgramSource{ BlueprintEventKind::OnUpdate, ProgramSource } };
		const auto ProgramBytes = SerializeBlueprintAsset(Events,
			ComputeBlueprintSourceRevision(std::as_bytes(std::span<const char>(SavedGraph.data(), SavedGraph.size()))));
		PF_CHECK(Tests, ProgramBytes.has_value());
		if (!ProgramBytes) return;
		const auto BehaviorAsset = AssetOperations::CreateAssetFromBytes(ProjectValue->GetAssetRegistry(),
			ProjectValue->GetRootPath(), std::span<const std::byte>(*ProgramBytes), "Assets/StaleBehavior.pfblueprint");
		PF_CHECK(Tests, BehaviorAsset.has_value());
		if (!BehaviorAsset) return;
		const auto GraphPath = ProjectValue->GetRootPath() / ".pulseforge" / "blueprint-graphs" /
			(BehaviorAsset->ID.ToString() + ".pfg");
		std::filesystem::create_directories(GraphPath.parent_path(), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		auto WriteText = [](const std::filesystem::path& Path, std::string_view Text)
		{
			std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
			Output.write(Text.data(), static_cast<std::streamsize>(Text.size()));
			return static_cast<bool>(Output);
		};
		PF_CHECK(Tests, WriteText(GraphPath, InterruptedGraph));
		Scene Startup;
		auto EntityValue = Startup.CreateEntity("Stale graph source behavior");
		PF_CHECK(Tests, EntityValue.has_value());
		if (!EntityValue) return;
		BlueprintComponent Blueprint{ BehaviorAsset->ID, true };
		PF_CHECK(Tests, Blueprint.SetFloatProperty("score", 0.0f).has_value());
		PF_CHECK(Tests, EntityValue->SetBlueprint(Blueprint).has_value());
		const UUID EntityID = EntityValue->GetUUID();
		auto SceneAsset = SceneAssetService::Create(ProjectValue->GetAssetRegistry(), ProjectValue->GetRootPath(),
			"Assets/Startup.scene", Startup);
		PF_CHECK(Tests, SceneAsset.has_value());
		if (!SceneAsset) return;
		PF_CHECK(Tests, ProjectValue->SetStartScene(SceneAsset->ID).has_value());

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		PlayerSession Session(ProjectValue->GetFilePath(), RuntimeDescription);
		PF_CHECK(Tests, Session.Start().has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(1.0 / 60.0)).has_value());
		auto StaleEntity = Session.GetActiveScene()->FindEntity(EntityID);
		PF_CHECK(Tests, StaleEntity.has_value());
		if (StaleEntity)
		{
			const auto Value = StaleEntity->GetBlueprint();
			PF_CHECK(Tests, Value && Value->has_value() && (**Value).FindFloatProperty("score") == 0.0f);
		}
		Session.Stop();
		PF_CHECK(Tests, WriteText(GraphPath, SavedGraph));
		PlayerSession RepairedSession(ProjectValue->GetFilePath(), RuntimeDescription);
		PF_CHECK(Tests, RepairedSession.Start().has_value());
		PF_CHECK(Tests, RepairedSession.Advance(Timestep(1.0 / 60.0)).has_value());
		const auto CurrentEntity = RepairedSession.GetActiveScene()->FindEntity(EntityID);
		PF_CHECK(Tests, CurrentEntity.has_value());
		if (CurrentEntity)
		{
			const auto Value = CurrentEntity->GetBlueprint();
			PF_CHECK(Tests, Value && Value->has_value() && (**Value).FindFloatProperty("score") == 1.0f);
		}
		RepairedSession.Stop();

		auto LegacyEnvelope = SerializeBlueprintAsset(Events);
		PF_CHECK(Tests, LegacyEnvelope.has_value());
		if (!LegacyEnvelope) return;
		std::vector<std::byte> LegacyProgramBytes(LegacyEnvelope->begin(), LegacyEnvelope->begin() + 9);
		LegacyProgramBytes.insert(LegacyProgramBytes.end(), LegacyEnvelope->begin() + 17, LegacyEnvelope->end());
		LegacyProgramBytes[4] = std::byte{ static_cast<uint8_t>(BlueprintLegacyUnboundAssetFormatVersion) };
		const auto LegacyProgram = DeserializeBlueprintAsset(LegacyProgramBytes);
		PF_CHECK(Tests, LegacyProgram && LegacyProgram->GetVersion() == BlueprintLegacyUnboundAssetFormatVersion &&
			LegacyProgram->GetSourceRevision() == 0);
		if (!LegacyProgram) return;
		const auto LegacyBehaviorAsset = AssetOperations::CreateAssetFromBytes(ProjectValue->GetAssetRegistry(),
			ProjectValue->GetRootPath(), std::span<const std::byte>(LegacyProgramBytes), "Assets/LegacyBehavior.pfblueprint");
		PF_CHECK(Tests, LegacyBehaviorAsset.has_value());
		if (!LegacyBehaviorAsset) return;
		const auto LegacyGraphPath = ProjectValue->GetRootPath() / ".pulseforge" / "blueprint-graphs" /
			(LegacyBehaviorAsset->ID.ToString() + ".pfg");
		std::error_code LegacyGraphError;
		std::filesystem::remove(LegacyGraphPath, LegacyGraphError);
		PF_CHECK(Tests, !LegacyGraphError && !std::filesystem::exists(LegacyGraphPath));
		Scene LegacyStartup;
		auto LegacyEntity = LegacyStartup.CreateEntity("Legacy source Blueprint");
		PF_CHECK(Tests, LegacyEntity.has_value());
		if (!LegacyEntity) return;
		BlueprintComponent LegacyComponent{ LegacyBehaviorAsset->ID, true };
		PF_CHECK(Tests, LegacyComponent.SetFloatProperty("score", 0.0f).has_value());
		PF_CHECK(Tests, LegacyEntity->SetBlueprint(LegacyComponent).has_value());
		const UUID LegacyEntityID = LegacyEntity->GetUUID();
		auto LegacySceneAsset = SceneAssetService::Create(ProjectValue->GetAssetRegistry(), ProjectValue->GetRootPath(),
			"Assets/LegacyStartup.scene", LegacyStartup);
		PF_CHECK(Tests, LegacySceneAsset.has_value());
		if (!LegacySceneAsset) return;
		PF_CHECK(Tests, ProjectValue->SetStartScene(LegacySceneAsset->ID).has_value());
		PlayerSession LegacySession(ProjectValue->GetFilePath(), RuntimeDescription);
		PF_CHECK(Tests, LegacySession.Start().has_value());
		PF_CHECK(Tests, LegacySession.Advance(Timestep(1.0 / 60.0)).has_value());
		const auto LoadedLegacyEntity = LegacySession.GetActiveScene()->FindEntity(LegacyEntityID);
		PF_CHECK(Tests, LoadedLegacyEntity.has_value());
		if (LoadedLegacyEntity)
		{
			const auto Value = LoadedLegacyEntity->GetBlueprint();
			PF_CHECK(Tests, Value && Value->has_value() && (**Value).FindFloatProperty("score") == 1.0f);
		}
		LegacySession.Stop();
	}

	void TestSourcePlayerReconcilesBlueprintBindings(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) /
			("PulseForge Player Blueprint Binding Identity " + Identifier->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct DirectoryCleanup
		{
			std::filesystem::path Path;
			~DirectoryCleanup() { std::error_code CleanupError; std::filesystem::remove_all(Path, CleanupError); }
		} Cleanup{ Root };

		auto ProjectResult = Project::Create(Root / "BindingIdentity.pfproj", "Blueprint Binding Identity");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;
		std::optional<Project> ProjectValue(std::move(*ProjectResult));
		const auto MakeIncrementProgram = [](float Increment, bool ScheduleTimer)
		{
			BlueprintProgramSource Program;
			Program.Constants = { Increment, 0.05f };
			Program.ScalarPropertyIds = { "score", "timer" };
			if (ScheduleTimer) Program.TimerNames = { "obsolete" };
			Program.Instructions = {
				{ BlueprintOpcode::LoadScalar, 0, 0, UUID(0x92, 1) },
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x92, 2) },
				{ BlueprintOpcode::Add, 0, 0, UUID(0x92, 3) },
				{ BlueprintOpcode::StoreScalar, 0, 0, UUID(0x92, 4) },
				{ BlueprintOpcode::LoadScalar, 0, 0, UUID(0x92, 5) },
				{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x92, 6) }
			};
			if (ScheduleTimer)
				Program.Instructions.push_back({ BlueprintOpcode::RequestTimerSelf, 0, 1, UUID(0x92, 7) });
			Program.Instructions.push_back({ BlueprintOpcode::Return, 0, 0, UUID(0x92, 8) });
			return Program;
		};
		const auto MakeTimerProgram = []
		{
			BlueprintProgramSource Program;
			Program.Constants = { 1.0f, 0.05f };
			Program.ScalarPropertyIds = { "score", "timer" };
			Program.TimerNames = { "obsolete" };
			Program.Instructions = {
				{ BlueprintOpcode::LoadScalar, 1, 0, UUID(0x93, 1) },
				{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x93, 2) },
				{ BlueprintOpcode::Add, 0, 0, UUID(0x93, 3) },
				{ BlueprintOpcode::WriteScalarProperty, 1, 0, UUID(0x93, 4) },
				{ BlueprintOpcode::RequestTimerSelf, 0, 1, UUID(0x93, 5) },
				{ BlueprintOpcode::Return, 0, 0, UUID(0x93, 6) }
			};
			return Program;
		};
		const auto MakeAsset = [&](std::string_view Path, float Increment, bool ScheduleTimer)
			-> std::optional<AssetRecord>
		{
			std::vector<BlueprintEventProgramSource> Events;
			Events.push_back({ BlueprintEventKind::OnUpdate, MakeIncrementProgram(Increment, ScheduleTimer) });
			if (ScheduleTimer) Events.push_back({ BlueprintEventKind::OnTimer, MakeTimerProgram() });
			const auto Bytes = SerializeBlueprintAsset(Events);
			PF_CHECK(Tests, Bytes.has_value());
			if (!Bytes) return std::nullopt;
			const auto Created = AssetOperations::CreateAssetFromBytes(ProjectValue->GetAssetRegistry(),
				ProjectValue->GetRootPath(), std::span<const std::byte>(*Bytes), Path);
			PF_CHECK(Tests, Created.has_value());
			return Created ? std::optional<AssetRecord>(*Created) : std::nullopt;
		};
		const auto AssetA = MakeAsset("Assets/BindingA.pfblueprint", 1.0f, false);
		const auto AssetB = MakeAsset("Assets/BindingB.pfblueprint", 10.0f, true);
		PF_CHECK(Tests, AssetA.has_value() && AssetB.has_value());
		if (!AssetA || !AssetB) return;

		Scene Startup;
		const auto ActorA = Startup.CreateEntity("Switch from A to B");
		const auto SharedActor = Startup.CreateEntity("Unaffected actor sharing A");
		const auto LateActor = Startup.CreateEntity("Initially disabled Blueprint");
		PF_CHECK(Tests, ActorA && SharedActor && LateActor);
		if (!ActorA || !SharedActor || !LateActor) return;
		for (const Entity& Target : { *ActorA, *SharedActor })
		{
			BlueprintComponent Component{ AssetA->ID, true };
			PF_CHECK(Tests, Component.SetFloatProperty("score", 0.0f).has_value());
			PF_CHECK(Tests, Target.SetBlueprint(Component).has_value());
		}
		BlueprintComponent DisabledComponent{ AssetA->ID, false };
		PF_CHECK(Tests, DisabledComponent.SetFloatProperty("score", 0.0f).has_value());
		PF_CHECK(Tests, LateActor->SetBlueprint(DisabledComponent).has_value());
		const UUID ActorAId = ActorA->GetUUID();
		const UUID SharedActorId = SharedActor->GetUUID();
		const UUID LateActorId = LateActor->GetUUID();
		const auto SceneAsset = SceneAssetService::Create(ProjectValue->GetAssetRegistry(), ProjectValue->GetRootPath(),
			"Assets/Startup.scene", Startup);
		PF_CHECK(Tests, SceneAsset.has_value());
		if (!SceneAsset) return;
		PF_CHECK(Tests, ProjectValue->SetStartScene(SceneAsset->ID).has_value());

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		PlayerSession Session(ProjectValue->GetFilePath(), RuntimeDescription);
		PF_CHECK(Tests, Session.Start().has_value());
		const auto ReadScore = [&](UUID EntityID) -> std::optional<float>
		{
			const auto Target = Session.GetActiveScene()->FindEntity(EntityID);
			if (!Target) return std::nullopt;
			const auto Component = Target->GetBlueprint();
			return Component && Component->has_value() ? (**Component).FindFloatProperty("score") : std::nullopt;
		};
		const auto ReadTimer = [&]() -> std::optional<float>
		{
			const auto Target = Session.GetActiveScene()->FindEntity(ActorAId);
			if (!Target) return std::nullopt;
			const auto Component = Target->GetBlueprint();
			return Component && Component->has_value() ? (**Component).FindFloatProperty("timer") : std::nullopt;
		};
		PF_CHECK(Tests, Session.Advance(Timestep(0.016)).has_value());
		PF_CHECK(Tests, ReadScore(ActorAId) == 1.0f && ReadScore(SharedActorId) == 1.0f && ReadScore(LateActorId) == 0.0f);
		std::optional<BlueprintRuntimeTraceHandle> OldTrace;
		for (const BlueprintRuntimeTrace& Trace : Session.GetBlueprintTraces())
			if (Trace.Handle.Target.GetUUID() == ActorAId && Trace.Handle.Asset == AssetA->ID) OldTrace = Trace.Handle;
		PF_CHECK(Tests, OldTrace.has_value());

		auto SwitchActor = Session.GetActiveScene()->FindEntity(ActorAId);
		auto Late = Session.GetActiveScene()->FindEntity(LateActorId);
		PF_CHECK(Tests, SwitchActor && Late);
		if (!SwitchActor || !Late) return;
		BlueprintComponent ComponentB{ AssetB->ID, true };
		PF_CHECK(Tests, ComponentB.SetFloatProperty("score", 1.0f).has_value());
		PF_CHECK(Tests, ComponentB.SetFloatProperty("timer", 0.0f).has_value());
		PF_CHECK(Tests, SwitchActor->SetBlueprint(ComponentB).has_value());
		BlueprintComponent EnabledLate{ AssetA->ID, true };
		PF_CHECK(Tests, EnabledLate.SetFloatProperty("score", 0.0f).has_value());
		PF_CHECK(Tests, Late->SetBlueprint(EnabledLate).has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(0.016)).has_value());
		PF_CHECK(Tests, ReadScore(ActorAId) == 11.0f && ReadScore(SharedActorId) == 2.0f && ReadScore(LateActorId) == 1.0f);
		PF_CHECK(Tests, ReadTimer() == 0.0f);
		PF_CHECK(Tests, OldTrace && !Session.ReadBlueprintTrace(*OldTrace).has_value());
		// The timer is queued after dispatch in the preceding update and becomes due only after a
		// frame delta greater than its configured 0.05 seconds. It then rearms itself for a later frame.
		PF_CHECK(Tests, Session.Advance(Timestep(0.06)).has_value());
		PF_CHECK(Tests, ReadScore(ActorAId) == 21.0f && ReadTimer() == 1.0f);

		SwitchActor = Session.GetActiveScene()->FindEntity(ActorAId);
		PF_CHECK(Tests, SwitchActor.has_value());
		if (!SwitchActor) return;
		BlueprintComponent DisabledB{ AssetB->ID, false };
		PF_CHECK(Tests, DisabledB.SetFloatProperty("score", 21.0f).has_value());
		PF_CHECK(Tests, DisabledB.SetFloatProperty("timer", 1.0f).has_value());
		PF_CHECK(Tests, SwitchActor->SetBlueprint(DisabledB).has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(0.1)).has_value());
		PF_CHECK(Tests, Session.IsRunning() && ReadScore(ActorAId) == 21.0f && ReadTimer() == 1.0f &&
			ReadScore(SharedActorId) == 4.0f && ReadScore(LateActorId) == 3.0f);
		SwitchActor = Session.GetActiveScene()->FindEntity(ActorAId);
		PF_CHECK(Tests, SwitchActor && SwitchActor->RemoveBlueprint().has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(0.016)).has_value());
		PF_CHECK(Tests, !ReadScore(ActorAId).has_value() && ReadScore(SharedActorId) == 5.0f &&
			ReadScore(LateActorId) == 4.0f);
		SwitchActor = Session.GetActiveScene()->FindEntity(ActorAId);
		PF_CHECK(Tests, SwitchActor.has_value());
		if (!SwitchActor) return;
		BlueprintComponent Reattached{ AssetA->ID, true };
		PF_CHECK(Tests, Reattached.SetFloatProperty("score", 21.0f).has_value());
		PF_CHECK(Tests, SwitchActor->SetBlueprint(Reattached).has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(0.016)).has_value());
		PF_CHECK(Tests, ReadScore(ActorAId) == 22.0f && ReadScore(SharedActorId) == 6.0f &&
			ReadScore(LateActorId) == 5.0f);
		Session.Stop();
	}

	void TestCookedPlayerSessionDoesNotOpenSourceProject(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto ProjectIdentifier = UUID::Generate();
		const auto SceneIdentifier = UUID::Generate();
		PF_CHECK(Tests, ProjectIdentifier.has_value() && SceneIdentifier.has_value());
		if (!ProjectIdentifier || !SceneIdentifier) return;

		std::error_code Error;
		const auto Temporary = std::filesystem::canonical(std::filesystem::temp_directory_path(Error), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto Root = Temporary / ("PulseForge Cooked Player Session " + ProjectIdentifier->ToString());
		std::filesystem::create_directories(Root / "products", Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct DirectoryCleanup
		{
			std::filesystem::path Path;
			~DirectoryCleanup() { std::error_code CleanupError; std::filesystem::remove_all(Path, CleanupError); }
		} Cleanup{ Root };

		Scene AuthoredScene;
		const auto ScriptIdentifier = UUID::Generate();
		PF_CHECK(Tests, ScriptIdentifier.has_value());
		if (!ScriptIdentifier) return;
		const auto BlueprintIdentifier = UUID::Generate();
		PF_CHECK(Tests, BlueprintIdentifier.has_value());
		if (!BlueprintIdentifier) return;
		auto AuthoredEntity = AuthoredScene.CreateEntity("Cooked Runtime Entity");
		PF_CHECK(Tests, AuthoredEntity.has_value());
		if (!AuthoredEntity) return;
		const AssetID SkeletalAssetIdentifier = UUID::Generate().value_or(UUID{});
		PF_CHECK(Tests, !SkeletalAssetIdentifier.IsNil());
		if (SkeletalAssetIdentifier.IsNil()) return;
		const AssetID AlternateSkeletalAssetIdentifier = UUID::Generate().value_or(UUID{});
		PF_CHECK(Tests, !AlternateSkeletalAssetIdentifier.IsNil() && AlternateSkeletalAssetIdentifier != SkeletalAssetIdentifier);
		if (AlternateSkeletalAssetIdentifier.IsNil() || AlternateSkeletalAssetIdentifier == SkeletalAssetIdentifier) return;
		constexpr std::string_view SkeletalProductKey = "skeletal/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
		constexpr std::string_view AlternateSkeletalProductKey = "skeletal/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
		constexpr std::string_view AnimationClipKey = "animation/bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
		MeshRendererComponent SkeletalComponent;
		SkeletalComponent.MeshAsset = SkeletalAssetIdentifier;
		SkeletalComponent.SkeletalProductKey = std::string(SkeletalProductKey);
		SkeletalComponent.AnimationClipKey = std::string(AnimationClipKey);
		SkeletalComponent.AnimationLooping = false;
		SkeletalComponent.AnimationSpeed = 2.0f;
		PF_CHECK(Tests, AuthoredEntity->SetMeshRenderer(SkeletalComponent).has_value());
		auto SecondSkeletalEntity = AuthoredScene.CreateEntity("Second cooked animation instance");
		PF_CHECK(Tests, SecondSkeletalEntity.has_value());
		if (!SecondSkeletalEntity) return;
		PF_CHECK(Tests, SecondSkeletalEntity->SetMeshRenderer(SkeletalComponent).has_value());

		ImportedGltfSkeletalMesh SkeletalProduct;
		SkeletalProduct.Geometry.Vertices.resize(3);
		SkeletalProduct.Geometry.Vertices[0].Position[0] = 0.0f;
		SkeletalProduct.Geometry.Vertices[1].Position[0] = 1.0f;
		SkeletalProduct.Geometry.Vertices[2].Position[1] = 1.0f;
		SkeletalProduct.Geometry.Indices = { 0, 1, 2 };
		ImportedGltfSkeletonNode MeshNode;
		MeshNode.StableKey = "node/mesh";
		MeshNode.Name = "mesh";
		MeshNode.LocalBindMatrix = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
		ImportedGltfSkeletonNode JointNode;
		JointNode.StableKey = "node/mesh/joint";
		JointNode.Name = "joint";
		JointNode.ParentNodeIndex = 0;
		JointNode.IsJoint = true;
		JointNode.LocalBindMatrix = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
		SkeletalProduct.SkeletonNodes = { MeshNode, JointNode };
		SkeletalProduct.JointNodeIndices = { 1 };
		SkeletalProduct.InverseBindMatrices = { { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 } };
		SkeletalProduct.VertexInfluences.resize(3);
		for (GltfVertexInfluences& Influence : SkeletalProduct.VertexInfluences)
		{
			Influence.JointIndices = { 0, 0, 0, 0 };
			Influence.Weights = { 1, 0, 0, 0 };
		}
		ImportedGltfAnimationClip RuntimeClip;
		RuntimeClip.StableKey = std::string(AnimationClipKey);
		RuntimeClip.Name = "move-up";
		RuntimeClip.Duration = 1.0f;
		ImportedGltfAnimationChannel RuntimeChannel;
		RuntimeChannel.TargetNodeKey = JointNode.StableKey;
		RuntimeChannel.Path = GltfAnimationPath::Translation;
		RuntimeChannel.Times = { 0.0f, 1.0f };
		RuntimeChannel.Values = { { 0,0,0,0 }, { 0,1,0,0 } };
		RuntimeClip.Channels.push_back(std::move(RuntimeChannel));
		RuntimeClip.EventMarkers = {
			{ "event/first-clip-end", "FirstClipEnd", 0.9f },
			{ "event/first-clip-loop", "FirstClipLoop", 0.0f } };
		SkeletalProduct.Animations.push_back(std::move(RuntimeClip));
		ImportedGltfAnimationClip SecondRuntimeClip;
		SecondRuntimeClip.StableKey = "animation/cccccccccccccccccccccccccccccccc";
		SecondRuntimeClip.Name = "move-down";
		SecondRuntimeClip.Duration = 2.0f;
		ImportedGltfAnimationChannel SecondRuntimeChannel;
		SecondRuntimeChannel.TargetNodeKey = JointNode.StableKey;
		SecondRuntimeChannel.Path = GltfAnimationPath::Translation;
		SecondRuntimeChannel.Times = { 0.0f, 2.0f };
		SecondRuntimeChannel.Values = { { 0,0,0,0 }, { 0,-1,0,0 } };
		SecondRuntimeClip.Channels.push_back(std::move(SecondRuntimeChannel));
		SecondRuntimeClip.EventMarkers.push_back({ "event/second-clip-half", "SecondClipHalf", 0.5f });
		SkeletalProduct.Animations.push_back(std::move(SecondRuntimeClip));
		auto SkeletalProductBytes = Detail::EncodeSkeletalMeshProduct(SkeletalProduct);
		PF_CHECK(Tests, SkeletalProductBytes.has_value());
		if (!SkeletalProductBytes) return;
		PF_CHECK(Tests, AuthoredEntity->SetScript(ScriptComponent{ *ScriptIdentifier }).has_value());
		BlueprintComponent BlueprintDefaults{ *BlueprintIdentifier, true, {} };
		PF_CHECK(Tests, BlueprintDefaults.SetFloatProperty("runtime_value", 10.0f).has_value());
		PF_CHECK(Tests, AuthoredEntity->SetBlueprint(BlueprintDefaults).has_value());
		PF_CHECK(Tests, AuthoredEntity->SetRigidbody({ RigidbodyMotionType::Dynamic, 1.0f, 0.2f, 0.0f, false }).has_value());
		PF_CHECK(Tests, AuthoredEntity->SetBoxCollider({ { 0.5f, 0.5f, 0.5f } }).has_value());
		const auto AudioIdentifier = UUID::Generate();
		PF_CHECK(Tests, AudioIdentifier.has_value());
		if (!AudioIdentifier) return;
		PF_CHECK(Tests, AuthoredEntity->SetAudioSource(AudioSourceComponent{ *AudioIdentifier, 1.0f, true, true, false }).has_value());
		auto Serialized = SceneSerializer::Serialize(AuthoredScene);
		PF_CHECK(Tests, Serialized.has_value());
		if (!Serialized) return;
		const std::span<const std::byte> PayloadBytes = std::as_bytes(std::span(Serialized->data(), Serialized->size()));
		const std::vector<std::byte> Payload(PayloadBytes.begin(), PayloadBytes.end());
		{
			std::ofstream Output(Root / "products" / "startup.scene", std::ios::binary | std::ios::trunc);
			Output.write(reinterpret_cast<const char*>(Payload.data()), static_cast<std::streamsize>(Payload.size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		{
			std::ofstream Output(Root / "products" / "character.skeletal.bin", std::ios::binary | std::ios::trunc);
			Output.write(reinterpret_cast<const char*>(SkeletalProductBytes->data()),
				static_cast<std::streamsize>(SkeletalProductBytes->size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		{
			std::ofstream Output(Root / "products" / "character-alt-key.skeletal.bin", std::ios::binary | std::ios::trunc);
			Output.write(reinterpret_cast<const char*>(SkeletalProductBytes->data()),
				static_cast<std::streamsize>(SkeletalProductBytes->size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		{
			std::ofstream Output(Root / "products" / "character-alt-asset.skeletal.bin", std::ios::binary | std::ios::trunc);
			Output.write(reinterpret_cast<const char*>(SkeletalProductBytes->data()),
				static_cast<std::streamsize>(SkeletalProductBytes->size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const CookedAssetDigest Digest = CookedAssetCatalog::ComputePayloadDigest(Payload);
		CookedAssetEntry Entry{ *SceneIdentifier, CookedAssetProductKind::Scene, {}, "products/startup.scene", 1,
			Payload.size(), Digest.Algorithm, Digest.Value, {} };
		const CookedAssetDigest SkeletalDigest = CookedAssetCatalog::ComputePayloadDigest(*SkeletalProductBytes);
		CookedAssetEntry SkeletalEntry{ SkeletalAssetIdentifier, CookedAssetProductKind::SkeletalMesh,
			"skeletal/runtime-fixture", "products/character.skeletal.bin", Detail::SkeletalMeshProductSchemaVersion,
			SkeletalProductBytes->size(), SkeletalDigest.Algorithm, SkeletalDigest.Value, {} };
		SkeletalEntry.StableProductKey = std::string(SkeletalProductKey);
		CookedAssetEntry AlternateProductEntry{ SkeletalAssetIdentifier, CookedAssetProductKind::SkeletalMesh,
			"skeletal/runtime-fixture-alt-key", "products/character-alt-key.skeletal.bin",
			Detail::SkeletalMeshProductSchemaVersion, SkeletalProductBytes->size(), SkeletalDigest.Algorithm,
			SkeletalDigest.Value, {} };
		AlternateProductEntry.StableProductKey = std::string(AlternateSkeletalProductKey);
		CookedAssetEntry AlternateAssetEntry{ AlternateSkeletalAssetIdentifier, CookedAssetProductKind::SkeletalMesh,
			"skeletal/runtime-fixture", "products/character-alt-asset.skeletal.bin",
			Detail::SkeletalMeshProductSchemaVersion, SkeletalProductBytes->size(), SkeletalDigest.Algorithm,
			SkeletalDigest.Value, {} };
		AlternateAssetEntry.StableProductKey = std::string(SkeletalProductKey);
		const std::string Script =
			"function OnCreate() assert(entity:play_audio()) end\n"
			"function OnUpdate(dt) assert(entity:set_translation(dt, 0, 0)) end\n";
		const std::span<const std::byte> ScriptSpan = std::as_bytes(std::span(Script.data(), Script.size()));
		const std::vector<std::byte> ScriptBytes(ScriptSpan.begin(), ScriptSpan.end());
		const CookedAssetDigest ScriptDigest = CookedAssetCatalog::ComputePayloadDigest(ScriptBytes);
		{
			std::ofstream Output(Root / "products" / "script.lua", std::ios::binary | std::ios::trunc);
			Output.write(Script.data(), static_cast<std::streamsize>(Script.size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		CookedAssetEntry ScriptEntry{ *ScriptIdentifier, CookedAssetProductKind::Script, {}, "products/script.lua", 1,
			ScriptBytes.size(), ScriptDigest.Algorithm, ScriptDigest.Value, {} };
		BlueprintProgramSource BlueprintOnUpdate;
		BlueprintOnUpdate.Constants = { 1.0f };
		BlueprintOnUpdate.ScalarPropertyIds = { "runtime_value" };
		BlueprintOnUpdate.Instructions = {
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(0x50, 1) },
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x50, 2) },
			{ BlueprintOpcode::Add, 0, 0, UUID(0x50, 3) },
			{ BlueprintOpcode::StoreScalar, 0, 0, UUID(0x50, 4) },
			{ BlueprintOpcode::LoadScalar, 0, 0, UUID(0x50, 5) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x50, 6) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x50, 7) }
		};
		const std::array BlueprintEvents{ BlueprintEventProgramSource{ BlueprintEventKind::OnUpdate, BlueprintOnUpdate } };
		auto BlueprintBytes = SerializeBlueprintAsset(BlueprintEvents);
		PF_CHECK(Tests, BlueprintBytes.has_value());
		if (!BlueprintBytes) return;
		{
			std::ofstream Output(Root / "products" / "behavior.pfbp", std::ios::binary | std::ios::trunc);
			Output.write(reinterpret_cast<const char*>(BlueprintBytes->data()), static_cast<std::streamsize>(BlueprintBytes->size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const CookedAssetDigest BlueprintDigest = CookedAssetCatalog::ComputePayloadDigest(*BlueprintBytes);
		CookedAssetEntry BlueprintEntry{ *BlueprintIdentifier, CookedAssetProductKind::BlueprintProgram, {},
			"products/behavior.pfbp", BlueprintAssetFormatVersion, BlueprintBytes->size(),
			BlueprintDigest.Algorithm, BlueprintDigest.Value, {} };
		const std::vector<std::byte> WaveBytes = MakeCookedSilentWave();
		{
			std::ofstream Output(Root / "products" / "sound.wav", std::ios::binary | std::ios::trunc);
			Output.write(reinterpret_cast<const char*>(WaveBytes.data()), static_cast<std::streamsize>(WaveBytes.size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const CookedAssetDigest AudioDigest = CookedAssetCatalog::ComputePayloadDigest(WaveBytes);
		CookedAssetEntry AudioEntry{ *AudioIdentifier, CookedAssetProductKind::Audio, {}, "products/sound.wav", 1,
			WaveBytes.size(), AudioDigest.Algorithm, AudioDigest.Value, {} };
		const CookedAssetCompatibility Compatibility{ "test-target", "test-renderer", "test-runtime-abi" };
		auto Manifest = CookedAssetCatalog::SerializeManifest(
			*ProjectIdentifier, *SceneIdentifier, Compatibility, {},
			{ std::move(Entry), std::move(ScriptEntry), std::move(AudioEntry), std::move(BlueprintEntry),
				std::move(SkeletalEntry), std::move(AlternateProductEntry), std::move(AlternateAssetEntry) });
		PF_CHECK(Tests, Manifest.has_value());
		if (!Manifest) return;
		{
			std::ofstream Output(Root / CookedAssetCatalog::ManifestFileName, std::ios::binary | std::ios::trunc);
			Output.write(Manifest->data(), static_cast<std::streamsize>(Manifest->size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		auto Provider = CookedContentProvider::Open(Root, Compatibility);
		PF_CHECK(Tests, Provider.has_value());
		if (!Provider) return;

		TestSkeletalRuntimeInstanceReconciliation(
			Tests, *Provider, SkeletalAssetIdentifier, SkeletalProductKey, AnimationClipKey);
		TestSkeletalRuntimeProductReconciliation(Tests, *Provider, SkeletalAssetIdentifier,
			AlternateSkeletalAssetIdentifier, SkeletalProductKey, AlternateSkeletalProductKey, AnimationClipKey);
		TestSkeletalRuntimeInvalidationRetiresEvents(Tests, *Provider, SkeletalAssetIdentifier,
			AlternateSkeletalAssetIdentifier, SkeletalProductKey, AnimationClipKey);

		ScriptObservationBuffer ScriptObservations;
		uint64_t BlueprintProgramGeneration = 1;
		SceneRuntimeServices RuntimeServices;
		RuntimeServices.ScriptObserver = { &ScriptObservations, StoreScriptObservation };
		RuntimeServices.GetBlueprintProgramGeneration = [&BlueprintProgramGeneration] { return BlueprintProgramGeneration; };
		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		PlayerSession Session(*Provider, RuntimeDescription, RuntimeServices);
		PF_CHECK(Tests, Session.Start().has_value());
		PF_CHECK(Tests, Session.IsCookedSession());
		PF_CHECK(Tests, Session.GetProject() == nullptr);
		PF_CHECK(Tests, !std::filesystem::exists(Root / "SourceProject.pfproj"));
		PF_CHECK(Tests, !std::filesystem::exists(Root / "Assets"));
		PF_CHECK(Tests, Session.GetActiveSceneAsset() == *SceneIdentifier);
		PF_CHECK(Tests, Session.GetActiveScene() && Session.GetActiveScene()->GetEntityCount() == 2);
		const auto CookedEntityAtStart = Session.GetActiveScene()->FindEntity(AuthoredEntity->GetUUID());
		PF_CHECK(Tests, CookedEntityAtStart.has_value());
		if (CookedEntityAtStart)
		{
			const auto CookedBlueprint = CookedEntityAtStart->GetBlueprint();
			PF_CHECK(Tests, CookedBlueprint && CookedBlueprint->has_value() &&
				(**CookedBlueprint).FindFloatProperty("runtime_value") == 10.0f);
		}
		auto Advanced = Session.Advance(Timestep(1.0 / 60.0));
		PF_CHECK(Tests, Advanced.has_value());
		PF_CHECK(Tests, Advanced && Advanced->PhysicsSteps > 0);
		const auto FirstRuntimePose = Session.GetActiveScene()->GetRuntimeSkeletalPose(AuthoredEntity->GetUUID());
		PF_CHECK(Tests, FirstRuntimePose.has_value() && FirstRuntimePose->size() == 2);
		if (FirstRuntimePose && FirstRuntimePose->size() == 2)
			PF_CHECK(Tests, std::abs((*FirstRuntimePose)[1][13] - (2.0f / 60.0f)) < 1.0e-4f);
		if (CookedEntityAtStart)
		{
			const auto Playback = Session.GetSkeletalAnimationPlayback(*CookedEntityAtStart);
			PF_CHECK(Tests, Playback && Playback->ProductKey == SkeletalProductKey &&
				Playback->CurrentClipKey == AnimationClipKey && Playback->DurationSeconds == 1.0f &&
				Playback->Clips.size() == 2 && !Playback->Paused && !Playback->Crossfading);
		}
		PF_CHECK(Tests, !AuthoredScene.GetRuntimeSkeletalPose(AuthoredEntity->GetUUID()).has_value());
		auto ReadRuntimeValue = [&Tests, &Session, &AuthoredEntity](float ExpectedValue)
		{
			const auto Traces = Session.GetBlueprintTraces();
			const auto Trace = std::find_if(Traces.begin(), Traces.end(), [&](const BlueprintRuntimeTrace& Candidate)
				{ return Candidate.Handle.Target.GetUUID() == AuthoredEntity->GetUUID(); });
			PF_CHECK(Tests, Trace != Traces.end());
			if (Trace == Traces.end()) return;
			const auto Current = Session.ReadBlueprintTrace(Trace->Handle);
			PF_CHECK(Tests, Current && Current->ScalarPropertyIds == std::vector<std::string>{ "runtime_value" } &&
				Current->ScalarValues == std::vector<float>{ ExpectedValue });
		};
		ReadRuntimeValue(11.0f);
		const auto CookedBlueprintAfterFirstUpdate = Session.GetActiveScene()->FindEntity(AuthoredEntity->GetUUID());
		PF_CHECK(Tests, CookedBlueprintAfterFirstUpdate.has_value());
		if (CookedBlueprintAfterFirstUpdate)
		{
			const auto Blueprint = CookedBlueprintAfterFirstUpdate->GetBlueprint();
			PF_CHECK(Tests, Blueprint && Blueprint->has_value() &&
				(**Blueprint).FindFloatProperty("runtime_value") == 11.0f);
		}
		const auto AuthoredBlueprintAfterFirstUpdate = AuthoredEntity->GetBlueprint();
		PF_CHECK(Tests, AuthoredBlueprintAfterFirstUpdate && AuthoredBlueprintAfterFirstUpdate->has_value() &&
			(**AuthoredBlueprintAfterFirstUpdate).FindFloatProperty("runtime_value") == 10.0f);
		++BlueprintProgramGeneration;
		Advanced = Session.Advance(Timestep(1.0 / 60.0));
		PF_CHECK(Tests, Advanced.has_value());
		const auto SecondRuntimePose = Session.GetActiveScene()->GetRuntimeSkeletalPose(AuthoredEntity->GetUUID());
		PF_CHECK(Tests, SecondRuntimePose.has_value() && SecondRuntimePose->size() == 2);
		if (SecondRuntimePose && SecondRuntimePose->size() == 2)
			PF_CHECK(Tests, std::abs((*SecondRuntimePose)[1][13] - (4.0f / 60.0f)) < 1.0e-4f);
		PF_CHECK(Tests, !AuthoredScene.GetRuntimeSkeletalPose(AuthoredEntity->GetUUID()).has_value());
		ReadRuntimeValue(11.0f);
		const auto CookedBlueprintAfterRebind = Session.GetActiveScene()->FindEntity(AuthoredEntity->GetUUID());
		PF_CHECK(Tests, CookedBlueprintAfterRebind.has_value());
		if (CookedBlueprintAfterRebind)
		{
			const auto Blueprint = CookedBlueprintAfterRebind->GetBlueprint();
			PF_CHECK(Tests, Blueprint && Blueprint->has_value() &&
				(**Blueprint).FindFloatProperty("runtime_value") == 11.0f);
		}
		const auto AuthoredBlueprintAfterRebind = AuthoredEntity->GetBlueprint();
		PF_CHECK(Tests, AuthoredBlueprintAfterRebind && AuthoredBlueprintAfterRebind->has_value() &&
			(**AuthoredBlueprintAfterRebind).FindFloatProperty("runtime_value") == 10.0f);
		PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
			*ScriptIdentifier, AuthoredEntity->GetUUID(), ScriptRuntimeCallback::OnCreate) == 1);
		const auto CookedEntity = Session.GetActiveScene()->FindEntity(AuthoredEntity->GetUUID());
		PF_CHECK(Tests, CookedEntity.has_value());
		PF_CHECK(Tests, CookedEntity && CookedEntity->GetTransform()->Translation.x > 0.0f);
		PF_CHECK(Tests, CookedEntity && CookedEntity->GetTransform()->Translation.y < 0.0f);
		const auto SecondRuntimeEntity = Session.GetActiveScene()->FindEntity(SecondSkeletalEntity->GetUUID());
		PF_CHECK(Tests, SecondRuntimeEntity.has_value());
		const auto AuthoredTransformBeforePlaybackControls = AuthoredEntity->GetTransform();
		if (SecondRuntimeEntity)
		{
			const auto PlaybackBeforePause = Session.GetSkeletalAnimationPlayback(*CookedEntity);
			PF_CHECK(Tests, PlaybackBeforePause && PlaybackBeforePause->CurrentClipKey == AnimationClipKey);
			PF_CHECK(Tests, Session.SetSkeletalAnimationPaused(*CookedEntity, true).has_value());
			const auto PausedPlayback = Session.GetSkeletalAnimationPlayback(*CookedEntity);
			PF_CHECK(Tests, PausedPlayback && PausedPlayback->Paused &&
				PlaybackBeforePause && std::abs(PausedPlayback->TimeSeconds - PlaybackBeforePause->TimeSeconds) < 1.0e-4f);
			const auto PausedFrame = Session.Advance(Timestep(0.25));
			PF_CHECK(Tests, PausedFrame.has_value());
			auto FirstPausedPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(CookedEntity->GetUUID());
			auto SecondIndependentPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(SecondRuntimeEntity->GetUUID());
			PF_CHECK(Tests, FirstPausedPose && SecondIndependentPose &&
				std::abs((*FirstPausedPose)[1][13] - (4.0f / 60.0f)) < 1.0e-4f &&
				std::abs((*SecondIndependentPose)[1][13] - (4.0f / 60.0f + 0.5f)) < 1.0e-4f);

			const auto OtherPlaybackBeforeGlobalPause = Session.GetSkeletalAnimationPlayback(*SecondRuntimeEntity);
			const auto OtherPoseBeforeGlobalPause = Session.GetActiveScene()->GetRuntimeSkeletalPose(SecondRuntimeEntity->GetUUID());
			const size_t ScriptCallbacksBeforeScrub = CountScriptObservations(
				ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted, *ScriptIdentifier,
				AuthoredEntity->GetUUID(), ScriptRuntimeCallback::OnUpdate);
			PF_CHECK(Tests, Session.Pause().has_value() && Session.IsPaused());
			PF_CHECK(Tests, Session.SeekSkeletalAnimation(*CookedEntity, 0.75f).has_value());
			PF_CHECK(Tests, Session.IsPaused());
			const auto SoughtPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(CookedEntity->GetUUID());
			const auto OtherPlaybackAfterScrub = Session.GetSkeletalAnimationPlayback(*SecondRuntimeEntity);
			const auto OtherPoseAfterScrub = Session.GetActiveScene()->GetRuntimeSkeletalPose(SecondRuntimeEntity->GetUUID());
			PF_CHECK(Tests, SoughtPose && std::abs((*SoughtPose)[1][13] - 0.75f) < 1.0e-4f);
			PF_CHECK(Tests, OtherPlaybackBeforeGlobalPause && OtherPlaybackAfterScrub &&
				std::abs(OtherPlaybackBeforeGlobalPause->TimeSeconds - OtherPlaybackAfterScrub->TimeSeconds) < 1.0e-6f);
			PF_CHECK(Tests, OtherPoseBeforeGlobalPause && OtherPoseAfterScrub &&
				(*OtherPoseBeforeGlobalPause)[1] == (*OtherPoseAfterScrub)[1]);
			PF_CHECK(Tests, CountScriptObservations(ScriptObservations, ScriptRuntimeObservationKind::CallbackCompleted,
				*ScriptIdentifier, AuthoredEntity->GetUUID(), ScriptRuntimeCallback::OnUpdate) == ScriptCallbacksBeforeScrub);
			PF_CHECK(Tests, Session.Resume().has_value() && !Session.IsPaused());
			PF_CHECK(Tests, Session.Advance(Timestep(0.25)).has_value());
			const auto ResumedSoughtPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(CookedEntity->GetUUID());
			PF_CHECK(Tests, ResumedSoughtPose && std::abs((*ResumedSoughtPose)[1][13] - 0.75f) < 1.0e-4f);
			const auto SoughtEvents = Session.TakeSkeletalAnimationEvents();
			PF_CHECK(Tests, std::ranges::none_of(SoughtEvents,
				[&](const SkeletalAnimationEvent& Event) { return Event.Target == *CookedEntity; }));
			PF_CHECK(Tests, Session.SetSkeletalAnimationPaused(*CookedEntity, false).has_value());
			PF_CHECK(Tests, Session.TransitionSkeletalAnimation(
				*CookedEntity, "animation/cccccccccccccccccccccccccccccccc", 0.5f).has_value());
			PF_CHECK(Tests, Session.Advance(Timestep(0.25)).has_value());
			const auto CrossfadeEvents = Session.TakeSkeletalAnimationEvents();
			PF_CHECK(Tests, std::ranges::any_of(CrossfadeEvents, [&](const SkeletalAnimationEvent& Event)
				{ return Event.Target == *CookedEntity && Event.ClipKey == "animation/cccccccccccccccccccccccccccccccc" &&
					Event.MarkerKey == "event/second-clip-half" && Event.Name == "SecondClipHalf"; }));
			const auto HalfTransitionPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(CookedEntity->GetUUID());
			PF_CHECK(Tests, HalfTransitionPose && std::abs((*HalfTransitionPose)[1][13] - 0.25f) < 1.0e-4f);
			PF_CHECK(Tests, Session.Advance(Timestep(0.25)).has_value());
			const auto CompletedTransitionPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(CookedEntity->GetUUID());
			PF_CHECK(Tests, CompletedTransitionPose && std::abs((*CompletedTransitionPose)[1][13] + 0.5f) < 1.0e-4f);
			PF_CHECK(Tests, Session.PlaySkeletalAnimation(*CookedEntity, AnimationClipKey, true).has_value());
			PF_CHECK(Tests, Session.Advance(Timestep(0.25)).has_value());
			const auto ReplayedPose = Session.GetActiveScene()->GetRuntimeSkeletalPose(CookedEntity->GetUUID());
			PF_CHECK(Tests, ReplayedPose && std::abs((*ReplayedPose)[1][13] - 0.5f) < 1.0e-4f);
			PF_CHECK(Tests, Session.SeekSkeletalAnimation(*CookedEntity, 0.85f).has_value());
			PF_CHECK(Tests, Session.Advance(Timestep(0.2)).has_value());
			const auto LoopEvents = Session.TakeSkeletalAnimationEvents();
			std::vector<std::string> FirstActorLoopMarkers;
			for (const SkeletalAnimationEvent& Event : LoopEvents)
				if (Event.Target == *CookedEntity) FirstActorLoopMarkers.push_back(Event.MarkerKey);
			const std::vector<std::string> ExpectedLoopMarkers{ "event/first-clip-end", "event/first-clip-loop" };
			PF_CHECK(Tests, FirstActorLoopMarkers == ExpectedLoopMarkers);
			PF_CHECK(Tests, std::ranges::all_of(LoopEvents, [](const SkeletalAnimationEvent& Event)
				{ return Event.Target.IsValid() && Event.SessionGeneration != 0; }));
			const auto AuthoredTransformAfterPlaybackControls = AuthoredEntity->GetTransform();
			PF_CHECK(Tests, AuthoredTransformBeforePlaybackControls && AuthoredTransformAfterPlaybackControls &&
				AuthoredTransformBeforePlaybackControls->Translation == AuthoredTransformAfterPlaybackControls->Translation &&
				AuthoredTransformBeforePlaybackControls->Rotation == AuthoredTransformAfterPlaybackControls->Rotation &&
				AuthoredTransformBeforePlaybackControls->Scale == AuthoredTransformAfterPlaybackControls->Scale &&
				!AuthoredScene.GetRuntimeSkeletalPose(AuthoredEntity->GetUUID()));
		}
		Session.Stop();
		PF_CHECK(Tests, Session.TakeSkeletalAnimationEvents().empty());
		PF_CHECK(Tests, !Session.PlaySkeletalAnimation(*CookedEntity, AnimationClipKey));
	}

	void TestCookedPlayerReconcilesLiveBlueprintBindingAndRetiresTimer(TestRunner& Tests)
	{
		using namespace PulseForge;

		const auto ProjectID = UUID::Generate();
		const auto SceneID = UUID::Generate();
		const auto FirstBlueprintID = UUID::Generate();
		const auto SecondBlueprintID = UUID::Generate();
		const auto FirstEntityID = UUID::Generate();
		const auto SharedEntityID = UUID::Generate();
		PF_CHECK(Tests, ProjectID && SceneID && FirstBlueprintID && SecondBlueprintID && FirstEntityID && SharedEntityID);
		if (!ProjectID || !SceneID || !FirstBlueprintID || !SecondBlueprintID || !FirstEntityID || !SharedEntityID) return;
		std::error_code Error;
		const auto Temp = std::filesystem::canonical(std::filesystem::temp_directory_path(Error), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto Root = Temp / ("PulseForge Cooked Player Blueprint Rebind " + ProjectID->ToString());
		std::filesystem::create_directories(Root / "products", Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct DirectoryCleanup final
		{
			std::filesystem::path Path;
			~DirectoryCleanup() { std::error_code Ignore; std::filesystem::remove_all(Path, Ignore); }
		} Cleanup{ Root };

		Scene AuthoredScene;
		const auto FirstEntity = AuthoredScene.CreateEntityWithUUID(*FirstEntityID, "Rebound cooked Blueprint entity");
		const auto SharedEntity = AuthoredScene.CreateEntityWithUUID(*SharedEntityID, "Unaffected shared Blueprint entity");
		PF_CHECK(Tests, FirstEntity && SharedEntity);
		if (!FirstEntity || !SharedEntity) return;
		BlueprintComponent FirstBinding{ *FirstBlueprintID, true };
		PF_CHECK(Tests, FirstBinding.SetFloatProperty("timer_a", 0.0f).has_value());
		BlueprintComponent SecondBinding{ *SecondBlueprintID, true };
		PF_CHECK(Tests, SecondBinding.SetFloatProperty("create_b", 0.0f).has_value());
		PF_CHECK(Tests, SecondBinding.SetFloatProperty("update_b", 0.0f).has_value());
		PF_CHECK(Tests, FirstEntity->SetBlueprint(FirstBinding).has_value());
		PF_CHECK(Tests, SharedEntity->SetBlueprint(FirstBinding).has_value());
		const auto SceneText = SceneSerializer::Serialize(AuthoredScene);
		PF_CHECK(Tests, SceneText.has_value());
		if (!SceneText) return;
		const auto Write = [&](std::string_view RelativePath, std::span<const std::byte> Bytes)
		{
			const std::filesystem::path Path = Root / RelativePath;
			std::ofstream Output(Path, std::ios::binary | std::ios::trunc);
			if (!Output) return false;
			Output.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
			return static_cast<bool>(Output);
		};
		const auto SceneBytes = std::as_bytes(std::span(SceneText->data(), SceneText->size()));
		PF_CHECK(Tests, Write("products/startup.scene", SceneBytes));
		const CookedAssetCompatibility Compatibility{ "test-target", "test-renderer", "test-runtime-abi" };
		const CookedAssetDigest SceneDigest = CookedAssetCatalog::ComputePayloadDigest(SceneBytes);
		CookedAssetEntry SceneEntry{ *SceneID, CookedAssetProductKind::Scene, {}, "products/startup.scene", 1,
			SceneBytes.size(), SceneDigest.Algorithm, SceneDigest.Value, {} };

		BlueprintProgramSource ScheduleSource;
		ScheduleSource.Constants = { 0.05f };
		ScheduleSource.ScalarPropertyIds = { "timer_a" };
		ScheduleSource.TimerNames = { "obsolete" };
		ScheduleSource.Instructions = {
			{ BlueprintOpcode::RequestTimerSelf, 0, 0, UUID(0x77, 1) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x77, 2) }
		};
		BlueprintProgramSource TimerSource;
		TimerSource.Constants = { 101.0f };
		TimerSource.ScalarPropertyIds = { "timer_a" };
		TimerSource.TimerNames = { "obsolete" };
		TimerSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x77, 3) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x77, 4) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x77, 5) }
		};
		const std::vector<BlueprintEventProgramSource> FirstEvents{
			{ BlueprintEventKind::OnCreate, ScheduleSource }, { BlueprintEventKind::OnTimer, TimerSource } };
		const auto FirstProgramBytes = SerializeBlueprintAsset(FirstEvents);
		PF_CHECK(Tests, FirstProgramBytes.has_value());
		if (!FirstProgramBytes) return;
		const auto FirstBytes = std::as_bytes(std::span(FirstProgramBytes->data(), FirstProgramBytes->size()));
		PF_CHECK(Tests, Write("products/first.pfbp", FirstBytes));
		const CookedAssetDigest FirstDigest = CookedAssetCatalog::ComputePayloadDigest(FirstBytes);
		CookedAssetEntry FirstEntry{ *FirstBlueprintID, CookedAssetProductKind::BlueprintProgram, {}, "products/first.pfbp",
			BlueprintAssetFormatVersion, FirstBytes.size(), FirstDigest.Algorithm, FirstDigest.Value, {} };

		BlueprintProgramSource SecondCreateSource;
		SecondCreateSource.Constants = { 202.0f };
		SecondCreateSource.ScalarPropertyIds = { "create_b", "update_b" };
		SecondCreateSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x77, 6) },
			{ BlueprintOpcode::WriteScalarProperty, 0, 0, UUID(0x77, 7) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x77, 8) }
		};
		BlueprintProgramSource SecondUpdateSource;
		SecondUpdateSource.Constants = { 303.0f };
		SecondUpdateSource.ScalarPropertyIds = { "create_b", "update_b" };
		SecondUpdateSource.Instructions = {
			{ BlueprintOpcode::PushConstant, 0, 0, UUID(0x77, 9) },
			{ BlueprintOpcode::WriteScalarProperty, 1, 0, UUID(0x77, 10) },
			{ BlueprintOpcode::Return, 0, 0, UUID(0x77, 11) }
		};
		const std::vector<BlueprintEventProgramSource> SecondEvents{
			{ BlueprintEventKind::OnCreate, SecondCreateSource }, { BlueprintEventKind::OnUpdate, SecondUpdateSource } };
		const auto SecondProgramBytes = SerializeBlueprintAsset(SecondEvents);
		PF_CHECK(Tests, SecondProgramBytes.has_value());
		if (!SecondProgramBytes) return;
		const auto SecondBytes = std::as_bytes(std::span(SecondProgramBytes->data(), SecondProgramBytes->size()));
		PF_CHECK(Tests, Write("products/second.pfbp", SecondBytes));
		const CookedAssetDigest SecondDigest = CookedAssetCatalog::ComputePayloadDigest(SecondBytes);
		CookedAssetEntry SecondEntry{ *SecondBlueprintID, CookedAssetProductKind::BlueprintProgram, {}, "products/second.pfbp",
			BlueprintAssetFormatVersion, SecondBytes.size(), SecondDigest.Algorithm, SecondDigest.Value, {} };
		const auto Manifest = CookedAssetCatalog::SerializeManifest(*ProjectID, *SceneID, Compatibility, {},
			{ std::move(SceneEntry), std::move(FirstEntry), std::move(SecondEntry) });
		PF_CHECK(Tests, Manifest.has_value());
		if (!Manifest) return;
		{
			std::ofstream Output(Root / CookedAssetCatalog::ManifestFileName, std::ios::binary | std::ios::trunc);
			Output.write(Manifest->data(), static_cast<std::streamsize>(Manifest->size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		auto Provider = CookedContentProvider::Open(Root, Compatibility);
		PF_CHECK(Tests, Provider.has_value());
		if (!Provider) return;
		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		PlayerSession Session(*Provider, RuntimeDescription);
		PF_CHECK(Tests, Session.Start().has_value() && Session.IsCookedSession());
		PF_CHECK(Tests, Session.Advance(Timestep(0.016)).has_value());
		auto ChangingEntity = Session.GetActiveScene()->FindEntity(*FirstEntityID);
		PF_CHECK(Tests, ChangingEntity.has_value());
		if (!ChangingEntity) return;
		PF_CHECK(Tests, ChangingEntity->SetBlueprint(SecondBinding).has_value());
		PF_CHECK(Tests, Session.Advance(Timestep(0.1)).has_value());
		// A newly reconciled Blueprint runs OnCreate at the boundary before normal frame work.
		// The following tick proves its OnUpdate and the unaffected actor's timer resume normally.
		PF_CHECK(Tests, Session.Advance(Timestep(0.016)).has_value());
		const auto ReboundEntity = Session.GetActiveScene()->FindEntity(*FirstEntityID);
		const auto SharedStillOnFirst = Session.GetActiveScene()->FindEntity(*SharedEntityID);
		PF_CHECK(Tests, ReboundEntity && SharedStillOnFirst);
		if (!ReboundEntity || !SharedStillOnFirst) return;
		const auto ReboundComponent = ReboundEntity->GetBlueprint();
		const auto SharedComponent = SharedStillOnFirst->GetBlueprint();
		const auto FindValue = [](const auto& Component, std::string_view Name)
		{
			return Component && Component->has_value()
				? (**Component).FindFloatProperty(Name).value_or(-9999.0f) : -9999.0f;
		};
		if (!ReboundComponent || !ReboundComponent->has_value() ||
			(**ReboundComponent).BlueprintAsset != *SecondBlueprintID || FindValue(ReboundComponent, "create_b") != 202.0f ||
			FindValue(ReboundComponent, "update_b") != 303.0f || FindValue(ReboundComponent, "timer_a") != -9999.0f ||
			!SharedComponent || !SharedComponent->has_value() || (**SharedComponent).BlueprintAsset != *FirstBlueprintID ||
			FindValue(SharedComponent, "timer_a") != 101.0f)
		{
			std::cerr << "Cooked Player Blueprint rebind: rebound_asset=" <<
				(ReboundComponent && ReboundComponent->has_value() ? (**ReboundComponent).BlueprintAsset.ToString() : "missing") <<
				" create_b=" << FindValue(ReboundComponent, "create_b") << " update_b=" << FindValue(ReboundComponent, "update_b") <<
				" timer_a=" << FindValue(ReboundComponent, "timer_a") << " shared_asset=" <<
				(SharedComponent && SharedComponent->has_value() ? (**SharedComponent).BlueprintAsset.ToString() : "missing") <<
				" shared_timer_a=" << FindValue(SharedComponent, "timer_a") << '\n';
			for (const BlueprintRuntimeTrace& Trace : Session.GetBlueprintTraces())
				std::cerr << "  trace entity=" << Trace.Handle.Target.GetUUID().ToString() << " asset=" <<
					Trace.Handle.Asset.ToString() << " event=" << static_cast<unsigned>(Trace.Event) << '\n';
		}
		PF_CHECK(Tests, ReboundComponent && ReboundComponent->has_value() && (**ReboundComponent).BlueprintAsset == *SecondBlueprintID &&
			(**ReboundComponent).FindFloatProperty("create_b") == 202.0f &&
			(**ReboundComponent).FindFloatProperty("update_b") == 303.0f &&
			!(**ReboundComponent).FindFloatProperty("timer_a"));
		PF_CHECK(Tests, SharedComponent && SharedComponent->has_value() && (**SharedComponent).BlueprintAsset == *FirstBlueprintID &&
			(**SharedComponent).FindFloatProperty("timer_a") == 101.0f);
		Session.Stop();
	}

	void TestSignalRelaySourceProjectRound(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto FixtureID = UUID::Generate();
		PF_CHECK(Tests, FixtureID.has_value());
		if (!FixtureID) return;
		std::error_code Error;
		const auto TemporaryRoot = std::filesystem::canonical(std::filesystem::temp_directory_path(Error), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto FixtureRoot = TemporaryRoot / ("PulseForge Signal Relay Source " + FixtureID->ToString());
		struct FixtureCleanup final
		{
			std::filesystem::path Path;
			~FixtureCleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
		} Cleanup{ FixtureRoot };
		std::filesystem::create_directories(FixtureRoot.parent_path(), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		std::filesystem::copy(
			std::filesystem::path(PULSEFORGE_TEST_SOURCE_DIR) / "Samples" / "SignalRelay",
			FixtureRoot, std::filesystem::copy_options::recursive, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const std::filesystem::path ProjectFile = FixtureRoot / "SignalRelay.pfproj";
		auto Project = Project::Open(ProjectFile);
		PF_CHECK(Tests, Project.has_value());
		if (!Project) return;

		GameplayInputService GameplayInput;
		auto InputMap = LoadProjectGameplayActionMap(Project->GetRootPath());
		PF_CHECK(Tests, InputMap.has_value());
		if (!InputMap) return;
		PF_CHECK(Tests, GameplayInput.SetActionMap(std::move(*InputMap)).has_value());

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		ScriptObservationBuffer ScriptObservations;
		SceneRuntimeServices RuntimeServices{
			.GameplayInput = &GameplayInput,
			.ScriptObserver = { &ScriptObservations, StoreScriptObservation }
		};
		PlayerSession Session(ProjectFile, RuntimeDescription, RuntimeServices);
		auto Started = Session.Start();
		if (!Started) std::cerr << "SignalRelay start error: " << Started.error().Message << '\n';
		for (size_t Index = 0; Index < ScriptObservations.Count; ++Index)
		{
			const ScriptRuntimeObservation& Observation = ScriptObservations.Events[Index];
			if (Observation.Kind == ScriptRuntimeObservationKind::Diagnostic)
				std::cerr << "SignalRelay script diagnostic entity=" << Observation.Entity.ToString() << " asset=" <<
					Observation.ScriptAsset.ToString() << " code=" << static_cast<unsigned>(Observation.Diagnostic) << '\n';
		}
		PF_CHECK(Tests, Started.has_value());
		if (!Session.IsRunning()) return;

		const auto PlayerID = UUID::Parse("a7110000-0000-4000-8000-000000000013");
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
		PF_CHECK(Tests, PlayerID.has_value());
		PF_CHECK(Tests, ModuleCount() == 2);
		if (!PlayerID || !Session.GetActiveScene()) return;
		auto Player = Session.GetActiveScene()->FindEntity(*PlayerID);
		PF_CHECK(Tests, Player.has_value());
		if (!Player) return;
		const auto BeaconID = UUID::Parse("a7110000-0000-4000-8000-000000000019");
		PF_CHECK(Tests, BeaconID.has_value());
		if (!BeaconID) return;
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
		const auto FindHudText = [&Session](std::string_view ElementText) -> std::string
		{
			const auto Element = UUID::Parse(ElementText);
			if (!Element) return {};
			for (const RuntimeUIDrawCommand& Command : Session.GetRuntimeUIDrawCommands())
				if (Command.Element == *Element) return Command.Text;
			return {};
		};

		const auto InitialBeaconTransform = Beacon->GetTransform();
		PF_CHECK(Tests, InitialBeaconTransform && std::abs(InitialBeaconTransform->Translation.y - 2.4f) < 0.001f);
		PF_CHECK(Tests, AdvanceFrame());
		for (uint32_t Frame = 0; Frame < 30; ++Frame) PF_CHECK(Tests, AdvanceFrame());
		const auto BobbedBeaconTransform = Beacon->GetTransform();
		PF_CHECK(Tests, BobbedBeaconTransform && InitialBeaconTransform &&
			std::abs(BobbedBeaconTransform->Translation.x - InitialBeaconTransform->Translation.x) < 0.001f &&
			std::abs(BobbedBeaconTransform->Translation.z - InitialBeaconTransform->Translation.z) < 0.001f &&
			BobbedBeaconTransform->Translation.y > InitialBeaconTransform->Translation.y + 0.05f);
		PF_CHECK(Tests, ModuleCount() == 2);
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  1 / 2    SCORE 050");
		PF_CHECK(Tests, Audio->GetEngine().GetMemoryStats().LivePlaybackCount > 0 &&
			Audio->GetEngine().GetMemoryStats().RetainedClipCount == 1);

		const InputControl MoveRight{ InputDevice::Keyboard, static_cast<uint16_t>(InputKey::D) };
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = MoveRight, .Window = 1 }));
		for (uint32_t Frame = 0; Frame < 75; ++Frame) PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = MoveRight, .Window = 1 }));
		PF_CHECK(Tests, AdvanceFrame());
		const auto SecondModulePosition = Player->GetTransform();
		PF_CHECK(Tests, SecondModulePosition && std::abs(SecondModulePosition->Translation.x - 2.0f) < 0.01f);
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  2 / 2    SCORE 100");
		PF_CHECK(Tests, Audio->GetEngine().GetMemoryStats().LivePlaybackCount > 0 &&
			Audio->GetEngine().GetMemoryStats().RetainedClipCount == 1);

		const InputControl MoveUp{ InputDevice::Keyboard, static_cast<uint16_t>(InputKey::W) };
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = MoveUp, .Window = 1 }));
		for (uint32_t Frame = 0; Frame < 30; ++Frame) PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = MoveUp, .Window = 1 }));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, SendKey(InputKey::Space));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"SIGNAL RESTORED  -  FINAL SCORE 200  -  PRESS R");

		PF_CHECK(Tests, SendKey(InputKey::R));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000042") == "POWER MODULES  0 / 2    SCORE 000");
		PF_CHECK(Tests, Session.Advance(Timestep(181.0)).has_value());
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"TIME EXPIRED  -  FINAL SCORE 000  -  PRESS R");
		PF_CHECK(Tests, SendKey(InputKey::R));
		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText("a7120000-0000-4000-8000-000000000043") ==
			"Restore both modules, then reach the red relay.");
		const auto RestartedPosition = Player->GetTransform();
		PF_CHECK(Tests, RestartedPosition && RestartedPosition->Translation == glm::vec3(-3.0f, 0.55f, 0.0f));
		Session.Stop();
	}

	void TestPatternRelaySourceProjectRound(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto FixtureID = UUID::Generate();
		PF_CHECK(Tests, FixtureID.has_value());
		if (!FixtureID) return;
		std::error_code Error;
		const auto TemporaryRoot = std::filesystem::canonical(std::filesystem::temp_directory_path(Error), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto FixtureRoot = TemporaryRoot / ("PulseForge Pattern Relay Source " + FixtureID->ToString());
		struct FixtureCleanup final
		{
			std::filesystem::path Path;
			~FixtureCleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
		} Cleanup{ FixtureRoot };
		std::filesystem::create_directories(FixtureRoot.parent_path(), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		std::filesystem::copy(
			std::filesystem::path(PULSEFORGE_TEST_SOURCE_DIR) / "Samples" / "PatternRelay",
			FixtureRoot, std::filesystem::copy_options::recursive, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const std::filesystem::path ProjectFile = FixtureRoot / "PatternRelay.pfproj";
		auto Project = Project::Open(ProjectFile);
		PF_CHECK(Tests, Project.has_value());
		if (!Project) return;

		GameplayInputService GameplayInput;
		auto InputMap = LoadProjectGameplayActionMap(Project->GetRootPath());
		PF_CHECK(Tests, InputMap.has_value());
		if (!InputMap) return;
		PF_CHECK(Tests, GameplayInput.SetActionMap(std::move(*InputMap)).has_value());

		SceneRuntimeDesc RuntimeDescription;
		RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
		SceneRuntimeServices RuntimeServices{ .GameplayInput = &GameplayInput };
		PlayerSession Session(ProjectFile, RuntimeDescription, RuntimeServices);
		const auto Started = Session.Start();
		if (!Started) std::cerr << "PatternRelay start error: " << Started.error().Message << '\n';
		PF_CHECK(Tests, Started.has_value());
		if (!Session.IsRunning()) return;

		InputRoutingState Routing;
		Routing.FocusedWindow = 1;
		Routing.Contexts[0] = { InputContext::Gameplay, InputDeviceMask::Keyboard, 1, true };
		Routing.ContextCount = 1;
		const auto AdvanceFrame = [&](double DeltaTime = 1.0 / 60.0)
		{
			GameplayInput.PublishFrame(Routing);
			if (!Session.Advance(Timestep(DeltaTime))) return false;
			return Session.RefreshRuntimeUIPresentation({ .LogicalSize = { 1280.0f, 720.0f },
				.FramebufferWidth = 1280, .FramebufferHeight = 720 }).has_value();
		};
		const auto SendKey = [&](InputKey Key)
		{
			const InputControl Control{ InputDevice::Keyboard, static_cast<uint16_t>(Key) };
			return GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = Control, .Window = 1 }) &&
				AdvanceFrame() && GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = Control, .Window = 1 }) &&
				AdvanceFrame();
		};
		const auto FindHudText = [&Session](std::string_view ElementText) -> std::string
		{
			const auto Element = UUID::Parse(ElementText);
			if (!Element) return {};
			for (const RuntimeUIDrawCommand& Command : Session.GetRuntimeUIDrawCommands())
				if (Command.Element == *Element) return Command.Text;
			return {};
		};
		constexpr std::string_view PromptID = "a7220000-0000-4000-8000-000000000041";
		constexpr std::string_view DetailID = "a7220000-0000-4000-8000-000000000042";
		constexpr std::string_view InputID = "a7220000-0000-4000-8000-000000000043";
		constexpr std::string_view ScoreID = "a7220000-0000-4000-8000-000000000044";

		PF_CHECK(Tests, AdvanceFrame());
		PF_CHECK(Tests, FindHudText(PromptID) == "WATCH THE SEQUENCE");
		PF_CHECK(Tests, FindHudText(DetailID) == "1   -   3   -   2");
		PF_CHECK(Tests, FindHudText(ScoreID).find("ROUND 1 / 3     TIME 12.0     SCORE 000     STREAK 0") == 0);
		PF_CHECK(Tests, AdvanceFrame(3.1));
		PF_CHECK(Tests, FindHudText(PromptID) == "REPEAT IT");
		PF_CHECK(Tests, FindHudText(InputID) == "INPUT  _  _  _  _  _");
		PF_CHECK(Tests, SendKey(InputKey::Digit2)); // The opening sequence starts at pad 1.
		PF_CHECK(Tests, FindHudText(PromptID) == "SIGNAL LOST");
		PF_CHECK(Tests, FindHudText(ScoreID).find("SCORE 000     STREAK 0") != std::string::npos);

		PF_CHECK(Tests, SendKey(InputKey::R));
		PF_CHECK(Tests, FindHudText(PromptID) == "WATCH THE SEQUENCE");
		PF_CHECK(Tests, FindHudText(ScoreID).find("ROUND 1 / 3     TIME 12.0     SCORE 000     STREAK 0") == 0);
		PF_CHECK(Tests, AdvanceFrame(12.1));
		PF_CHECK(Tests, FindHudText(PromptID) == "SIGNAL LOST");
		PF_CHECK(Tests, FindHudText(DetailID) == "PRESS R TO TRY AGAIN");

		PF_CHECK(Tests, SendKey(InputKey::R));
		constexpr std::array<std::array<InputKey, 5>, 3> SequenceKeys{{
			{ InputKey::Digit1, InputKey::Digit3, InputKey::Digit2, InputKey::Space, InputKey::Space },
			{ InputKey::Digit4, InputKey::Digit2, InputKey::Digit1, InputKey::Digit3, InputKey::Space },
			{ InputKey::Digit2, InputKey::Digit4, InputKey::Digit1, InputKey::Digit3, InputKey::Digit2 }
		}};
		constexpr std::array<size_t, 3> SequenceLengths{ 3, 4, 5 };
		constexpr std::array<std::array<int, 5>, 3> ExpectedScores{{
			{ 10, 20, 130, 0, 0 }, { 140, 150, 160, 270, 0 }, { 280, 290, 300, 310, 420 } }};
		constexpr std::array<std::string_view, 3> ScoreStates{
			"SCORE 130     STREAK 1", "SCORE 270     STREAK 2", "SCORE 420     STREAK 3" };
		for (size_t Round = 0; Round < SequenceKeys.size(); ++Round)
		{
			PF_CHECK(Tests, AdvanceFrame(3.1));
			PF_CHECK(Tests, FindHudText(PromptID) == "REPEAT IT");
			for (size_t Pad = 0; Pad < SequenceLengths[Round]; ++Pad)
			{
				PF_CHECK(Tests, SendKey(SequenceKeys[Round][Pad]));
				std::string ExpectedScoreDigits = std::to_string(ExpectedScores[Round][Pad]);
				ExpectedScoreDigits.insert(ExpectedScoreDigits.begin(), 3 - ExpectedScoreDigits.size(), '0');
				const size_t RoundCompleted = Pad + 1 == SequenceLengths[Round] ? 1u : 0u;
				const std::string ExpectedPadScore = "SCORE " + ExpectedScoreDigits + "     STREAK " +
					std::to_string(Round + RoundCompleted);
				PF_CHECK(Tests, FindHudText(ScoreID).find(ExpectedPadScore) != std::string::npos);
			}
			PF_CHECK(Tests, FindHudText(ScoreID).find(ScoreStates[Round]) != std::string::npos);
			if (Round + 1 < SequenceKeys.size())
			{
				const std::string ExpectedRound = "ROUND " + std::to_string(Round + 2) + " / 3     TIME 12.0";
				PF_CHECK(Tests, FindHudText(ScoreID).find(ExpectedRound) == 0);
				PF_CHECK(Tests, FindHudText(PromptID) == "WATCH THE SEQUENCE");
			}
		}
		PF_CHECK(Tests, FindHudText(PromptID) == "PATTERN MASTER");
		PF_CHECK(Tests, FindHudText(DetailID) == "THREE ROUNDS COMPLETE");
		PF_CHECK(Tests, FindHudText(ScoreID).find("SCORE 420     STREAK 3") != std::string::npos);
		Session.Stop();
	}
} // namespace

void RunPlayerSessionTests(TestRunner& Tests)
{
	TestPlayerSessionLifecycleAndTransitions(Tests);
	TestSourcePlayerReconcilesBlueprintBindings(Tests);
	TestSourcePlayerRejectsStaleBlueprintGraphPair(Tests);
	TestCookedPlayerSessionDoesNotOpenSourceProject(Tests);
	TestCookedPlayerReconcilesLiveBlueprintBindingAndRetiresTimer(Tests);
	TestSignalRelaySourceProjectRound(Tests);
	TestPatternRelaySourceProjectRound(Tests);
}

void RunSignalRelaySourceProjectTests(TestRunner& Tests)
{
	TestSignalRelaySourceProjectRound(Tests);
}

void RunPatternRelaySourceProjectTests(TestRunner& Tests)
{
	TestPatternRelaySourceProjectRound(Tests);
}
