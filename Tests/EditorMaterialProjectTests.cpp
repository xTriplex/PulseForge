#include "TestEditorSupport.h"
#include "EditorGraphDocumentEditorTestAccess.h"
#include "Editor/EditorMaterialDraftController.h"
#include "Editor/EditorMaterialGraphAdapter.h"
#include "Editor/EditorMaterialPreviewPublication.h"
#include "Editor/EditorMaterialPreviewService.h"
#include "Editor/EditorAssetSelector.h"
#include "Editor/EditorMaterialDetailsPanel.h"
#include "Editor/EditorMaterialDocumentEditor.h"
#include "Editor/EditorStyle.h"
#include "Assets/AssetCookService.h"
#include "Assets/AssetDependencyCatalog.h"
#include "Assets/MaterialAssetService.h"
#include "Assets/CookedAssetCatalog.h"
#include "Assets/AssetMetadata.h"
#include "Assets/MaterialAssetCache.h"
#include "Runtime/CookedContentProvider.h"
#include "Runtime/PlayerSession.h"
#include "Scene/Components/MeshRendererComponent.h"
#include "Scene/SceneSerializer.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <thread>
#include "../PulseForge/Vendor/imgui/imgui_internal.h"

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#endif

namespace
{
	using namespace std::chrono_literals;

	class MaterialPreviewWorkGate final
	{
	public:
		void EnterAndWait()
		{
			std::unique_lock Lock(m_Mutex);
			m_Entered = true;
			m_Changed.notify_all();
			m_Changed.wait(Lock, [this] { return m_Released; });
		}

		bool WaitUntilEntered()
		{
			std::unique_lock Lock(m_Mutex);
			return m_Changed.wait_for(Lock, 5s, [this] { return m_Entered; });
		}

		void Release()
		{
			{
				std::lock_guard Lock(m_Mutex);
				m_Released = true;
			}
			m_Changed.notify_all();
		}

		~MaterialPreviewWorkGate() { Release(); }

	private:
		std::mutex m_Mutex;
		std::condition_variable m_Changed;
		bool m_Entered = false;
		bool m_Released = false;
	};

	bool WaitForMaterialPreviewStatus(const PulseForge::AssetPreparationService::Subscription& Subscription,
		PulseForge::AssetPreparationStatus Status)
	{
		const auto Deadline = std::chrono::steady_clock::now() + 5s;
		while (std::chrono::steady_clock::now() < Deadline)
		{
			if (Subscription.Poll().Status == Status) return true;
			std::this_thread::yield();
		}
		return Subscription.Poll().Status == Status;
	}

	void TestMaterialPreviewCompletedBudget(TestRunner& Tests)
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		auto MakeCode = [](std::string Recipe)
		{
			auto Code = std::make_shared<MaterialGraphCompiledCode>();
			Code->RecipeFingerprint = std::move(Recipe);
			Code->SpirV.resize(256);
			return Code;
		};
		const auto FirstCode = MakeCode("preview-a");
		const auto NextCode = MakeCode("preview-b");
		const size_t Bytes = FirstCode->GetRetainedCapacityBytes();
		const size_t NextBytes = NextCode->GetRetainedCapacityBytes();
		const size_t CompletedLimit = (std::max)(Bytes, NextBytes);
		PF_CHECK(Tests, Bytes + NextBytes > CompletedLimit);

		for (const bool KeepOldSubscription : { true, false })
		{
			MaterialPreviewWorkGate NextGate;
			std::atomic_size_t ProcessorCalls = 0;
			AssetPreparationService Service({ .MaximumWorkers = 1, .MaximumCompletedPayloadBytes = CompletedLimit });
			MaterialGraphCompiledCodeCache Cache({ .MaximumEntries = 2, .MaximumRetainedCapacityBytes = CompletedLimit * 3 });
			EditorMaterialPreviewCompileState First, Shared, Next;
			EditorMaterialPreviewPublication FirstFrame, NextFrame;
			std::shared_ptr<const MaterialGraphCompiledCode> FirstLease, SharedLease, NextLease;
			std::string Error;
			const PulseForge::UUID Project(0x1, 0x2);
			const auto Submit = [&](std::shared_ptr<const MaterialGraphCompiledCode> Code, MaterialPreviewWorkGate* Gate = nullptr)
			{
				auto Identity = MakeEditorMaterialPreviewCompileRequestIdentity(Project, 1, Code->RecipeFingerprint);
				return Service.Request(std::move(Identity), AssetPreparationPriority::Interactive, 1,
					[Code = std::move(Code), Gate, &ProcessorCalls](std::stop_token)
					{
						++ProcessorCalls;
						if (Gate) Gate->EnterAndWait();
						return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
							MakeAssetPreparationValue(Code, Code->GetRetainedCapacityBytes()));
					});
			};
			auto FirstSub = Submit(FirstCode);
			auto SharedSub = Submit(FirstCode);
			PF_CHECK(Tests, FirstSub && SharedSub);
			if (!FirstSub || !SharedSub) return;
			PF_CHECK(Tests, First.Request(1) && Shared.Request(1) && Next.Request(2));
			PF_CHECK(Tests, WaitForMaterialPreviewStatus(*FirstSub, AssetPreparationStatus::CpuReady));
			if (KeepOldSubscription)
			{
				// Reproduce the old adoption: consume the code without releasing the subscription.
				using Payload = AssetPreparationValue<std::shared_ptr<const MaterialGraphCompiledCode>>;
				const auto Completed = std::dynamic_pointer_cast<const Payload>(FirstSub->Poll().CpuPayload);
				PF_CHECK(Tests, Completed && First.Complete(1, true));
				if (!Completed) return;
				FirstLease = Completed->Get();
				SharedSub->Cancel();
				PF_CHECK(Tests, Service.GetStats().CompletedRetainedPayloadBytes == Bytes);
			}
			else
			{
				PollEditorMaterialPreviewCompile(*FirstSub, First, 1, "preview-a", Cache, FirstLease, Error);
				PF_CHECK(Tests, !*FirstSub && Service.GetStats().CompletedRetainedPayloadBytes == Bytes);
				PollEditorMaterialPreviewCompile(*SharedSub, Shared, 1, "preview-a", Cache, SharedLease, Error);
				PF_CHECK(Tests, Shared.IsCurrent(1) && SharedLease == FirstLease && !*SharedSub);
			}
			PF_CHECK(Tests, First.IsCurrent(1) && FirstLease == FirstCode);
			PF_CHECK(Tests, FirstFrame.PublishCandidate(1, 1, 1, 1, 1, true, true, 1));

			auto NextSub = Submit(NextCode, &NextGate);
			PF_CHECK(Tests, NextSub.has_value());
			if (!NextSub) return;
			PF_CHECK(Tests, NextGate.WaitUntilEntered());
			NextGate.Release();
			if (KeepOldSubscription)
			{
				const auto Deadline = std::chrono::steady_clock::now() + 50ms;
				while (std::chrono::steady_clock::now() < Deadline &&
					NextSub->Poll().Status == AssetPreparationStatus::Processing)
					std::this_thread::yield();
				PF_CHECK(Tests, NextSub->Poll().Status == AssetPreparationStatus::Processing &&
					Service.GetStats().CompletedRetainedPayloadBytes == Bytes);
				FirstSub->Cancel();
				// Transfer the first lease to the cache for the common admission-pressure checks below.
				PF_CHECK(Tests, Cache.Adopt(FirstLease).has_value());
			}
			PF_CHECK(Tests, WaitForMaterialPreviewStatus(*NextSub, AssetPreparationStatus::CpuReady));
			PollEditorMaterialPreviewCompile(*NextSub, Next, 2, "preview-b", Cache, NextLease, Error);
			PF_CHECK(Tests, Next.IsCurrent(2) && NextLease == NextCode && !*NextSub && Error.empty());
			PF_CHECK(Tests, NextFrame.PublishCandidate(2, 1, 1, 1, 1, true, true, 1));
			PF_CHECK(Tests, FirstFrame.IsCurrent(1, 1) && NextFrame.IsCurrent(2, 1) && ProcessorCalls == 2);
			const auto Stats = Cache.GetStats();
			PF_CHECK(Tests, Service.GetStats().CompletedRetainedPayloadBytes == 0 &&
				Stats.Entries == 2 && Stats.ActiveLeaseEntries == 2 &&
				Stats.RetainedCapacityBytes >= Bytes + NextBytes && Stats.RetainedCapacityBytes <= CompletedLimit * 3);
			auto ExcessSub = Submit(MakeCode("preview-c"));
			PF_CHECK(Tests, ExcessSub && Next.Request(3));
			if (!ExcessSub) return;
			PF_CHECK(Tests, WaitForMaterialPreviewStatus(*ExcessSub, AssetPreparationStatus::CpuReady));
			std::shared_ptr<const MaterialGraphCompiledCode> ExcessLease;
			PollEditorMaterialPreviewCompile(*ExcessSub, Next, 3, "preview-c", Cache, ExcessLease, Error);
			PF_CHECK(Tests, !ExcessLease && !*ExcessSub && Next.HasFailed(3) && !Error.empty() &&
				NextFrame.IsCurrent(2, 1) && Service.GetStats().CompletedRetainedPayloadBytes == 0 &&
				Cache.GetStats().RetainedCapacityBytes == Stats.RetainedCapacityBytes);
		}
	}

	void TestMaterialPreviewRequestScheduling(TestRunner& Tests)
	{
		using namespace PulseForge;
		AssetPreparationService Service({ .MaximumWorkers = 1, .MaximumOutstandingJobs = 3,
			.MaximumSubscribers = 8, .MaximumReservedWorkingBytes = 64, .MaximumCompletedPayloadBytes = 64 });
		const PulseForge::UUID ProjectA(0x100, 0x201);
		const PulseForge::UUID ProjectB(0x100, 0x202);
		const auto IdentityA = PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectA, 7, "recipe-a");
		const auto SameRecipeOtherDocument = PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(
			ProjectA, 7, "recipe-a");
		PF_CHECK(Tests, IdentityA == SameRecipeOtherDocument);

		MaterialPreviewWorkGate SharedGate;
		std::atomic_size_t SharedProcessorCalls = 0;
		PulseForgeEditor::EditorMaterialPreviewCompileState FirstDocumentState;
		PulseForgeEditor::EditorMaterialPreviewCompileState SecondDocumentState;
		PF_CHECK(Tests, FirstDocumentState.Request(101) && SecondDocumentState.Request(101));
		auto FirstDocument = Service.Request(IdentityA, AssetPreparationPriority::Interactive, 8,
			[&](std::stop_token)
			{
				++SharedProcessorCalls;
				SharedGate.EnterAndWait();
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 0xabc }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, FirstDocument.has_value());
		if (!FirstDocument) return;
		PF_CHECK(Tests, SharedGate.WaitUntilEntered());
		auto SecondDocument = Service.Request(SameRecipeOtherDocument, AssetPreparationPriority::Interactive, 8,
			[&](std::stop_token)
			{
				++SharedProcessorCalls;
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 0xdef }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, SecondDocument.has_value());
		if (!SecondDocument) return;
		FirstDocument->Cancel();
		PF_CHECK(Tests, FirstDocument->Poll().Status == AssetPreparationStatus::Cancelled);
		PF_CHECK(Tests, FirstDocumentState.Request(102)); // A rapid edit supersedes this document's earlier recipe.
		SharedGate.Release();
		PF_CHECK(Tests, WaitForMaterialPreviewStatus(*SecondDocument, AssetPreparationStatus::CpuReady));
		const auto SharedResult = SecondDocument->Poll();
		PF_CHECK(Tests, SharedResult.CpuPayload && SharedProcessorCalls.load() == 1);
		PF_CHECK(Tests, !FirstDocumentState.Complete(101, true) && SecondDocumentState.Complete(101, true));
		const auto SharedStats = Service.GetStats();
		PF_CHECK(Tests, SharedStats.HighWaterActiveJobs == 1 && SharedStats.HighWaterSubscribers >= 2);
		SecondDocument->Cancel();

		// Superseding a held compile cancels its subscription without joining the worker. A newer recipe is
		// admitted through the same bounded service, and the old late result cannot complete current state.
		MaterialPreviewWorkGate StaleGate;
		std::atomic_size_t RapidEditCalls = 0;
		PulseForgeEditor::EditorMaterialPreviewCompileState RapidEditState;
		PF_CHECK(Tests, RapidEditState.Request(201));
		auto StaleRequest = Service.Request(
			PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectA, 7, "recipe-stale"),
			AssetPreparationPriority::Interactive, 8,
			[&](std::stop_token)
			{
				++RapidEditCalls;
				StaleGate.EnterAndWait();
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 1 }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, StaleRequest.has_value());
		if (!StaleRequest) return;
		PF_CHECK(Tests, StaleGate.WaitUntilEntered());
		PF_CHECK(Tests, RapidEditState.Request(202));
		StaleRequest->Cancel();
		auto CurrentRequest = Service.Request(
			PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectA, 7, "recipe-current"),
			AssetPreparationPriority::Interactive, 8,
			[&](std::stop_token)
			{
				++RapidEditCalls;
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 2 }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, CurrentRequest.has_value());
		if (!CurrentRequest) return;
		StaleGate.Release();
		PF_CHECK(Tests, WaitForMaterialPreviewStatus(*CurrentRequest, AssetPreparationStatus::CpuReady));
		PF_CHECK(Tests, StaleRequest->Poll().Status == AssetPreparationStatus::Cancelled &&
			!RapidEditState.Complete(201, true) && RapidEditState.Complete(202, true) && RapidEditState.IsCurrent(202) &&
			RapidEditCalls.load() == 2);
		CurrentRequest->Cancel();

		// A project asset-generation change and another project are distinct scopes even with identical recipe text.
		const auto NewGeneration = PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectA, 8, "recipe-shared");
		const auto NewProject = PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectB, 7, "recipe-shared");
		PF_CHECK(Tests, NewGeneration != IdentityA && NewProject != NewGeneration);
		MaterialPreviewWorkGate ProjectGate;
		std::atomic_size_t ProjectProcessorCalls = 0;
		auto ProjectGenerationRequest = Service.Request(NewGeneration, AssetPreparationPriority::Interactive, 8,
			[&](std::stop_token)
			{
				++ProjectProcessorCalls;
				ProjectGate.EnterAndWait();
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 3 }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, ProjectGenerationRequest.has_value());
		if (!ProjectGenerationRequest) return;
		PF_CHECK(Tests, ProjectGate.WaitUntilEntered());
		auto OtherProjectRequest = Service.Request(NewProject, AssetPreparationPriority::Interactive, 8,
			[&](std::stop_token)
			{
				++ProjectProcessorCalls;
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 4 }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, OtherProjectRequest.has_value());
		if (!OtherProjectRequest) return;
		auto ThirdQueued = Service.Request(
			PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectB, 7, "recipe-third"),
			AssetPreparationPriority::Normal, 8, [&](std::stop_token)
			{
				++ProjectProcessorCalls;
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 5 }, sizeof(uint64_t)));
			});
		auto BeyondQueue = Service.Request(
			PulseForgeEditor::MakeEditorMaterialPreviewCompileRequestIdentity(ProjectB, 7, "recipe-overflow"),
			AssetPreparationPriority::Normal, 8, [](std::stop_token)
			{
				return std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>(
					MakeAssetPreparationValue(uint64_t{ 6 }, sizeof(uint64_t)));
			});
		PF_CHECK(Tests, ThirdQueued.has_value() && !BeyondQueue &&
			BeyondQueue.error().Code == AssetPreparationErrorCode::QueueFull);
		const auto BoundedStats = Service.GetStats();
		PF_CHECK(Tests, BoundedStats.ActiveJobs <= 1 && BoundedStats.HighWaterActiveJobs <= 1 &&
			BoundedStats.HighWaterOutstandingJobs <= 3);
		ProjectGate.Release();
		const bool FirstProjectReady = WaitForMaterialPreviewStatus(*ProjectGenerationRequest, AssetPreparationStatus::CpuReady);
		const bool SecondProjectReady = WaitForMaterialPreviewStatus(*OtherProjectRequest, AssetPreparationStatus::CpuReady);
		const bool ThirdProjectReady = ThirdQueued && WaitForMaterialPreviewStatus(*ThirdQueued, AssetPreparationStatus::CpuReady);
		if (!FirstProjectReady || !SecondProjectReady || !ThirdProjectReady || ProjectProcessorCalls.load() != 3)
			std::cerr << "Material preview scheduling statuses: " << static_cast<int>(ProjectGenerationRequest->Poll().Status) << ", "
				<< static_cast<int>(OtherProjectRequest->Poll().Status) << ", "
				<< (ThirdQueued ? static_cast<int>(ThirdQueued->Poll().Status) : -1) << ", calls=" << ProjectProcessorCalls.load() << "\n";
		PF_CHECK(Tests, FirstProjectReady && SecondProjectReady && ThirdProjectReady && ProjectProcessorCalls.load() == 3);
		ProjectGenerationRequest->Cancel();
		OtherProjectRequest->Cancel();
		if (ThirdQueued) ThirdQueued->Cancel();
		Service.Shutdown();
	}

	std::string MaterialGraphTestClipboard;

	const char* GetMaterialGraphTestClipboard(ImGuiContext*)
	{
		return MaterialGraphTestClipboard.c_str();
	}

	void SetMaterialGraphTestClipboard(ImGuiContext*, const char* Text)
	{
		MaterialGraphTestClipboard = Text ? Text : "";
	}

	void TestSavedMaterialGraphAdapterRoundTrip(TestRunner& Tests)
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		using PFUUID = PulseForge::UUID;
		MaterialGraphSource Source;
		Source.GraphID = PFUUID(0x1234, 0x5678);
		const auto AddNode = [&Source](uint64_t Low, MaterialGraphNodeKind Kind, double X, double Y)
		{
			MaterialGraphNode Node;
			Node.ID = PFUUID(0, Low);
			Node.Kind = Kind;
			Node.X = X;
			Node.Y = Y;
			Source.Nodes.push_back(std::move(Node));
			return Source.Nodes.back().ID;
		};
		const PFUUID FloatConstant = AddNode(1, MaterialGraphNodeKind::FloatConstant, 11.25, 22.5);
		Source.Nodes.back().Value = 0.375f;
		const PFUUID ColorConstant = AddNode(2, MaterialGraphNodeKind::ColorConstant, 33.5, 44.75);
		Source.Nodes.back().Color = { 0.125f, 0.5f, 0.875f };
		const PFUUID Parameter = AddNode(3, MaterialGraphNodeKind::FloatParameter, 55.0, 66.0);
		Source.Nodes.back().Value = 0.625f;
		Source.Nodes.back().ParameterName = "SurfaceRoughness";
		const PFUUID Add = AddNode(4, MaterialGraphNodeKind::Add, 77.0, 88.0);
		const PFUUID Multiply = AddNode(5, MaterialGraphNodeKind::Multiply, 99.0, 110.0);
		const PFUUID Reroute = AddNode(6, MaterialGraphNodeKind::Reroute, 121.0, 132.0);
		const PFUUID UV = AddNode(7, MaterialGraphNodeKind::UV0, 143.0, 154.0);
		const PFUUID Texture = AddNode(8, MaterialGraphNodeKind::BaseColorTextureSample, 165.0, 176.0);
		const PFUUID Output = AddNode(9, MaterialGraphNodeKind::PbrOutput, 187.0, 198.0);
		const auto Connect = [&Source](uint64_t Low, PFUUID From, PFUUID To, uint8_t Slot)
			{ Source.Connections.push_back({ PFUUID(1, Low), From, To, Slot }); };
		Connect(1, FloatConstant, Add, 0);
		Connect(2, Parameter, Add, 1);
		Connect(3, Add, Multiply, 0);
		Connect(4, FloatConstant, Multiply, 1);
		Connect(5, Multiply, Reroute, 0);
		Connect(6, Reroute, Output, 1);
		Connect(7, Parameter, Output, 2);
		Connect(8, UV, Texture, 0);
		Connect(9, Texture, Output, 0);

		const auto Valid = ValidateMaterialGraphSource(Source);
		PF_CHECK(Tests, Valid.IsValid());
		const auto Graph = ToEditorMaterialGraph(Source);
		PF_CHECK(Tests, Graph.has_value());
		if (!Graph) return;
		PF_CHECK(Tests, Graph->ID == Source.GraphID && Graph->Nodes.size() == 9 && Graph->Connections.size() == 9);
		for (const auto& Node : Source.Nodes)
		{
			const auto Adapted = std::find_if(Graph->Nodes.begin(), Graph->Nodes.end(),
				[&Node](const auto& Candidate) { return Candidate.ID == Node.ID; });
			PF_CHECK(Tests, Adapted != Graph->Nodes.end());
			if (Adapted != Graph->Nodes.end()) PF_CHECK(Tests, Adapted->X == Node.X && Adapted->Y == Node.Y);
		}
		const auto AdaptedUV = std::find_if(Graph->Nodes.begin(), Graph->Nodes.end(),
			[UV](const auto& Node) { return Node.ID == UV; });
		PF_CHECK(Tests, AdaptedUV != Graph->Nodes.end());
		if (AdaptedUV != Graph->Nodes.end())
			PF_CHECK(Tests, AdaptedUV->Pins.size() == 1 && AdaptedUV->Pins[0].Type == EditorGraphPinType::UV &&
				AdaptedUV->Pins[0].ID == GetMaterialGraphPinID(UV, true, 0));
		const auto AdaptedOutput = std::find_if(Graph->Nodes.begin(), Graph->Nodes.end(),
			[Output](const auto& Node) { return Node.ID == Output; });
		PF_CHECK(Tests, AdaptedOutput != Graph->Nodes.end());
		if (AdaptedOutput != Graph->Nodes.end())
			PF_CHECK(Tests, AdaptedOutput->Pins.size() == 3 && AdaptedOutput->Pins[0].Key == "baseColor" &&
				AdaptedOutput->Pins[1].Key == "metallic" && AdaptedOutput->Pins[2].Key == "roughness" &&
				AdaptedOutput->Pins[0].ID != AdaptedOutput->Pins[1].ID &&
				AdaptedOutput->Pins[1].ID != AdaptedOutput->Pins[2].ID);
		const auto RoundTrip = FromEditorMaterialGraph(*Graph);
		PF_CHECK(Tests, RoundTrip && *RoundTrip == Source);
		if (RoundTrip)
		{
			const auto Bytes = SerializeMaterialGraphSource(*RoundTrip);
			const auto Parsed = Bytes ? DeserializeMaterialGraphSource(*Bytes) : std::unexpected(std::string("serialization failed"));
			PF_CHECK(Tests, Parsed && *Parsed == Source);
		}
		auto LegacyColorGraph = *Graph;
		const auto LegacyColorNode = std::find_if(LegacyColorGraph.Nodes.begin(), LegacyColorGraph.Nodes.end(),
			[ColorConstant](const auto& Node) { return Node.ID == ColorConstant; });
		PF_CHECK(Tests, LegacyColorNode != LegacyColorGraph.Nodes.end());
		if (LegacyColorNode != LegacyColorGraph.Nodes.end())
		{
			const auto ColorPin = std::find_if(LegacyColorNode->Pins.begin(), LegacyColorNode->Pins.end(),
				[](const auto& Pin) { return Pin.Key == "color"; });
			PF_CHECK(Tests, ColorPin != LegacyColorNode->Pins.end());
			if (ColorPin != LegacyColorNode->Pins.end())
			{
				const auto OriginalColor = EditorGraphVector3{ -2.0, 2.0, 0.875 };
				ColorPin->DefaultValue = OriginalColor;
				const auto ColorPinID = ColorPin->ID;
				EditorGraphCommandHistory History(std::move(LegacyColorGraph));
				const auto DirectEdit = SetEditorGraphPinDefaultValue(History, MakeMaterialGraphEditorSchema(), ColorPinID,
					EditorGraphVector3{ -3.0, 2.0, 0.875 });
				PF_CHECK(Tests, DirectEdit && History.CanUndo());
				const auto ReadColor = [&History, ColorPinID]() -> std::optional<EditorGraphVector3>
				{
					for (const auto& Node : History.Graph().Nodes)
						for (const auto& Pin : Node.Pins)
							if (Pin.ID == ColorPinID && std::holds_alternative<EditorGraphVector3>(Pin.DefaultValue))
								return std::get<EditorGraphVector3>(Pin.DefaultValue);
					return std::nullopt;
				};
				const auto ClampedColor = EditorGraphVector3{ 0.0, 2.0, 0.875 };
				PF_CHECK(Tests, ReadColor() == std::optional<EditorGraphVector3>(ClampedColor));
				const auto InvalidEdit = SetEditorGraphPinDefaultValue(History, MakeMaterialGraphEditorSchema(), ColorPinID,
					EditorGraphVector3{ std::numeric_limits<double>::quiet_NaN(), 0.25, 0.5 });
				PF_CHECK(Tests, !InvalidEdit && ReadColor() == std::optional<EditorGraphVector3>(ClampedColor) && History.CanUndo());
				PF_CHECK(Tests, History.Undo() && ReadColor() == std::optional<EditorGraphVector3>(OriginalColor));
				PF_CHECK(Tests, History.Redo() &&
					ReadColor() == std::optional<EditorGraphVector3>(EditorGraphVector3{ 0.0, 2.0, 0.875 }));
				auto UnrepresentableColorGraph = History.Graph();
				for (auto& Node : UnrepresentableColorGraph.Nodes)
					for (auto& Pin : Node.Pins)
						if (Pin.ID == ColorPinID)
							Pin.DefaultValue = EditorGraphVector3{ std::numeric_limits<double>::max(), 0.25, 0.5 };
				PF_CHECK(Tests, !FromEditorMaterialGraph(UnrepresentableColorGraph));
			}
		}
		MaterialGraphSource Unsupported = Source;
		Unsupported.Version = MaterialGraphSource::CurrentVersion + 1;
		PF_CHECK(Tests, !ToEditorMaterialGraph(Unsupported));
	}

	void TestMaterialAssets(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto TextureAsset = PulseForge::UUID::Generate();
		PF_CHECK(Tests, TextureAsset.has_value());
		if (!TextureAsset) return;

		MaterialAssetDesc Description;
		Description.BaseColorTexture = *TextureAsset;
		Description.BaseColorFactor = { 0.8f, 0.6f, 0.4f, 1.0f };
		Description.MetallicFactor = 0.65f;
		Description.RoughnessFactor = 0.25f;
		const auto Serialized = MaterialAssetSerializer::Serialize(Description);
		PF_CHECK(Tests, Serialized.has_value());
		if (!Serialized) return;
		const auto Deserialized = MaterialAssetSerializer::Deserialize(*Serialized);
		PF_CHECK(Tests, Deserialized && Deserialized->BaseColorTexture == Description.BaseColorTexture);
		PF_CHECK(Tests, Deserialized && glm::all(glm::equal(Deserialized->BaseColorFactor, Description.BaseColorFactor)));
		PF_CHECK(Tests, Deserialized && Deserialized->MetallicFactor == Description.MetallicFactor &&
							Deserialized->RoughnessFactor == Description.RoughnessFactor);
		PF_CHECK(Tests, Serialized && Serialized->find("\"version\": 4") != std::string::npos);
		const std::string Version1Document = "{\"format\":\"PulseForgeMaterial\",\"version\":1,\"baseColorTexture\":\"" +
											 TextureAsset->ToString() + "\",\"baseColorFactor\":[1,1,1,1]}";
		const auto Version1Material = MaterialAssetSerializer::Deserialize(Version1Document);
		PF_CHECK(Tests, Version1Material && Version1Material->MetallicFactor == 0.0f && Version1Material->RoughnessFactor == 1.0f);
		PF_CHECK(Tests, Version1Material && Version1Material->BaseColorTexture == *TextureAsset &&
							Version1Material->NormalTexture.IsNil() && Version1Material->AlphaMode == MaterialAlphaMode::Opaque);
		const std::string Version2Document = "{\"format\":\"PulseForgeMaterial\",\"version\":2,\"baseColorTexture\":\"" +
											 TextureAsset->ToString() +
											 "\",\"baseColorFactor\":[1,1,1,1],\"metallicFactor\":0.4,\"roughnessFactor\":0.6}";
		const auto Version2Material = MaterialAssetSerializer::Deserialize(Version2Document);
		PF_CHECK(Tests, Version2Material && Version2Material->MetallicFactor == 0.4f && Version2Material->RoughnessFactor == 0.6f &&
							Version2Material->NormalTexture.IsNil());
		const std::string Version3Document = "{\"format\":\"PulseForgeMaterial\",\"version\":3,\"baseColorFactor\":[1,1,1,1],"
											 "\"baseColorTexture\":null,\"metallicFactor\":0.4,\"roughnessFactor\":0.6}";
		const auto Version3Material = MaterialAssetSerializer::Deserialize(Version3Document);
		PF_CHECK(Tests, Version3Material && Version3Material->AlphaMode == MaterialAlphaMode::Opaque &&
							Version3Material->AlphaCutoff == 0.5f && !Version3Material->DoubleSided);
		PF_CHECK(Tests, Version3Material && Version3Material->MetallicFactor == 0.4f && Version3Material->RoughnessFactor == 0.6f &&
							Version3Material->NormalScale == 1.0f && Version3Material->OcclusionStrength == 1.0f);
		const auto CheckLegacyMaterialUpgrade = [&](const MaterialAssetDesc& LegacyMaterial)
		{
			const auto Upgraded = MaterialAssetSerializer::Serialize(LegacyMaterial);
			PF_CHECK(Tests, Upgraded && Upgraded->find("\"version\": 4") != std::string::npos);
			if (!Upgraded) return;
			const auto RoundTripped = MaterialAssetSerializer::Deserialize(*Upgraded);
			PF_CHECK(Tests, RoundTripped && RoundTripped->BaseColorTexture == LegacyMaterial.BaseColorTexture &&
								glm::all(glm::equal(RoundTripped->BaseColorFactor, LegacyMaterial.BaseColorFactor)) &&
								RoundTripped->MetallicFactor == LegacyMaterial.MetallicFactor &&
								RoundTripped->RoughnessFactor == LegacyMaterial.RoughnessFactor);
		};
		if (Version1Material) CheckLegacyMaterialUpgrade(*Version1Material);
		if (Version2Material) CheckLegacyMaterialUpgrade(*Version2Material);
		if (Version3Material) CheckLegacyMaterialUpgrade(*Version3Material);
		MaterialAssetDesc TexturedDescription = Description;
		TexturedDescription.BaseColorTexture = {};
		TexturedDescription.MetallicRoughnessTexture = *TextureAsset;
		TexturedDescription.NormalTexture = *TextureAsset;
		TexturedDescription.OcclusionTexture = *TextureAsset;
		TexturedDescription.EmissiveTexture = *TextureAsset;
		TexturedDescription.NormalScale = 0.75f;
		TexturedDescription.OcclusionStrength = 0.35f;
		TexturedDescription.EmissiveFactor = { 0.5f, 1.25f, 2.0f };
		TexturedDescription.AlphaMode = MaterialAlphaMode::Mask;
		TexturedDescription.AlphaCutoff = 0.42f;
		TexturedDescription.DoubleSided = true;
		const auto TexturedSerialized = MaterialAssetSerializer::Serialize(TexturedDescription);
		PF_CHECK(Tests, TexturedSerialized.has_value());
		if (!TexturedSerialized) return;
		const auto TexturedDeserialized = MaterialAssetSerializer::Deserialize(*TexturedSerialized);
		PF_CHECK(Tests, TexturedDeserialized && TexturedDeserialized->BaseColorTexture.IsNil() &&
							TexturedDeserialized->MetallicRoughnessTexture == TexturedDescription.MetallicRoughnessTexture &&
							TexturedDeserialized->NormalTexture == TexturedDescription.NormalTexture &&
							TexturedDeserialized->OcclusionTexture == TexturedDescription.OcclusionTexture &&
							TexturedDeserialized->EmissiveTexture == TexturedDescription.EmissiveTexture);
		PF_CHECK(Tests, TexturedDeserialized && TexturedDeserialized->NormalScale == 0.75f &&
							TexturedDeserialized->OcclusionStrength == 0.35f &&
							glm::all(glm::equal(TexturedDeserialized->EmissiveFactor, TexturedDescription.EmissiveFactor)));
		PF_CHECK(Tests, TexturedDeserialized && TexturedDeserialized->AlphaMode == MaterialAlphaMode::Mask &&
							TexturedDeserialized->AlphaCutoff == 0.42f && TexturedDeserialized->DoubleSided);
		MaterialAssetDesc BlendDescription = Description;
		BlendDescription.AlphaMode = MaterialAlphaMode::Blend;
		const auto BlendSerialized = MaterialAssetSerializer::Serialize(BlendDescription);
		PF_CHECK(Tests, BlendSerialized.has_value());
		if (BlendSerialized)
		{
			const auto BlendDeserialized = MaterialAssetSerializer::Deserialize(*BlendSerialized);
			PF_CHECK(Tests, BlendDeserialized && BlendDeserialized->AlphaMode == MaterialAlphaMode::Blend);
		}
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize(
							"{\"format\":\"PulseForgeMaterial\",\"version\":4,\"baseColorFactor\":[1,1,1,1],\"alphaMode\":\"HASH\"}"));
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize(
							"{\"format\":\"PulseForgeMaterial\",\"version\":3,\"baseColorFactor\":[1,1,1,1],\"normalTexture\":7}"));
		std::string InvalidMetallicDocument = *Serialized;
		const size_t MetallicField = InvalidMetallicDocument.find("\"metallicFactor\":");
		const size_t MetallicValue = MetallicField == std::string::npos ? MetallicField
																		: InvalidMetallicDocument.find_first_not_of(" :",
																			  MetallicField + std::string("\"metallicFactor\"").size());
		const size_t MetallicEnd =
			MetallicValue == std::string::npos ? MetallicValue : InvalidMetallicDocument.find_first_of(",\n", MetallicValue);
		PF_CHECK(Tests, MetallicValue != std::string::npos && MetallicEnd != std::string::npos);
		if (MetallicEnd != std::string::npos) InvalidMetallicDocument.replace(MetallicValue, MetallicEnd - MetallicValue, "-0.1");
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize(InvalidMetallicDocument));

		MaterialAssetDesc MissingTexture = Description;
		MissingTexture.BaseColorTexture = {};
		PF_CHECK(Tests, ValidateMaterialAssetDescription(MissingTexture).has_value());
		MaterialAssetDesc InvalidFactor = Description;
		InvalidFactor.BaseColorFactor.g = std::numeric_limits<float>::quiet_NaN();
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor.BaseColorFactor = Description.BaseColorFactor;
		InvalidFactor.BaseColorFactor.r = 1.1f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.MetallicFactor = -0.01f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor.MetallicFactor = 1.01f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.RoughnessFactor = std::numeric_limits<float>::infinity();
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.NormalScale = -0.01f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor.NormalScale = 4.01f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.OcclusionStrength = std::numeric_limits<float>::quiet_NaN();
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.AlphaCutoff = std::numeric_limits<float>::infinity();
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor.AlphaCutoff = -0.01f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.AlphaMode = static_cast<MaterialAlphaMode>(0xff);
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor = Description;
		InvalidFactor.EmissiveFactor.g = -0.01f;
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		InvalidFactor.EmissiveFactor = { 10000.1f, 0.0f, 0.0f };
		PF_CHECK(Tests, !ValidateMaterialAssetDescription(InvalidFactor));
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize("{invalid"));
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize("{\"format\":\"OtherMaterial\",\"version\":1}"));
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize("{\"format\":\"PulseForgeMaterial\",\"version\":99}"));
		for (const std::string_view UnsupportedVersion : { "0", "-1", "6" })
		{
			const std::string UnsupportedDocument =
				"{\"format\":\"PulseForgeMaterial\",\"version\":" + std::string(UnsupportedVersion) + ",\"baseColorFactor\":[1,1,1,1]}";
			const auto Result = MaterialAssetSerializer::Deserialize(UnsupportedDocument);
			PF_CHECK(Tests, !Result && Result.error().Code == MaterialAssetErrorCode::UnsupportedVersion);
		}
		for (const std::string_view InvalidVersion : { "1.5", "\"1\"", "null" })
		{
			const std::string InvalidDocument =
				"{\"format\":\"PulseForgeMaterial\",\"version\":" + std::string(InvalidVersion) + ",\"baseColorFactor\":[1,1,1,1]}";
			const auto Result = MaterialAssetSerializer::Deserialize(InvalidDocument);
			PF_CHECK(Tests, !Result && Result.error().Code == MaterialAssetErrorCode::InvalidDocument);
		}
		const auto MissingMaterialVersion =
			MaterialAssetSerializer::Deserialize("{\"format\":\"PulseForgeMaterial\",\"baseColorFactor\":[1,1,1,1]}");
		PF_CHECK(Tests, !MissingMaterialVersion && MissingMaterialVersion.error().Code == MaterialAssetErrorCode::InvalidDocument);
		const std::string MaterialWithUnknownField = "{\"format\":\"PulseForgeMaterial\",\"version\":4,"
													 "\"baseColorFactor\":[1,1,1,1],\"futureMaterialData\":{\"keep\":true}}";
		PF_CHECK(Tests, !MaterialAssetSerializer::Deserialize(MaterialWithUnknownField));

		std::error_code FileError;
		const std::filesystem::path TemporaryDirectory = std::filesystem::temp_directory_path(FileError);
		PF_CHECK(Tests, !FileError);
		if (FileError) return;
		const auto ProjectIdentifier = PulseForge::UUID::Generate();
		PF_CHECK(Tests, ProjectIdentifier.has_value());
		if (!ProjectIdentifier) return;

		const std::filesystem::path ProjectRoot = TemporaryDirectory / ("PulseForgeMaterials-" + ProjectIdentifier->ToString());
		struct ProjectCleanup
		{
			std::filesystem::path Path;
			~ProjectCleanup()
			{
				std::error_code Error;
				std::filesystem::remove_all(Path, Error);
			}
		} Cleanup{ ProjectRoot };
		const std::filesystem::path MaterialsDirectory = ProjectRoot / "Assets" / "Materials";
		const std::filesystem::path TexturesDirectory = ProjectRoot / "Assets" / "Textures";
		std::filesystem::create_directories(MaterialsDirectory, FileError);
		PF_CHECK(Tests, !FileError);
		std::filesystem::create_directories(TexturesDirectory, FileError);
		PF_CHECK(Tests, !FileError);
		if (FileError) return;

		const std::filesystem::path TexturePath = TexturesDirectory / "base-color.png";
		{
			std::ofstream Output(TexturePath, std::ios::binary | std::ios::trunc);
			Output << "texture placeholder";
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const auto TextureMetadata = AssetMetadataSerializer::CreateForNewAsset(TexturePath);
		PF_CHECK(Tests, TextureMetadata.has_value());
		if (!TextureMetadata) return;
		Description.BaseColorTexture = TextureMetadata->ID;

		AssetRegistry Registry;
		PF_CHECK(Tests, Registry.Rebuild(ProjectRoot).has_value());
		const auto DefaultCreated =
			MaterialAssetService::Create(Registry, ProjectRoot, "Assets/Materials/first.material", MaterialAssetDesc{});
		PF_CHECK(Tests, DefaultCreated.has_value());
		if (DefaultCreated)
		{
			const auto DefaultLoaded = MaterialAssetService::Load(DefaultCreated->ID, ProjectRoot, Registry);
			PF_CHECK(Tests, DefaultLoaded && DefaultLoaded->BaseColorTexture.IsNil() && DefaultLoaded->MetallicRoughnessTexture.IsNil() &&
								DefaultLoaded->NormalTexture.IsNil());
			PF_CHECK(Tests, DefaultLoaded && glm::all(glm::equal(DefaultLoaded->BaseColorFactor, glm::vec4(1.0f))) &&
								DefaultLoaded->MetallicFactor == 0.0f && DefaultLoaded->RoughnessFactor == 1.0f);
			const auto DistinctCreated =
				MaterialAssetService::Create(Registry, ProjectRoot, "Assets/Materials/second.material", MaterialAssetDesc{});
			PF_CHECK(Tests, DistinctCreated && DistinctCreated->ID != DefaultCreated->ID);
			const std::filesystem::path FirstMaterialPath = ProjectRoot / "Assets" / "Materials" / "first.material";
			std::ifstream FirstBeforeCollision(FirstMaterialPath, std::ios::binary);
			const std::string FirstBytesBeforeCollision((std::istreambuf_iterator<char>(FirstBeforeCollision)), {});
			const auto Collision =
				MaterialAssetService::Create(Registry, ProjectRoot, "Assets/Materials/first.material", MaterialAssetDesc{});
			PF_CHECK(Tests, !Collision && !Collision.error().CommittedAsset);
			std::ifstream FirstAfterCollision(FirstMaterialPath, std::ios::binary);
			const std::string FirstBytesAfterCollision((std::istreambuf_iterator<char>(FirstAfterCollision)), {});
			PF_CHECK(Tests, FirstBytesBeforeCollision == FirstBytesAfterCollision);
		}
		const auto Created = MaterialAssetService::Create(Registry, ProjectRoot, "Assets/Materials/validation.MATERIAL", Description);
		PF_CHECK(Tests, Created.has_value());
		PF_CHECK(Tests, Created && Created->ID != TextureMetadata->ID);
		if (!Created) return;

		const std::filesystem::path MaterialPath = ProjectRoot / "Assets" / "Materials" / "validation.MATERIAL";
		const auto Metadata = AssetMetadataSerializer::LoadFromFile(AssetMetadataSerializer::GetSidecarPath(MaterialPath));
		PF_CHECK(Tests, Metadata && Metadata->ID == Created->ID);
		PF_CHECK(Tests, Registry.Find(Created->ID).has_value());
		const auto Loaded = MaterialAssetService::Load(Created->ID, ProjectRoot, Registry);
		PF_CHECK(Tests, Loaded && Loaded->BaseColorTexture == Description.BaseColorTexture);
		PF_CHECK(Tests, Loaded && glm::all(glm::equal(Loaded->BaseColorFactor, Description.BaseColorFactor)));
		PF_CHECK(Tests, Loaded && std::abs(Loaded->MetallicFactor - Description.MetallicFactor) < 1.0e-5f);
		PF_CHECK(Tests, Loaded && std::abs(Loaded->RoughnessFactor - Description.RoughnessFactor) < 1.0e-5f);

		MaterialAssetCache Cache(ProjectRoot, Registry);
		const auto Cached = Cache.GetOrLoad(Created->ID);
		const auto CachedAgain = Cache.GetOrLoad(Created->ID);
		PF_CHECK(Tests, Cached && CachedAgain && &Cached->get() == &CachedAgain->get());
		PF_CHECK(Tests, Cache.GetLoadedCount() == 1);

		MaterialAssetDesc Updated = Description;
		Updated.BaseColorFactor = { 0.3f, 0.5f, 0.7f, 1.0f };
		PF_CHECK(Tests, MaterialAssetService::Save(Created->ID, ProjectRoot, Registry, Updated).has_value());
		const auto PreservedMetadata = AssetMetadataSerializer::LoadFromFile(AssetMetadataSerializer::GetSidecarPath(MaterialPath));
		PF_CHECK(Tests, PreservedMetadata && PreservedMetadata->ID == Created->ID);
		PF_CHECK(Tests, Cached && glm::all(glm::equal(Cached->get().BaseColorFactor, Description.BaseColorFactor)));
		Cache.Clear();
		const auto Reloaded = Cache.GetOrLoad(Created->ID);
		PF_CHECK(Tests, Reloaded && glm::all(glm::equal(Reloaded->get().BaseColorFactor, Updated.BaseColorFactor)));

		const auto Moved = AssetOperations::Move(Registry, ProjectRoot, Created->ID, "Assets/Materials/renamed.material");
		PF_CHECK(Tests, Moved && Moved->ID == Created->ID);
		const auto LoadedAfterMove = MaterialAssetService::Load(Created->ID, ProjectRoot, Registry);
		PF_CHECK(Tests, LoadedAfterMove && glm::all(glm::equal(LoadedAfterMove->BaseColorFactor, Updated.BaseColorFactor)));

		const auto InvalidExtension = MaterialAssetService::Create(Registry, ProjectRoot, "Assets/Materials/invalid.json", Description);
		PF_CHECK(Tests, !InvalidExtension && InvalidExtension.error().Code == MaterialAssetErrorCode::UnsupportedAssetType);
		const auto Duplicate = MaterialAssetService::Create(Registry, ProjectRoot, "Assets/Materials/renamed.material", Description);
		PF_CHECK(Tests, !Duplicate && Duplicate.error().Code == MaterialAssetErrorCode::AssetOperationFailed);

		const std::filesystem::path WrongTypePath = MaterialsDirectory / "not-material.txt";
		{
			std::ofstream Output(WrongTypePath, std::ios::binary | std::ios::trunc);
			Output << "not a material";
		}
		const auto WrongTypeMetadata = AssetMetadataSerializer::CreateForNewAsset(WrongTypePath);
		PF_CHECK(Tests, WrongTypeMetadata.has_value());
		const std::filesystem::path BrokenPath = MaterialsDirectory / "broken.material";
		{
			std::ofstream Output(BrokenPath, std::ios::binary | std::ios::trunc);
			Output << "{broken";
		}
		const auto BrokenMetadata = AssetMetadataSerializer::CreateForNewAsset(BrokenPath);
		PF_CHECK(Tests, BrokenMetadata.has_value());
		PF_CHECK(Tests, Registry.Rebuild(ProjectRoot).has_value());
		if (WrongTypeMetadata)
		{
			const auto WrongType = MaterialAssetService::Load(WrongTypeMetadata->ID, ProjectRoot, Registry);
			PF_CHECK(Tests, !WrongType && WrongType.error().Code == MaterialAssetErrorCode::UnsupportedAssetType);
		}
		if (BrokenMetadata)
		{
			const auto Broken = MaterialAssetService::Load(BrokenMetadata->ID, ProjectRoot, Registry);
			PF_CHECK(Tests, !Broken && Broken.error().Code == MaterialAssetErrorCode::InvalidDocument);
		}
	}

	void TestMaterialDraftController(TestRunner& Tests)
	{
		using namespace PulseForge;
		TestMaterialPreviewRequestScheduling(Tests);
		TestMaterialPreviewCompletedBudget(Tests);
		{
			PulseForgeEditor::EditorMaterialPreviewCompileState Compilation;
			PF_CHECK(Tests, Compilation.Request(41) && Compilation.IsPending(41));
			PF_CHECK(Tests, !Compilation.Request(41)); // An unchanged draft does not schedule another DXC invocation.
			PF_CHECK(Tests, Compilation.Request(42) && Compilation.IsPending(42));
			PF_CHECK(Tests, !Compilation.Complete(41, true) && !Compilation.IsCurrent(41));
			PF_CHECK(Tests, Compilation.Complete(42, true) && Compilation.IsCurrent(42));
			PF_CHECK(Tests, !Compilation.Complete(42, false) && Compilation.IsCurrent(42));
			PF_CHECK(Tests, Compilation.Request(43) && Compilation.Complete(43, false) && Compilation.HasFailed(43));
			PF_CHECK(Tests, !Compilation.IsCurrent(42) && !Compilation.IsCurrent(43));
			Compilation.Reset();
			PF_CHECK(Tests, Compilation.Request(43) && Compilation.IsPending(43)); // Explicit retry is a fresh generation.
		}
		{
			PulseForgeEditor::EditorMaterialPreviewPublication Publication;
			MaterialAssetDesc DraftA;
			DraftA.BaseColorFactor = { 0.25f, 0.4f, 0.7f, 1.0f };
			MaterialAssetDesc DraftB = DraftA;
			DraftB.BaseColorFactor.r = 0.75f;
			const auto TextureA = PulseForge::UUID::Generate();
			const auto TextureB = PulseForge::UUID::Generate();
			PF_CHECK(Tests, TextureA && TextureB);
			if (!TextureA || !TextureB) return;
			DraftA.BaseColorTexture = *TextureA;
			DraftB.BaseColorTexture = *TextureA;
			MaterialAssetDesc DraftC = DraftA;
			DraftC.BaseColorTexture = *TextureB;
			const auto BytesA = MaterialAssetSerializer::Serialize(DraftA);
			const auto BytesB = MaterialAssetSerializer::Serialize(DraftB);
			const auto BytesC = MaterialAssetSerializer::Serialize(DraftC);
			PF_CHECK(Tests, BytesA && BytesB && BytesC);
			if (!BytesA || !BytesB || !BytesC) return;
			const uint64_t FingerprintA = PulseForgeEditor::ComputeEditorMaterialPreviewFingerprint(*BytesA);
			const uint64_t FingerprintB = PulseForgeEditor::ComputeEditorMaterialPreviewFingerprint(*BytesB);
			const uint64_t FingerprintC = PulseForgeEditor::ComputeEditorMaterialPreviewFingerprint(*BytesC);
			PF_CHECK(Tests, FingerprintA != FingerprintB && FingerprintA != FingerprintC);
			PF_CHECK(Tests, !Publication.HasPublishedFrame() && Publication.GetCandidateSlot() == 1);
			PF_CHECK(Tests, Publication.PublishCandidate(FingerprintA, 1, 1, 1, 1, true, true, 1));
			const size_t DisplayedA = Publication.GetDisplayedSlot();
			PF_CHECK(Tests, Publication.HasPublishedFrame() && Publication.IsCurrent(FingerprintA, 1) && DisplayedA == 1);

			// The production asset-refresh path invalidates freshness while retaining the displayed image.
			Publication.Invalidate(2);
			PF_CHECK(Tests, Publication.HasPublishedFrame() && Publication.GetDisplayedSlot() == DisplayedA);
			PF_CHECK(Tests, !Publication.IsCurrent(FingerprintA, 2));
			const size_t CandidateB = Publication.GetCandidateSlot();
			PF_CHECK(Tests, CandidateB != DisplayedA);
			// Pending preparation, failed rendering, and a partial render cannot replace A.
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintB, 2, 2, 2, 2, false, false, 0));
			PF_CHECK(Tests, Publication.GetDisplayedSlot() == DisplayedA && Publication.HasPublishedFrame());
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintB, 2, 2, 2, 2, true, false, 0));
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintB, 2, 2, 2, 2, true, true, 0));
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintB, 2, 2, 4, 5, true, true, 1));
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintB, 2, 3, 5, 5, true, true, 1));
			PF_CHECK(Tests, Publication.GetDisplayedSlot() == DisplayedA && Publication.HasPublishedFrame());
			PF_CHECK(Tests, Publication.PublishCandidate(FingerprintC, 2, 2, 5, 5, true, true, 1));
			PF_CHECK(Tests, Publication.GetDisplayedSlot() == CandidateB && Publication.IsCurrent(FingerprintC, 2));
			PF_CHECK(Tests, !Publication.IsCurrent(FingerprintA, 2) && !Publication.IsCurrent(FingerprintB, 2));
			const size_t DisplayedC = Publication.GetDisplayedSlot();
			PF_CHECK(Tests, Publication.IsCurrent(FingerprintC, 2) && Publication.GetDisplayedSlot() == DisplayedC);

			// Identical material bytes still require a fresh preview after referenced texture content changes.
			Publication.Invalidate(3);
			PF_CHECK(Tests, Publication.HasPublishedFrame() && Publication.GetDisplayedSlot() == DisplayedC);
			PF_CHECK(Tests, !Publication.IsCurrent(FingerprintC, 3));

			PulseForgeEditor::EditorMaterialPreviewPublication OtherMaterial;
			PF_CHECK(Tests, OtherMaterial.PublishCandidate(FingerprintA, 1, 1, 1, 1, true, true, 1));
			OtherMaterial.Invalidate(2);
			PF_CHECK(Tests, OtherMaterial.HasPublishedFrame() && OtherMaterial.GetDisplayedSlot() == 1 &&
				!OtherMaterial.IsCurrent(FingerprintA, 2));

			PulseForgeEditor::EditorMaterialPreviewPublication NewDocument;
			NewDocument.Invalidate(2);
			PF_CHECK(Tests, !NewDocument.HasPublishedFrame());
		}
		{
			using namespace PulseForge;
			PulseForgeEditor::EditorMaterialDraftStore Drafts;
			PulseForgeEditor::EditorMaterialPreviewPublication Publication;
			constexpr std::string_view Key = "project:material-preview-transaction";
			MaterialAssetDesc DraftA;
			DraftA.BaseColorFactor = { 0.2f, 0.3f, 0.4f, 1.0f };
			Drafts.PutDraft(std::string(Key), DraftA);
			const uint64_t RevisionA = Drafts.GetContentRevision(Key);
			const auto BytesA = MaterialAssetSerializer::Serialize(DraftA);
			PF_CHECK(Tests, BytesA && RevisionA != 0);
			if (!BytesA) return;
			const uint64_t FingerprintA = PulseForgeEditor::ComputeEditorMaterialPreviewFingerprint(*BytesA);
			PF_CHECK(Tests, Publication.PublishCandidate(FingerprintA, 1, 1, RevisionA, RevisionA, true, true, 1));
			const size_t DisplayedA = Publication.GetDisplayedSlot();

			// Model the production property panel: each changed value calls BeginEdit, while only its first return
			// advances the document transaction revision through MaterialDetailsDraftEdited.
			uint64_t DocumentRevision = 6;
			const MaterialAssetDesc EditStart = *Drafts.FindDraft(Key);
			Drafts.FindDraft(Key)->BaseColorFactor.r = 0.7f;
			const bool FirstChangeStartedEdit = Drafts.BeginEdit(Key, EditStart);
			if (FirstChangeStartedEdit) ++DocumentRevision;
			PF_CHECK(Tests, FirstChangeStartedEdit && DocumentRevision == 7);
			const uint64_t RevisionB = Drafts.GetContentRevision(Key);
			const auto BytesB = MaterialAssetSerializer::Serialize(*Drafts.FindDraft(Key));
			PF_CHECK(Tests, BytesB);
			if (!BytesB) return;
			const uint64_t FingerprintB = PulseForgeEditor::ComputeEditorMaterialPreviewFingerprint(*BytesB);
			PF_CHECK(Tests, FingerprintA != FingerprintB && RevisionB != RevisionA);

			// Preparation captures B. A later slider update in the same drag keeps the transaction revision at 7.
			Drafts.FindDraft(Key)->BaseColorFactor.r = 0.85f;
			const bool LaterChangeStartedEdit = Drafts.BeginEdit(Key, EditStart);
			if (LaterChangeStartedEdit) ++DocumentRevision;
			const uint64_t RevisionC = Drafts.GetContentRevision(Key);
			const auto BytesC = MaterialAssetSerializer::Serialize(*Drafts.FindDraft(Key));
			PF_CHECK(Tests, BytesC && !LaterChangeStartedEdit && DocumentRevision == 7);
			if (!BytesC) return;
			const uint64_t FingerprintC = PulseForgeEditor::ComputeEditorMaterialPreviewFingerprint(*BytesC);
			PF_CHECK(Tests, FingerprintC != FingerprintB && RevisionC != RevisionB);
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintB, 1, 1, RevisionB, RevisionC, true, true, 1));
			PF_CHECK(Tests, Publication.GetDisplayedSlot() == DisplayedA && Publication.HasPublishedFrame());
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintC, 1, 1, RevisionC, RevisionC, true, false, 0));
			PF_CHECK(Tests, Publication.GetDisplayedSlot() == DisplayedA && !Publication.IsCurrent(FingerprintC, 1));
			PF_CHECK(Tests, Publication.PublishCandidate(FingerprintC, 1, 1, RevisionC, RevisionC, true, true, 1));
			const size_t DisplayedC = Publication.GetDisplayedSlot();
			PF_CHECK(Tests, DisplayedC != DisplayedA && Publication.IsCurrent(FingerprintC, 1));
			PF_CHECK(Tests, !Publication.PublishCandidate(FingerprintC, 1, 1, RevisionC, RevisionC + 1, true, true, 1));
			PF_CHECK(Tests, Publication.GetDisplayedSlot() == DisplayedC);

			// One completed drag is still one history step, and history replacement invalidates a prepared frame.
			Drafts.FinalizePendingEdits(false);
			const auto Undo = Drafts.ApplyHistoryStep(Key, false);
			PF_CHECK(Tests, Undo && *Undo && Drafts.FindDraft(Key)->BaseColorFactor.r == DraftA.BaseColorFactor.r);
			const uint64_t UndoRevision = Drafts.GetContentRevision(Key);
			PF_CHECK(Tests, UndoRevision != RevisionC &&
				!Publication.PublishCandidate(FingerprintC, 1, 1, RevisionC, UndoRevision, true, true, 1));
			const auto Redo = Drafts.ApplyHistoryStep(Key, true);
			PF_CHECK(Tests, Redo && *Redo && Drafts.FindDraft(Key)->BaseColorFactor.r == 0.85f);
			const uint64_t RedoRevision = Drafts.GetContentRevision(Key);
			PF_CHECK(Tests, RedoRevision != UndoRevision &&
				!Publication.PublishCandidate(FingerprintC, 1, 1, RevisionC, RedoRevision, true, true, 1));
			Drafts.ReplaceDraft(std::string(Key), DraftA);
			const uint64_t ReloadRevision = Drafts.GetContentRevision(Key);
			PF_CHECK(Tests, ReloadRevision != RedoRevision &&
				!Publication.PublishCandidate(FingerprintC, 1, 1, RedoRevision, ReloadRevision, true, true, 1));
		}
		{
			using namespace PulseForge;
			PulseForgeEditor::EditorMaterialDraftStore Drafts;
			constexpr std::string_view Key = "project:material-route-admission";
			MaterialAssetDesc Initial;
			Initial.RoughnessFactor = 0.2f;
			Drafts.PutDraft(std::string(Key), Initial);
			Drafts.MarkSaved(Key);
			std::vector<MaterialAssetDesc> RouteStates;
			RouteStates.reserve(PulseForgeEditor::EditorGraphCommandHistory::MaximumSnapshots);
			for (size_t Step = 0; Step < PulseForgeEditor::EditorGraphCommandHistory::MaximumSnapshots; ++Step)
			{
				auto State = Initial;
				State.RoughnessFactor = static_cast<float>(Step + 1) / 129.0f;
				RouteStates.push_back(std::move(State));
			}
			const auto FullRoute = Drafts.RecordSequence(Key, RouteStates);
			PF_CHECK(Tests, FullRoute && Drafts.GetHistoryStateCount(Key) == 129 &&
				Drafts.GetHistoryRetainedBytes(Key) <= 32 * 1024 * 1024 && Drafts.IsDirty(Key));
			const size_t FullRouteRetainedBytes = Drafts.GetHistoryRetainedBytes(Key);
			for (size_t Step = PulseForgeEditor::EditorGraphCommandHistory::MaximumSnapshots; Step > 0; --Step)
			{
				PF_CHECK(Tests, Drafts.CanUndo(Key));
				PF_CHECK(Tests, Drafts.ApplyHistoryStep(Key, false).value_or(false));
				const MaterialAssetDesc* const Current = Drafts.FindDraft(Key);
				const float ExpectedRoughness = Step == 1 ? Initial.RoughnessFactor : RouteStates[Step - 2].RoughnessFactor;
				PF_CHECK(Tests, Current && Current->RoughnessFactor == ExpectedRoughness);
				PF_CHECK(Tests, Drafts.GetHistoryStateCount(Key) == 129 &&
					Drafts.GetHistoryRetainedBytes(Key) == FullRouteRetainedBytes);
				PF_CHECK(Tests, Drafts.IsDirty(Key) == (Step != 1));
			}
			PF_CHECK(Tests, !Drafts.CanUndo(Key) && !Drafts.IsDirty(Key));
			PF_CHECK(Tests, Drafts.FindDraft(Key)->RoughnessFactor == Initial.RoughnessFactor && !Drafts.IsDirty(Key));
			for (size_t Step = 0; Step < PulseForgeEditor::EditorGraphCommandHistory::MaximumSnapshots; ++Step)
			{
				PF_CHECK(Tests, Drafts.CanRedo(Key));
				PF_CHECK(Tests, Drafts.ApplyHistoryStep(Key, true).value_or(false));
				const MaterialAssetDesc* const Current = Drafts.FindDraft(Key);
				PF_CHECK(Tests, Current && Current->RoughnessFactor == RouteStates[Step].RoughnessFactor);
				PF_CHECK(Tests, Drafts.GetHistoryStateCount(Key) == 129 &&
					Drafts.GetHistoryRetainedBytes(Key) == FullRouteRetainedBytes && Drafts.IsDirty(Key));
			}
			PF_CHECK(Tests, !Drafts.CanRedo(Key));
			PF_CHECK(Tests, Drafts.FindDraft(Key)->RoughnessFactor == RouteStates.back().RoughnessFactor && Drafts.IsDirty(Key));
			const auto BeforeTooManySteps = *Drafts.FindDraft(Key);
			const uint64_t BeforeTooManyRevision = Drafts.GetContentRevision(Key);
			const size_t BeforeTooManyStates = Drafts.GetHistoryStateCount(Key);
			const size_t BeforeTooManyBytes = Drafts.GetHistoryRetainedBytes(Key);
			RouteStates.push_back(RouteStates.back());
			const auto TooManySteps = Drafts.RecordSequence(Key, RouteStates);
			PF_CHECK(Tests, !TooManySteps && Drafts.FindDraft(Key)->RoughnessFactor == BeforeTooManySteps.RoughnessFactor &&
				Drafts.GetContentRevision(Key) == BeforeTooManyRevision && Drafts.GetHistoryStateCount(Key) == BeforeTooManyStates &&
				Drafts.GetHistoryRetainedBytes(Key) == BeforeTooManyBytes);
		}
		{
			using namespace PulseForge;
			PulseForgeEditor::EditorMaterialDraftHistoryLimits Limits;
			Limits.MaximumStates = 129;
			Limits.MaximumBytes = 32 * 1024;
			Limits.MaximumPreparationBytes = 256 * 1024;
			PulseForgeEditor::EditorMaterialDraftStore Drafts(Limits);
			constexpr std::string_view Key = "project:material-history-byte-admission";
			MaterialAssetDesc Initial;
			MaterialGraphSource Graph;
			Graph.GraphID = PulseForge::UUID(570, 1);
			for (uint64_t Index = 0; Index < 32; ++Index)
			{
				MaterialGraphNode Parameter;
				Parameter.ID = PulseForge::UUID(570, Index + 2);
				Parameter.Kind = MaterialGraphNodeKind::FloatParameter;
				Parameter.ParameterName = "Parameter" + std::to_string(Index) + std::string(45, 'A');
				Graph.Nodes.push_back(std::move(Parameter));
			}
			MaterialGraphNode Output;
			Output.ID = PulseForge::UUID(570, 80);
			Output.Kind = MaterialGraphNodeKind::PbrOutput;
			Graph.Nodes.push_back(Output);
			Initial.Graph = Graph;
			Drafts.PutDraft(std::string(Key), Initial);
			Drafts.MarkSaved(Key);
			std::vector<MaterialAssetDesc> AcceptedStates;
			for (size_t Step = 0; Step < 2; ++Step)
			{
				auto State = Initial;
				State.Graph->Nodes.front().Value = static_cast<float>(Step + 1);
				AcceptedStates.push_back(std::move(State));
			}
			const auto Accepted = Drafts.RecordSequence(Key, AcceptedStates);
			PF_CHECK(Tests, Accepted && Drafts.GetHistoryStateCount(Key) == 3 &&
				Drafts.GetHistoryRetainedBytes(Key) <= Limits.MaximumBytes);
			const MaterialAssetDesc BeforeBudgetFailure = *Drafts.FindDraft(Key);
			const uint64_t BeforeBudgetRevision = Drafts.GetContentRevision(Key);
			const size_t BeforeBudgetStates = Drafts.GetHistoryStateCount(Key);
			const size_t BeforeBudgetBytes = Drafts.GetHistoryRetainedBytes(Key);
			std::vector<MaterialAssetDesc> OversizedStates;
			for (size_t Step = 0; Step < 10; ++Step)
			{
				auto State = Initial;
				State.Graph->Nodes.front().Value = static_cast<float>(Step + 10);
				OversizedStates.push_back(std::move(State));
			}
			const auto Rejected = Drafts.RecordSequence(Key, OversizedStates);
			PF_CHECK(Tests, !Rejected && Rejected.error().find("history budget") != std::string::npos &&
				Drafts.FindDraft(Key)->Graph == BeforeBudgetFailure.Graph &&
				Drafts.GetContentRevision(Key) == BeforeBudgetRevision &&
				Drafts.GetHistoryStateCount(Key) == BeforeBudgetStates &&
				Drafts.GetHistoryRetainedBytes(Key) == BeforeBudgetBytes && Drafts.IsDirty(Key));
			PF_CHECK(Tests, Drafts.ApplyHistoryStep(Key, false).value_or(false) &&
				Drafts.FindDraft(Key)->Graph == AcceptedStates.front().Graph);
			PF_CHECK(Tests, Drafts.ApplyHistoryStep(Key, false).value_or(false) &&
				Drafts.FindDraft(Key)->Graph == Initial.Graph && !Drafts.IsDirty(Key));
		}
		{
			using namespace PulseForge;
			PulseForgeEditor::EditorMaterialDraftHistoryLimits Limits;
			Limits.MaximumStates = 129;
			Limits.MaximumBytes = 1024 * 1024;
			Limits.MaximumPreparationBytes = 16 * 1024;
			PulseForgeEditor::EditorMaterialDraftStore Drafts(Limits);
			constexpr std::string_view Key = "project:material-history-preparation-budget";
			MaterialAssetDesc Initial;
			MaterialGraphSource Graph;
			Graph.GraphID = PulseForge::UUID(571, 1);
			for (uint64_t Index = 0; Index < 8; ++Index)
			{
				MaterialGraphNode Parameter;
				Parameter.ID = PulseForge::UUID(571, Index + 2);
				Parameter.Kind = MaterialGraphNodeKind::FloatParameter;
				Parameter.ParameterName = "Stage" + std::to_string(Index) + std::string(1024, 'P');
				Graph.Nodes.push_back(std::move(Parameter));
			}
			Initial.Graph = Graph;
			Drafts.PutDraft(std::string(Key), Initial);
			Drafts.MarkSaved(Key);
			std::vector<MaterialAssetDesc> RouteStates;
			for (size_t Step = 0; Step < 2; ++Step)
			{
				auto State = Initial;
				State.Graph->Nodes.front().Value = static_cast<float>(Step + 1);
				RouteStates.push_back(std::move(State));
			}
			const auto BeforePreparationFailure = *Drafts.FindDraft(Key);
			const uint64_t BeforePreparationRevision = Drafts.GetContentRevision(Key);
			const size_t BeforePreparationBytes = Drafts.GetHistoryRetainedBytes(Key);
			const auto Rejected = Drafts.RecordSequence(Key, RouteStates);
			PF_CHECK(Tests, !Rejected && Rejected.error().find("history budget") != std::string::npos &&
				Drafts.FindDraft(Key)->Graph == BeforePreparationFailure.Graph &&
				Drafts.GetContentRevision(Key) == BeforePreparationRevision &&
				Drafts.GetHistoryStateCount(Key) == 1 &&
				Drafts.GetHistoryRetainedBytes(Key) == BeforePreparationBytes && !Drafts.IsDirty(Key) &&
				!Drafts.CanUndo(Key));
		}
		const auto Identifier = PulseForge::UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;

		std::error_code Error;
		const std::filesystem::path TemporaryRoot = std::filesystem::weakly_canonical(
			std::filesystem::temp_directory_path(Error), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const std::filesystem::path Root = TemporaryRoot / ("PulseForgeMaterialDraft-" + Identifier->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct Cleanup final
		{
			std::filesystem::path Path;
			~Cleanup()
			{
				std::error_code Error;
				std::filesystem::remove_all(Path, Error);
			}
		} RemoveProject{ Root };

		auto ProjectResult = Project::Create(Root / "Drafts.pfproj", "Material Draft Test");
		PF_CHECK(Tests, ProjectResult.has_value());
		if (!ProjectResult) return;
		Project& ProjectValue = *ProjectResult;
		std::filesystem::create_directories(Root / "Assets" / "Materials", Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		std::filesystem::create_directories(Root / "Assets" / "Textures", Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const std::filesystem::path CookMeshPath = Root / "Assets" / "Models" / "WorkflowCube.gltf";
		std::filesystem::create_directories(CookMeshPath.parent_path(), Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		std::filesystem::copy_file(std::filesystem::path(PF_EDITOR_WORKFLOW_GLTF), CookMeshPath,
			std::filesystem::copy_options::overwrite_existing, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		const auto CookMeshMetadata = AssetMetadataSerializer::CreateForNewAsset(CookMeshPath);
		PF_CHECK(Tests, CookMeshMetadata.has_value());
		if (!CookMeshMetadata) return;
		const std::filesystem::path GraphTexturePath = Root / "Assets" / "Textures" / "GraphBaseColor.ppm";
		{
			std::ofstream Texture(GraphTexturePath, std::ios::binary | std::ios::trunc);
			Texture << "P3\n1 1\n255\n255 255 255\n";
			PF_CHECK(Tests, static_cast<bool>(Texture));
		}
		const auto GraphTextureMetadata = AssetMetadataSerializer::CreateForNewAsset(GraphTexturePath);
		PF_CHECK(Tests, GraphTextureMetadata.has_value());
		if (!GraphTextureMetadata) return;
		PF_CHECK(Tests, ProjectValue.GetAssetRegistry().Rebuild(Root).has_value());
		MaterialAssetDesc Initial;
		Initial.BaseColorFactor = { 0.2f, 0.3f, 0.4f, 1.0f };
		Initial.BaseColorTexture = GraphTextureMetadata->ID;
		MaterialAssetDesc ConversionFixture = Initial;
		const auto Conversion = PulseForgeEditor::EditorMaterialDraftController::ConvertFixedMaterialToGraph(ConversionFixture);
		const std::array<float, 3> ExpectedGraphColor{ 0.2f, 0.3f, 0.4f };
		PF_CHECK(Tests, Conversion && ConversionFixture.Graph && ValidateMaterialGraphSource(*ConversionFixture.Graph).IsValid() &&
			ConversionFixture.Graph->Nodes.size() == 2 &&
			ConversionFixture.Graph->Nodes.front().Kind == MaterialGraphNodeKind::ColorConstant &&
			ConversionFixture.Graph->Nodes.front().Color == ExpectedGraphColor &&
			ConversionFixture.BaseColorFactor.r == 1.0f && ConversionFixture.BaseColorFactor.g == 1.0f &&
			ConversionFixture.BaseColorFactor.b == 1.0f && ConversionFixture.BaseColorFactor.a == Initial.BaseColorFactor.a);
		auto Material = MaterialAssetService::Create(
			ProjectValue.GetAssetRegistry(), ProjectValue.GetRootPath(), "Assets/Materials/draft.material", Initial);
		PF_CHECK(Tests, Material.has_value());
		if (!Material) return;

		PulseForgeEditor::EditorDocumentManager Documents;
		const PulseForgeEditor::EditorDocumentIdentity Identity{ ProjectValue.GetDescription().ID, Material->ID,
			PulseForgeEditor::EditorDocumentKind::Material };
		auto Opened = Documents.Open(
			Identity, Material->ProjectRelativePath, "draft.material", PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip);
		PF_CHECK(Tests, Opened.has_value());
		if (!Opened) return;

		PulseForgeEditor::EditorMaterialDraftController Drafts;
		auto Loaded = Drafts.LoadDraft(ProjectValue, Material->ID);
		PF_CHECK(Tests, Loaded.has_value());
		if (!Loaded) return;
		PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) != 0);
		struct MaterialActions final : PulseForgeEditor::EditorMaterialDetailsActionSink
		{
			Project& ProjectValue;
			PulseForgeEditor::EditorMaterialDraftController& Drafts;
			PulseForgeEditor::EditorDocumentManager& Documents;
			std::string SaveError;
			MaterialActions(Project& ProjectInput, PulseForgeEditor::EditorMaterialDraftController& DraftsInput,
				PulseForgeEditor::EditorDocumentManager& DocumentsInput)
				: ProjectValue(ProjectInput), Drafts(DraftsInput), Documents(DocumentsInput) {}
			bool SaveMaterialFromDetails(const AssetID& Asset) override
			{
				const auto Saved = Drafts.Save(ProjectValue, Asset, Documents);
				if (!Saved) SaveError = Saved.error();
				return Saved.has_value();
			}
			bool RevertMaterialFromDetails(const AssetID& Asset) override
			{
				return Drafts.Reload(ProjectValue, Asset, Documents).has_value();
			}
			void MaterialDetailsDraftEdited(const PulseForge::UUID& ProjectID, const AssetID& Asset) override
			{
				const PulseForgeEditor::EditorDocumentIdentity Document{ ProjectID, Asset,
					PulseForgeEditor::EditorDocumentKind::Material };
				if (Documents.Find(Document)) (void)Documents.MarkEdited(Document);
			}
		} Actions{ ProjectValue, Drafts, Documents };
		PulseForgeEditor::EditorDocumentEditorRegistry EditorRegistry;
		PulseForgeEditor::EditorMaterialDetailsPanel MaterialPanel;
		PulseForgeEditor::EditorAssetSelector AssetSelector;
		PulseForgeEditor::EditorStyle Style;
		PulseForgeEditor::EditorMaterialDocumentEditor MaterialEditor(Documents, EditorRegistry, Drafts, MaterialPanel,
			AssetSelector, Style, Actions, [&ProjectValue] { return &ProjectValue; },
			[&ProjectValue] { return ProjectValue.GetAssetRegistry().GetAssets(); });
		PF_CHECK(Tests, MaterialEditor.Register().has_value());
		auto* MaterialSession = Documents.Find(Identity);
		const PulseForgeEditor::EditorDocumentEditorContext MaterialContext{ Identity, ProjectValue.GetRootPath(),
			Material->ProjectRelativePath, "draft.material", &ProjectValue.GetAssetRegistry() };
		PF_CHECK(Tests, MaterialSession && MaterialEditor.Open(*MaterialSession, MaterialContext));
		PF_CHECK(Tests, MaterialSession && MaterialSession->EditorState != nullptr);
		PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID) &&
			std::abs(Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r - Initial.BaseColorFactor.r) < 1.0e-5f);
		const auto UnchangedSave = Drafts.Save(ProjectValue, Material->ID, Documents);
		PF_CHECK(Tests, UnchangedSave.has_value());
		PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID) != nullptr);
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
		{
			const MaterialAssetDesc SavedBaseline = *Drafts.FindDraft(ProjectValue, Material->ID);
			const auto SavedBaselineBytes = MaterialAssetSerializer::Serialize(SavedBaseline);
			PF_CHECK(Tests, SavedBaselineBytes.has_value());
			const uint64_t BaselineContentRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
			PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, SavedBaseline));
			MaterialGraphSource OversizedGraph;
			OversizedGraph.GraphID = PulseForge::UUID(570, 900);
			MaterialGraphNode OversizedParameter;
			OversizedParameter.ID = PulseForge::UUID(570, 901);
			OversizedParameter.Kind = MaterialGraphNodeKind::FloatParameter;
			OversizedParameter.ParameterName.assign(33 * 1024 * 1024, 'P');
			OversizedGraph.Nodes.push_back(std::move(OversizedParameter));
			Drafts.FindDraft(ProjectValue, Material->ID)->Graph = std::move(OversizedGraph);
			PF_CHECK(Tests, Documents.MarkEdited(Identity));
			Drafts.FinalizePendingEdits(ProjectValue, false, Documents);
			const auto* RejectedPropertyEdit = Drafts.FindError(ProjectValue, Material->ID);
			const auto RestoredBytes = MaterialAssetSerializer::Serialize(*Drafts.FindDraft(ProjectValue, Material->ID));
			PF_CHECK(Tests, SavedBaselineBytes && RestoredBytes && *RestoredBytes == *SavedBaselineBytes &&
				Drafts.GetContentRevision(ProjectValue, Material->ID) > BaselineContentRevision &&
				!Drafts.IsDirty(ProjectValue, Material->ID) && !MaterialSession->IsDirty() && !Drafts.CanUndo(ProjectValue, Material->ID) &&
				RejectedPropertyEdit && RejectedPropertyEdit->find("bounded history budget") != std::string::npos);
		}
		{
			auto* FixedDraft = Drafts.FindDraft(ProjectValue, Material->ID);
			const MaterialAssetDesc BeforeConversion = *FixedDraft;
			const auto Converted = PulseForgeEditor::EditorMaterialDraftController::ConvertFixedMaterialToGraph(*FixedDraft);
			PF_CHECK(Tests, Converted && FixedDraft->Graph && FixedDraft->Graph->Nodes.front().Color == ExpectedGraphColor &&
				FixedDraft->BaseColorFactor.r == 1.0f && FixedDraft->BaseColorFactor.g == 1.0f &&
				FixedDraft->BaseColorFactor.b == 1.0f && FixedDraft->BaseColorFactor.a == BeforeConversion.BaseColorFactor.a);
			if (Converted)
			{
				PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, BeforeConversion));
				PF_CHECK(Tests, Documents.MarkEdited(Identity));
				Drafts.FinalizePendingEdits(false);
				PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession, PulseForgeEditor::EditorDocumentCommand::Undo));
				PF_CHECK(Tests, !FixedDraft->Graph && FixedDraft->BaseColorFactor == BeforeConversion.BaseColorFactor);
				PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession, PulseForgeEditor::EditorDocumentCommand::Redo));
				PF_CHECK(Tests, FixedDraft->Graph && FixedDraft->BaseColorFactor.r == 1.0f &&
					FixedDraft->BaseColorFactor.g == 1.0f && FixedDraft->BaseColorFactor.b == 1.0f);
				PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession, PulseForgeEditor::EditorDocumentCommand::Undo));
			}
		}
		PulseForge::MaterialGraphSource Graph;
		Graph.GraphID = PulseForge::UUID(20, 1);
		Graph.Nodes = {
			{ PulseForge::UUID(20, 2), PulseForge::MaterialGraphNodeKind::ColorConstant, 0.0f, {}, 80.0, 80.0 },
			{ PulseForge::UUID(20, 5), PulseForge::MaterialGraphNodeKind::PbrOutput, 0.0f, {}, 440.0, 80.0 },
			{ PulseForge::UUID(20, 6), PulseForge::MaterialGraphNodeKind::FloatConstant, 0.0f, {}, 80.0, 180.0 },
			{ PulseForge::UUID(20, 7), PulseForge::MaterialGraphNodeKind::FloatConstant, 0.0f, {}, 80.0, 0.0 },
			{ PulseForge::UUID(20, 8), PulseForge::MaterialGraphNodeKind::Add, 0.0f, {}, 320.0, 340.0 }
		};
		Graph.Nodes.front().Color = { 0.2f, 0.3f, 0.4f };
		Graph.Connections = {
			{ PulseForge::UUID(21, 3), PulseForge::UUID(20, 2), PulseForge::UUID(20, 5), 0 },
			{ PulseForge::UUID(21, 4), PulseForge::UUID(20, 6), PulseForge::UUID(20, 5), 1 },
			{ PulseForge::UUID(21, 5), PulseForge::UUID(20, 7), PulseForge::UUID(20, 8), 0 },
			{ PulseForge::UUID(21, 6), PulseForge::UUID(20, 6), PulseForge::UUID(20, 8), 1 }
		};
		const auto BeforeGraph = *Drafts.FindDraft(ProjectValue, Material->ID);
		const bool GraphEditStarted = Drafts.BeginEdit(ProjectValue, Material->ID, BeforeGraph);
		Drafts.FindDraft(ProjectValue, Material->ID)->Graph = Graph;
		Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorTexture = {};
		if (GraphEditStarted) PF_CHECK(Tests, Documents.MarkEdited(Identity));
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, MaterialSession->IsDirty() && Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession, PulseForgeEditor::EditorDocumentCommand::Undo));
		PF_CHECK(Tests, !Drafts.FindDraft(ProjectValue, Material->ID)->Graph.has_value());
		PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession, PulseForgeEditor::EditorDocumentCommand::Redo));
		PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == Graph);
		const bool GraphDocumentSaved = EditorRegistry.Save(*MaterialSession);
		if (!GraphDocumentSaved) std::cerr << "Graph Material save failed: " << Actions.SaveError << "\n";
		PF_CHECK(Tests, GraphDocumentSaved);
		auto SavedGraphSource = MaterialAssetService::LoadSourceSnapshot(
			Material->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
		PF_CHECK(Tests, SavedGraphSource && SavedGraphSource->Description.Graph == Graph &&
			SavedGraphSource->Description.BaseColorTexture.IsNil());
		{
			struct MaterialCanvasImGuiContext final
			{
				ImGuiContext* Context = ImGui::CreateContext();
				~MaterialCanvasImGuiContext() { if (Context) ImGui::DestroyContext(Context); }
			} ImGuiScope;
			PF_CHECK(Tests, ImGuiScope.Context != nullptr);
			if (ImGuiScope.Context)
			{
				PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EnableCanvasTestCapture(*MaterialSession);
				auto& IO = ImGui::GetIO();
				IO.IniFilename = nullptr;
				IO.LogFilename = nullptr;
				IO.DisplaySize = ImVec2(1440.0f, 1000.0f);
				IO.DeltaTime = 1.0f / 60.0f;
				IO.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
				IO.ConfigErrorRecoveryEnableAssert = false;
				IO.ConfigErrorRecoveryEnableTooltip = false;
				IO.ConfigInputTrickleEventQueue = false;
				bool SyntheticMouseDown = false;
				const auto DrawFrame = [&](std::optional<std::array<float, 2>> Pointer = std::nullopt,
					std::optional<bool> LeftDown = std::nullopt, bool Escape = false, bool Control = false,
					bool RightDown = false, bool RDown = false, ImGuiKey Key = ImGuiKey_None, bool KeyDown = false)
				{
					if (Pointer) IO.AddMousePosEvent((*Pointer)[0], (*Pointer)[1]);
					if (LeftDown)
					{
						IO.AddMouseButtonEvent(ImGuiMouseButton_Left, *LeftDown);
						SyntheticMouseDown = *LeftDown;
					}
					IO.AddMouseButtonEvent(ImGuiMouseButton_Right, RightDown);
					IO.AddKeyEvent(ImGuiMod_Ctrl, Control);
					IO.AddKeyEvent(ImGuiKey_R, RDown);
					if (Key != ImGuiKey_None) IO.AddKeyEvent(Key, KeyDown);
					IO.AddKeyEvent(ImGuiKey_Escape, Escape);
					ImGui::NewFrame();
					if (Pointer) IO.MousePos = ImVec2((*Pointer)[0], (*Pointer)[1]);
					IO.MouseDown[ImGuiMouseButton_Left] = SyntheticMouseDown;
					IO.MouseDown[ImGuiMouseButton_Right] = RightDown;
					IO.KeyCtrl = Control;
					auto* EscapeKey = ImGui::GetKeyData(ImGuiKey_Escape);
					EscapeKey->Down = Escape;
					EscapeKey->DownDuration = Escape ? 0.0f : -1.0f;
					auto* RKey = ImGui::GetKeyData(ImGuiKey_R);
					RKey->Down = RDown;
					RKey->DownDuration = RDown ? 0.0f : -1.0f;
					if (Key != ImGuiKey_None)
					{
						auto* Data = ImGui::GetKeyData(Key);
						Data->Down = KeyDown;
						Data->DownDuration = KeyDown ? 0.0f : -1.0f;
					}
					if (Escape) PF_CHECK(Tests, ImGui::IsKeyPressed(ImGuiKey_Escape));
					ImGui::SetNextWindowFocus();
					ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
					ImGui::SetNextWindowSize(IO.DisplaySize);
					ImGui::Begin("RegisteredMaterialCanvasHost", nullptr,
						ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
					ImGuiContext* const Context = ImGui::GetCurrentContext();
					const short HostBeginIDDepth = Context->CurrentWindowStack.back().StackSizesInBegin.SizeOfIDStack;
					PF_CHECK(Tests, EditorRegistry.DrawWorkspace(*MaterialSession));
					PF_CHECK(Tests, !ImGui::IsPopupOpen("GraphNodeSearch"));
					PF_CHECK(Tests, ImGui::GetCurrentWindow()->IDStack.Size == HostBeginIDDepth);
					ImGui::End();
					ImGui::Render();
				};
				const auto ReadFileBytes = [](const std::filesystem::path& Path) -> std::optional<std::string>
				{
					std::ifstream Input(Path, std::ios::binary);
					if (!Input) return std::nullopt;
					return std::string(std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>());
				};
				const uint64_t InitialCanvasDraws =
					PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*MaterialSession);
				const bool InitialCanUndo = Drafts.CanUndo(ProjectValue, Material->ID);
				const uint64_t InitialDraftRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
				const uint64_t InitialSessionRevision = MaterialSession->Revision;
				const MaterialGraphSource InitialCanvasGraph = *Drafts.FindDraft(ProjectValue, Material->ID)->Graph;
				const auto InitialCanvasBytes = MaterialAssetSerializer::Serialize(*Drafts.FindDraft(ProjectValue, Material->ID));
				const auto InitialSourceBytes = ReadFileBytes(Root / Material->ProjectRelativePath);
				DrawFrame(); DrawFrame(); DrawFrame();
				PF_CHECK(Tests, PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*MaterialSession) ==
					InitialCanvasDraws + 3);
				PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
				PF_CHECK(Tests, !MaterialSession->IsDirty());
				PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) == InitialDraftRevision);
				PF_CHECK(Tests, MaterialSession->Revision == InitialSessionRevision);
				PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == InitialCanvasGraph);
				PF_CHECK(Tests, Drafts.CanUndo(ProjectValue, Material->ID) == InitialCanUndo);
				const auto ConstantOutput = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
					*MaterialSession, PulseForge::UUID(20, 7), true);
				const auto AddInput = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
					*MaterialSession, PulseForge::UUID(20, 5), false, 2);
				const auto AddSecondInput = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
					*MaterialSession, PulseForge::UUID(20, 5), false, 1);
				const auto ColorOutput = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
					*MaterialSession, PulseForge::UUID(20, 2), true);
				PF_CHECK(Tests, ConstantOutput && AddInput && AddSecondInput && ColorOutput);
				if (ConstantOutput && AddInput && AddSecondInput && ColorOutput)
				{
					const auto CurrentPinScreenPosition = [&](PulseForge::UUID Node, bool Output, uint8_t Slot)
					{
						return PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(*MaterialSession,
							Node, Output, Slot);
					};
					DrawFrame(*AddInput);
					DrawFrame(*AddInput);
					const auto Drag = [&](const std::array<float, 2>& Start, const std::array<float, 2>& End,
						bool CancelAtEnd = false)
					{
						const auto* const BeforeDragDraft = Drafts.FindDraft(ProjectValue, Material->ID);
						const MaterialGraphSource BeforeDragGraph = BeforeDragDraft && BeforeDragDraft->Graph
							? *BeforeDragDraft->Graph : MaterialGraphSource{};
						const uint64_t BeforeDragRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
						const bool BeforeDragDirty = Drafts.IsDirty(ProjectValue, Material->ID);
						const bool BeforeDragCanUndo = Drafts.CanUndo(ProjectValue, Material->ID);
						DrawFrame(Start);
						const auto StartHover = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GetEmbeddedHoveredPin(*MaterialSession);
						DrawFrame(Start, true);
						DrawFrame(End, true);
						const auto EndHover = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GetEmbeddedHoveredPin(*MaterialSession);
						DrawFrame(End, true);
						if (CancelAtEnd) DrawFrame(End, std::nullopt, true);
						if (CancelAtEnd)
						{
							// Keep the physical-button state held after Escape. Cancellation belongs to
							// the gesture lifetime, not a short frame countdown.
							for (int Frame = 0; Frame < 12; ++Frame)
							{
								DrawFrame(End);
								const auto* const CurrentDraft = Drafts.FindDraft(ProjectValue, Material->ID);
								PF_CHECK(Tests, CurrentDraft && CurrentDraft->Graph == BeforeDragGraph &&
									Drafts.GetContentRevision(ProjectValue, Material->ID) == BeforeDragRevision &&
									Drafts.IsDirty(ProjectValue, Material->ID) == BeforeDragDirty &&
									Drafts.CanUndo(ProjectValue, Material->ID) == BeforeDragCanUndo);
							}
						}
						DrawFrame(End, false);
						DrawFrame();
						DrawFrame();
						DrawFrame();
						DrawFrame();
						return std::pair{ StartHover, EndHover };
					};
					const auto DragPins = [&](PulseForge::UUID StartNode, PulseForge::UUID EndNode,
						bool EndOutput, uint8_t EndSlot, bool CancelAtEnd = false)
					{
						DrawFrame();
						const auto Start = CurrentPinScreenPosition(StartNode, true, 0);
						const auto End = CurrentPinScreenPosition(EndNode, EndOutput, EndSlot);
						PF_CHECK(Tests, Start && End);
						if (Start && End)
						{
							const auto [ObservedStart, ObservedEnd] = Drag(*Start, *End, CancelAtEnd);
							if (ObservedStart != PulseForge::GetMaterialGraphPinID(StartNode, true, 0) ||
								ObservedEnd != PulseForge::GetMaterialGraphPinID(EndNode, EndOutput, EndSlot))
								std::cerr << "Material pin route missed " << StartNode.ToString() << " -> " << EndNode.ToString() <<
									" expected " << PulseForge::GetMaterialGraphPinID(StartNode, true, 0).ToString() << " -> " <<
									PulseForge::GetMaterialGraphPinID(EndNode, EndOutput, EndSlot).ToString() << " got " <<
									ObservedStart.ToString() << " -> " << ObservedEnd.ToString() << " at " << (*Start)[0] << "," <<
									(*Start)[1] << " -> " << (*End)[0] << "," << (*End)[1] << "\n";
							PF_CHECK(Tests, ObservedStart == PulseForge::GetMaterialGraphPinID(StartNode, true, 0));
							PF_CHECK(Tests, ObservedEnd == PulseForge::GetMaterialGraphPinID(EndNode, EndOutput, EndSlot));
						}
					};
					// Incompatible and same-direction previews are rejected without changing the source.
					const auto BeforeRejectedDrags = *Drafts.FindDraft(ProjectValue, Material->ID)->Graph;
					DragPins(PulseForge::UUID(20, 2), PulseForge::UUID(20, 5), false, 2);
					DragPins(PulseForge::UUID(20, 7), PulseForge::UUID(20, 2), true, 0);
					DragPins(PulseForge::UUID(20, 7), PulseForge::UUID(20, 5), false, 1);
					if (const auto CurrentConstantOutput = CurrentPinScreenPosition(PulseForge::UUID(20, 7), true, 0);
						CurrentConstantOutput)
						Drag(*CurrentConstantOutput, std::array<float, 2>{ 1400.0f, 900.0f });
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeRejectedDrags &&
						Drafts.GetContentRevision(ProjectValue, Material->ID) == InitialDraftRevision &&
						!Drafts.IsDirty(ProjectValue, Material->ID) && Drafts.CanUndo(ProjectValue, Material->ID) == InitialCanUndo);
					auto* const MaterialCanvas = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvas(*MaterialSession);
					auto* const MaterialGraphSession = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EmbeddedGraphSession(*MaterialSession);
					PF_CHECK(Tests, MaterialCanvas && MaterialGraphSession);
					if (MaterialCanvas && MaterialGraphSession)
					{
						const auto CheckPrimaryAdapterPublication = [&]
						{
							const auto Adapted = PulseForgeEditor::FromEditorMaterialGraph(
								PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetGraph(
									*MaterialCanvas, *MaterialGraphSession));
							const auto* Draft = Drafts.FindDraft(ProjectValue, Material->ID);
							PF_CHECK(Tests, Adapted.has_value() && Draft && Draft->Graph && *Adapted == *Draft->Graph);
						};
						const auto BeforeInputMove = *Drafts.FindDraft(ProjectValue, Material->ID)->Graph;
						const auto InputSource = CurrentPinScreenPosition(PulseForge::UUID(20, 5), false, 1);
						const auto InputTarget = CurrentPinScreenPosition(PulseForge::UUID(20, 5), false, 2);
						PF_CHECK(Tests, InputSource && InputTarget);
						if (InputSource && InputTarget)
						{
							DrawFrame(std::array<float, 2>{ -1000.0f, -1000.0f }, false);
							DrawFrame(std::array<float, 2>{ (*InputSource)[0] + 1.0f, (*InputSource)[1] }, true, false, true);
						const auto MoveStart = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
							*MaterialCanvas, *MaterialGraphSession);
							PF_CHECK(Tests, MoveStart.Active && MoveStart.CtrlDrag && MoveStart.Direction ==
								PulseForgeEditor::EditorGraphPinDirection::Input && MoveStart.MovingConnectionCount == 1);
						PF_CHECK(Tests, MoveStart.SourcePin == PulseForge::GetMaterialGraphPinID(
							PulseForge::UUID(20, 5), false, 1));
							if (MoveStart.Active)
							{
								DrawFrame(std::array<float, 2>{ (*InputSource)[0] + 1.0f, (*InputSource)[1] }, true);
								const auto ActiveInputTarget = CurrentPinScreenPosition(PulseForge::UUID(20, 5), false, 2);
								PF_CHECK(Tests, ActiveInputTarget.has_value());
								if (!ActiveInputTarget)
								{
									DrawFrame(std::array<float, 2>{ (*InputSource)[0] + 1.0f, (*InputSource)[1] }, true, true);
									DrawFrame(std::array<float, 2>{ (*InputSource)[0] + 1.0f, (*InputSource)[1] }, false);
								}
								else
								{
									DrawFrame(*ActiveInputTarget, true);
									const auto MovePreview = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
										*MaterialCanvas, *MaterialGraphSession);
									PF_CHECK(Tests, MovePreview.TargetAllowed && MovePreview.TargetPin ==
										PulseForge::GetMaterialGraphPinID(PulseForge::UUID(20, 5), false, 2));
									if (MovePreview.TargetAllowed && MovePreview.TargetPin ==
										PulseForge::GetMaterialGraphPinID(PulseForge::UUID(20, 5), false, 2))
									{
										DrawFrame(*ActiveInputTarget, false);
										const auto* MovedInputDraft = Drafts.FindDraft(ProjectValue, Material->ID);
										PF_CHECK(Tests, MovedInputDraft && MovedInputDraft->Graph &&
											MovedInputDraft->Graph->Connections[1].ID == PulseForge::UUID(21, 4) &&
											MovedInputDraft->Graph->Connections[1].InputSlot == 2 &&
											MovedInputDraft->Graph->Connections[3] == BeforeInputMove.Connections[3]);
										CheckPrimaryAdapterPublication();
										PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession,
											PulseForgeEditor::EditorDocumentCommand::Undo) &&
										Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeInputMove);
									}
									else
									{
										DrawFrame(*ActiveInputTarget, true, true); // Cancel and release a rejected preview cleanly.
										DrawFrame(*ActiveInputTarget, false);
										PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeInputMove);
									}
								}
							}
							else DrawFrame(std::array<float, 2>{ -1000.0f, -1000.0f }, false);
					}

					const auto BeforeOutputMove = *Drafts.FindDraft(ProjectValue, Material->ID)->Graph;
					const auto OutputSource = CurrentPinScreenPosition(PulseForge::UUID(20, 6), true, 0);
					const auto OutputTarget = CurrentPinScreenPosition(PulseForge::UUID(20, 7), true, 0);
					PF_CHECK(Tests, OutputSource && OutputTarget);
					if (OutputSource && OutputTarget)
					{
						DrawFrame(std::array<float, 2>{ (*OutputSource)[0] + 1.0f, (*OutputSource)[1] }, true, false, true);
						const auto MoveStart = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
							*MaterialCanvas, *MaterialGraphSession);
						PF_CHECK(Tests, MoveStart.Active && MoveStart.CtrlDrag && MoveStart.Direction ==
							PulseForgeEditor::EditorGraphPinDirection::Output && MoveStart.MovingConnectionCount == 2);
						if (MoveStart.Active)
						{
							DrawFrame(std::array<float, 2>{ (*OutputSource)[0] + 1.0f, (*OutputSource)[1] }, true);
							DrawFrame(*OutputTarget, true);
							const auto MovePreview = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
								*MaterialCanvas, *MaterialGraphSession);
							PF_CHECK(Tests, MovePreview.TargetAllowed && MovePreview.TargetPin ==
								PulseForge::GetMaterialGraphPinID(PulseForge::UUID(20, 7), true, 0));
							DrawFrame(*OutputTarget, false);
							const auto* MovedOutputDraft = Drafts.FindDraft(ProjectValue, Material->ID);
							PF_CHECK(Tests, MovedOutputDraft && MovedOutputDraft->Graph &&
								MovedOutputDraft->Graph->Connections[1].ID == PulseForge::UUID(21, 4) &&
								MovedOutputDraft->Graph->Connections[1].OutputNode == PulseForge::UUID(20, 7) &&
								MovedOutputDraft->Graph->Connections[3].ID == PulseForge::UUID(21, 6) &&
								MovedOutputDraft->Graph->Connections[3].OutputNode == PulseForge::UUID(20, 7) &&
								MovedOutputDraft->Graph->Connections[2] == BeforeOutputMove.Connections[2]);
							CheckPrimaryAdapterPublication();
							PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession,
								PulseForgeEditor::EditorDocumentCommand::Undo) &&
								Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeOutputMove);
						}
						else DrawFrame(std::array<float, 2>{ -1000.0f, -1000.0f }, false);
					}
					}
					DrawFrame(); DrawFrame();
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeRejectedDrags);
					const uint64_t StableSourceRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
					const bool StableSourceCanUndo = Drafts.CanUndo(ProjectValue, Material->ID);
					// Escape cancels a valid preview; the next fresh drag must remain usable.
					DragPins(PulseForge::UUID(20, 7), PulseForge::UUID(20, 5), false, 2, true);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeRejectedDrags &&
						Drafts.GetContentRevision(ProjectValue, Material->ID) == StableSourceRevision &&
						!Drafts.IsDirty(ProjectValue, Material->ID) && Drafts.CanUndo(ProjectValue, Material->ID) == StableSourceCanUndo);
					PF_CHECK(Tests, ReadFileBytes(Root / Material->ProjectRelativePath) == InitialSourceBytes);
					// A compatible preview may persist for several rendered frames; it is not a draft edit.
					DrawFrame(*CurrentPinScreenPosition(PulseForge::UUID(20, 7), true, 0), true);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == InitialCanvasGraph);
					DrawFrame(*CurrentPinScreenPosition(PulseForge::UUID(20, 5), false, 2), true);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == InitialCanvasGraph);
					DrawFrame(*CurrentPinScreenPosition(PulseForge::UUID(20, 5), false, 2), true);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == InitialCanvasGraph);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == InitialCanvasGraph);
					PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) == StableSourceRevision);
					PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
					PF_CHECK(Tests, Drafts.CanUndo(ProjectValue, Material->ID) == StableSourceCanUndo);
					PF_CHECK(Tests, ReadFileBytes(Root / Material->ProjectRelativePath) == InitialSourceBytes);
					DrawFrame(*CurrentPinScreenPosition(PulseForge::UUID(20, 5), false, 2), false);
					// The canvas publishes its Create stage after release, and the host
					// consumes that completed request on the following frame.
					DrawFrame();
					Drafts.FinalizePendingEdits(false);
					const auto* CommittedDraft = Drafts.FindDraft(ProjectValue, Material->ID);
					if (CommittedDraft && CommittedDraft->Graph &&
						CommittedDraft->Graph->Connections.size() != InitialCanvasGraph.Connections.size() + 1)
					{
						const auto Embedded = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EmbeddedConnectionCount(*MaterialSession);
						std::cerr << "Material shared graph drop diagnostic: " <<
							PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GetEmbeddedError(*MaterialSession) <<
							"; probe=" << PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GetEmbeddedLinkProbe(*MaterialSession) <<
							"; embedded connections=" << (Embedded ? *Embedded : 0) << "\n";
					}
					PF_CHECK(Tests, CommittedDraft && CommittedDraft->Graph &&
						CommittedDraft->Graph->Connections.size() == InitialCanvasGraph.Connections.size() + 1 &&
						Drafts.GetContentRevision(ProjectValue, Material->ID) == StableSourceRevision + 1 &&
						Drafts.IsDirty(ProjectValue, Material->ID) && MaterialSession->IsDirty() &&
						Drafts.CanUndo(ProjectValue, Material->ID));
					PulseForge::MaterialGraphConnection AcceptedConnection;
					if (CommittedDraft && CommittedDraft->Graph)
						AcceptedConnection = CommittedDraft->Graph->Connections.back();
					PF_CHECK(Tests, !AcceptedConnection.ID.IsNil() && AcceptedConnection.OutputNode == PulseForge::UUID(20, 7) &&
						AcceptedConnection.InputNode == PulseForge::UUID(20, 5) && AcceptedConnection.InputSlot == 2);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == InitialCanvasGraph &&
						!Drafts.IsDirty(ProjectValue, Material->ID) && !MaterialSession->IsDirty());
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*MaterialSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					CommittedDraft = Drafts.FindDraft(ProjectValue, Material->ID);
					PF_CHECK(Tests, CommittedDraft && CommittedDraft->Graph &&
						CommittedDraft->Graph->Connections.back() == AcceptedConnection);
					PF_CHECK(Tests, EditorRegistry.Save(*MaterialSession));
					const auto SavedAfterCanvasEdit = MaterialAssetService::LoadSourceSnapshot(
						Material->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
					PF_CHECK(Tests, SavedAfterCanvasEdit && SavedAfterCanvasEdit->Description.Graph &&
						SavedAfterCanvasEdit->Description.Graph->Connections.back() == AcceptedConnection &&
						!Drafts.IsDirty(ProjectValue, Material->ID) && !MaterialSession->IsDirty());
					const auto SavedEditBytes = ReadFileBytes(Root / Material->ProjectRelativePath);
					PF_CHECK(Tests, SavedEditBytes.has_value());
					PF_CHECK(Tests, Drafts.Reload(ProjectValue, Material->ID, Documents).has_value());
					const auto* ReopenedDraft = Drafts.FindDraft(ProjectValue, Material->ID);
					PF_CHECK(Tests, ReopenedDraft && ReopenedDraft->Graph &&
						ReopenedDraft->Graph->Connections.back() == AcceptedConnection && !Drafts.IsDirty(ProjectValue, Material->ID));
					PF_CHECK(Tests, ReadFileBytes(Root / Material->ProjectRelativePath) == SavedEditBytes);
					// Repeating the committed endpoints is rejected by the Material graph's duplicate/cardinality policy.
					const auto BeforeDuplicate = *ReopenedDraft->Graph;
					const uint64_t BeforeDuplicateRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
					DragPins(PulseForge::UUID(20, 7), PulseForge::UUID(20, 5), false, 2);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == BeforeDuplicate);
					PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) == BeforeDuplicateRevision);
					PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
					const auto SavedGraphAfterReopen = *Drafts.FindDraft(ProjectValue, Material->ID)->Graph;
					const uint64_t SavedRevisionAfterReopen = Drafts.GetContentRevision(ProjectValue, Material->ID);
					PF_CHECK(Tests, Documents.Close(Identity, PulseForgeEditor::EditorDocumentCloseChoice::Discard, {},
						[](const auto&) { return true; }) == PulseForgeEditor::EditorDocumentCloseStatus::Closed);
					auto ReopenedSessionResult = Documents.Open(Identity, Material->ProjectRelativePath, "draft.material",
						PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip);
					PF_CHECK(Tests, ReopenedSessionResult.has_value());
					if (ReopenedSessionResult)
					{
						MaterialSession = Documents.Find(Identity);
						PF_CHECK(Tests, MaterialSession && MaterialEditor.Open(*MaterialSession, MaterialContext));
						if (MaterialSession)
						{
							const auto ReopenedDrawCount =
								PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*MaterialSession);
							DrawFrame(); DrawFrame(); DrawFrame();
							PF_CHECK(Tests, PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*MaterialSession) ==
								ReopenedDrawCount + 3);
							PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == SavedGraphAfterReopen &&
								Drafts.GetContentRevision(ProjectValue, Material->ID) == SavedRevisionAfterReopen &&
								!Drafts.IsDirty(ProjectValue, Material->ID) && !MaterialSession->IsDirty());
							PF_CHECK(Tests, ReadFileBytes(Root / Material->ProjectRelativePath) == SavedEditBytes);

							// Open a second graph-backed Material and switch between both registered
							// canvases on the same ImGui context. Their graph and dirty state stay local.
							PulseForge::MaterialGraphSource OtherGraph;
							OtherGraph.GraphID = PulseForge::UUID(30, 1);
							OtherGraph.Nodes = {
								{ PulseForge::UUID(30, 2), PulseForge::MaterialGraphNodeKind::ColorConstant, 0.0f, {}, 80.0, 80.0 },
				{ PulseForge::UUID(30, 3), PulseForge::MaterialGraphNodeKind::PbrOutput, 0.0f, {}, 440.0, 80.0 }
							};
						OtherGraph.Nodes.front().Color = { 0.7f, 0.1f, 0.2f };
						OtherGraph.Connections = {
							{ PulseForge::UUID(30, 4), PulseForge::UUID(30, 2), PulseForge::UUID(30, 3), 0 }
						};
						auto OtherMaterial = MaterialAssetService::Create(ProjectValue.GetAssetRegistry(),
							ProjectValue.GetRootPath(), "Assets/Materials/CanvasSwitch.material", Initial);
						PF_CHECK(Tests, OtherMaterial.has_value());
						if (OtherMaterial)
						{
							auto OtherDescription = Initial;
							OtherDescription.Graph = OtherGraph;
							OtherDescription.BaseColorTexture = {};
							PF_CHECK(Tests, MaterialAssetService::Save(OtherMaterial->ID, ProjectValue.GetRootPath(),
								ProjectValue.GetAssetRegistry(), OtherDescription).has_value());
							const PulseForgeEditor::EditorDocumentIdentity OtherIdentity{ ProjectValue.GetDescription().ID,
								OtherMaterial->ID, PulseForgeEditor::EditorDocumentKind::Material };
							auto OtherSessionResult = Documents.Open(OtherIdentity, OtherMaterial->ProjectRelativePath,
								"CanvasSwitch.material", PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip);
							PF_CHECK(Tests, OtherSessionResult.has_value());
							if (OtherSessionResult)
							{
								auto* OtherSession = Documents.Find(OtherIdentity);
								PF_CHECK(Tests, OtherSession && MaterialEditor.Open(*OtherSession,
									{ OtherIdentity, ProjectValue.GetRootPath(), OtherMaterial->ProjectRelativePath,
										"CanvasSwitch.material", &ProjectValue.GetAssetRegistry() }));
								if (OtherSession)
								{
									const uint64_t MainDraws =
										PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*MaterialSession);
									const uint64_t OtherDraws =
										PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*OtherSession);
									const auto DrawOtherFrame = [&]
									{
										ImGui::NewFrame();
										ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
										ImGui::SetNextWindowSize(IO.DisplaySize);
										ImGui::Begin("RegisteredOtherMaterialCanvasHost", nullptr,
											ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
										PF_CHECK(Tests, EditorRegistry.DrawWorkspace(*OtherSession));
										PF_CHECK(Tests, !ImGui::IsPopupOpen("GraphNodeSearch"));
										ImGui::End();
										ImGui::Render();
									};
									DrawFrame();
									DrawOtherFrame();
									DrawFrame();
									PF_CHECK(Tests,
										PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*MaterialSession) == MainDraws + 2 &&
										PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvasDrawCount(*OtherSession) == OtherDraws + 1);
									PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->Graph == SavedGraphAfterReopen &&
										Drafts.FindDraft(ProjectValue, OtherMaterial->ID)->Graph == OtherGraph &&
										!Drafts.IsDirty(ProjectValue, Material->ID) && !Drafts.IsDirty(ProjectValue, OtherMaterial->ID));
								PF_CHECK(Tests, Documents.Close(OtherIdentity,
									PulseForgeEditor::EditorDocumentCloseChoice::Discard, {}, [](const auto&) { return true; }) ==
									PulseForgeEditor::EditorDocumentCloseStatus::Closed);
							}
						}
						}
					}
				}
				PF_CHECK(Tests, InitialCanvasBytes.has_value());

			// Exercise the same shared canvas through a second saved Material document. The source
			// graph deliberately includes every Material node kind, fan-out, typed reroutes, and UV
			// sampling so these gestures also validate the DTO adapter and Material-owned history.
			MaterialGraphSource GestureSource;
			GestureSource.GraphID = PulseForge::UUID(40, 1);
			const auto AddGestureNode = [&GestureSource](uint64_t ID, MaterialGraphNodeKind Kind, double X, double Y)
			{
				MaterialGraphNode Node;
				Node.ID = PulseForge::UUID(40, ID);
				Node.Kind = Kind;
				Node.X = X;
				Node.Y = Y;
				GestureSource.Nodes.push_back(std::move(Node));
				return GestureSource.Nodes.back().ID;
			};
			const auto ColorNode = AddGestureNode(2, MaterialGraphNodeKind::ColorConstant, 40.0, 70.0);
			GestureSource.Nodes.back().Color = { 0.15f, 0.45f, 0.85f };
			const auto OutputNode = AddGestureNode(3, MaterialGraphNodeKind::PbrOutput, 760.0, 80.0);
			const auto ScalarA = AddGestureNode(4, MaterialGraphNodeKind::FloatConstant, 40.0, 270.0);
			GestureSource.Nodes.back().Value = 0.25f;
			const auto ScalarB = AddGestureNode(5, MaterialGraphNodeKind::FloatConstant, 40.0, 440.0);
			GestureSource.Nodes.back().Value = 0.75f;
			const auto Parameter = AddGestureNode(6, MaterialGraphNodeKind::FloatParameter, 40.0, 610.0);
			GestureSource.Nodes.back().Value = 0.5f;
			GestureSource.Nodes.back().ParameterName = "GestureFactor";
			const auto AddNode = AddGestureNode(7, MaterialGraphNodeKind::Add, 300.0, 300.0);
			const auto MultiplyNode = AddGestureNode(8, MaterialGraphNodeKind::Multiply, 520.0, 300.0);
			const auto FloatReroute = AddGestureNode(9, MaterialGraphNodeKind::Reroute, 660.0, 360.0);
			const auto UVNode = AddGestureNode(10, MaterialGraphNodeKind::UV0, 40.0, 760.0);
			const auto TextureNode = AddGestureNode(11, MaterialGraphNodeKind::BaseColorTextureSample, 320.0, 740.0);
			const auto ColorReroute = AddGestureNode(12, MaterialGraphNodeKind::Reroute, 430.0, 100.0);
			const auto SecondColor = AddGestureNode(14, MaterialGraphNodeKind::ColorConstant, 40.0, 900.0);
		GestureSource.Nodes.back().Color = { 0.8f, 0.2f, 0.1f };
			const auto ScalarFree = AddGestureNode(15, MaterialGraphNodeKind::FloatConstant, 240.0, 820.0);
		GestureSource.Nodes.back().Value = 0.33f;
			const auto AddGestureLink = [&GestureSource](uint64_t ID, PulseForge::UUID From,
				PulseForge::UUID To, uint8_t Slot)
				{ GestureSource.Connections.push_back({ PulseForge::UUID(41, ID), From, To, Slot }); };
			AddGestureLink(1, ColorNode, ColorReroute, 0);
			AddGestureLink(2, ColorReroute, OutputNode, 0);
			AddGestureLink(3, ScalarA, OutputNode, 1);
			AddGestureLink(4, ScalarA, AddNode, 0);
			AddGestureLink(5, ScalarB, AddNode, 1);
			AddGestureLink(6, AddNode, MultiplyNode, 0);
			AddGestureLink(7, Parameter, MultiplyNode, 1);
			AddGestureLink(8, MultiplyNode, FloatReroute, 0);
			AddGestureLink(9, FloatReroute, OutputNode, 2);
			AddGestureLink(10, UVNode, TextureNode, 0);
			const auto GestureValidation = ValidateMaterialGraphSource(GestureSource);
			if (!GestureValidation.IsValid())
				for (const auto& Diagnostic : GestureValidation.Diagnostics)
					std::cerr << "Registered Material gesture fixture: " << Diagnostic.Message << "\n";
			PF_CHECK(Tests, GestureValidation.IsValid());
			auto GestureMaterial = MaterialAssetService::Create(ProjectValue.GetAssetRegistry(),
				ProjectValue.GetRootPath(), "Assets/Materials/SharedGestures.material", Initial);
			PF_CHECK(Tests, GestureMaterial.has_value());
			if (GestureMaterial)
			{
				auto GestureDescription = Initial;
				GestureDescription.Graph = GestureSource;
				GestureDescription.BaseColorTexture = {};
				const auto GestureSaved = MaterialAssetService::Save(GestureMaterial->ID, ProjectValue.GetRootPath(),
					ProjectValue.GetAssetRegistry(), GestureDescription);
				if (!GestureSaved) std::cerr << "Could not save registered Material gesture fixture: " << GestureSaved.error().Message << "\n";
				PF_CHECK(Tests, GestureSaved.has_value());
				const PulseForgeEditor::EditorDocumentIdentity GestureIdentity{ ProjectValue.GetDescription().ID,
					GestureMaterial->ID, PulseForgeEditor::EditorDocumentKind::Material };
				auto GestureOpened = Documents.Open(GestureIdentity, GestureMaterial->ProjectRelativePath,
					"SharedGestures.material", PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip);
				PF_CHECK(Tests, GestureOpened.has_value());
				if (GestureOpened)
				{
					auto* GestureSession = Documents.Find(GestureIdentity);
					const PulseForgeEditor::EditorDocumentEditorContext GestureContext{ GestureIdentity,
						ProjectValue.GetRootPath(), GestureMaterial->ProjectRelativePath, "SharedGestures.material",
						&ProjectValue.GetAssetRegistry() };
					PF_CHECK(Tests, GestureSession && MaterialEditor.Open(*GestureSession, GestureContext));
					if (GestureSession)
					{
						PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EnableCanvasTestCapture(*GestureSession);
						auto* const GestureCanvas = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvas(*GestureSession);
						auto* const Embedded = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EmbeddedGraphSession(*GestureSession);
						PF_CHECK(Tests, GestureCanvas && Embedded && Embedded->EditorState != nullptr);
						if (GestureCanvas && Embedded)
						{
							PulseForgeEditor::EditorGraphDocumentEditorTestAccess::CapturePresentation(
								*GestureCanvas, *Embedded, true);
							auto& Platform = ImGui::GetPlatformIO();
							Platform.Platform_GetClipboardTextFn = GetMaterialGraphTestClipboard;
							Platform.Platform_SetClipboardTextFn = SetMaterialGraphTestClipboard;
							MaterialGraphTestClipboard.clear();
							bool FocusGestureHost = true;
								bool PreviousGestureRDown = false;
							const auto DrawGestureFrame = [&](ImVec2 Pointer, bool LeftDown = false,
								bool RightDown = false, bool Control = false, bool Escape = false,
								bool RDown = false, ImGuiKey Key = ImGuiKey_None, bool KeyDown = false,
								std::string_view Text = {})
							{
								IO.DisplaySize = ImVec2(1440.0f, 1800.0f);
								IO.DeltaTime = 1.0f / 60.0f;
								IO.AddMousePosEvent(Pointer.x, Pointer.y);
								IO.AddMouseButtonEvent(ImGuiMouseButton_Left, LeftDown);
								IO.AddMouseButtonEvent(ImGuiMouseButton_Right, RightDown);
								IO.AddKeyEvent(ImGuiKey_Escape, Escape);
								IO.AddKeyEvent(ImGuiKey_R, RDown);
								IO.AddKeyEvent(ImGuiMod_Ctrl, Control);
								if (Key != ImGuiKey_None) IO.AddKeyEvent(Key, KeyDown);
								if (!Text.empty())
								{
									const std::string Characters(Text);
									IO.AddInputCharactersUTF8(Characters.c_str());
								}
								const bool PreviousTrickle = IO.ConfigInputTrickleEventQueue;
								IO.ConfigInputTrickleEventQueue = false;
								ImGui::NewFrame();
								IO.ConfigInputTrickleEventQueue = PreviousTrickle;
								IO.MousePos = Pointer;
								IO.MouseDown[ImGuiMouseButton_Left] = LeftDown;
								IO.MouseDown[ImGuiMouseButton_Right] = RightDown;
								IO.KeyCtrl = Control;
								for (const auto [TestKey, Down] : { std::pair{ ImGuiKey_Escape, Escape },
									std::pair{ ImGuiKey_R, RDown }, std::pair{ Key, KeyDown } })
									if (TestKey != ImGuiKey_None)
									{
										auto* Data = ImGui::GetKeyData(TestKey);
										Data->Down = Down;
											if (TestKey == ImGuiKey_R)
											{
												if (!Down) Data->DownDuration = -1.0f;
												else if (!PreviousGestureRDown) Data->DownDuration = 0.0f;
												PreviousGestureRDown = Down;
											}
											else Data->DownDuration = Down ? 0.0f : -1.0f;
									}
								if (FocusGestureHost)
								{
									ImGui::SetNextWindowFocus();
									FocusGestureHost = false;
								}
								ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
								ImGui::SetNextWindowSize(IO.DisplaySize);
								ImGui::Begin("RegisteredMaterialGestureHost", nullptr,
									ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
								PF_CHECK(Tests, EditorRegistry.DrawWorkspace(*GestureSession));
								ImGui::End();
								ImGui::Render();
							};
							const auto CanvasGraph = [&]
							{
								return PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetGraph(*GestureCanvas, *Embedded);
							};
							const auto MaterialDraftGraph = [&]() -> const MaterialGraphSource*
							{
								const auto* Draft = Drafts.FindDraft(ProjectValue, GestureMaterial->ID);
								return Draft && Draft->Graph ? &*Draft->Graph : nullptr;
							};
							const auto CheckAdapterPublication = [&]
							{
								const auto Adapted = PulseForgeEditor::FromEditorMaterialGraph(CanvasGraph());
								PF_CHECK(Tests, Adapted.has_value() && MaterialDraftGraph() && *Adapted == *MaterialDraftGraph());
							};
							DrawGestureFrame(ImVec2(900.0f, 850.0f));
							CheckAdapterPublication();
							PF_CHECK(Tests, CanvasGraph().Nodes.size() == GestureSource.Nodes.size() &&
								CanvasGraph().Connections.size() == GestureSource.Connections.size());
							const auto StableBeforeIdle = CanvasGraph();
							DrawGestureFrame(ImVec2(900.0f, 850.0f));
							DrawGestureFrame(ImVec2(900.0f, 850.0f));
							PF_CHECK(Tests, CanvasGraph() == StableBeforeIdle && !Drafts.IsDirty(ProjectValue, GestureMaterial->ID));
							PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetCanvasSettings(*GestureCanvas, *Embedded,
								"{\"view\":{\"scroll\":{\"x\":-73.0,\"y\":54.0},\"zoom\":0.72}}");
							DrawGestureFrame(ImVec2(900.0f, 850.0f));
							struct MaterialSearchResult final
							{
								std::string Type;
								PulseForge::UUID NodeID;
								PulseForgeEditor::EditorGraphVector3 Placement;
							};
							const auto SearchAndChoose = [&](PulseForge::UUID SourcePin, ImVec2 Drop,
								std::string_view ExpectedType) -> MaterialSearchResult
							{
								const auto Before = CanvasGraph();
				std::optional<ImVec2> SourceScreen;
				for (const auto& Node : Before.Nodes)
				{
					for (const bool Output : { false, true })
						for (uint8_t Slot = 0; Slot < 8; ++Slot)
							if (PulseForge::GetMaterialGraphPinID(Node.ID, Output, Slot) == SourcePin)
								if (const auto Point = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
									*GestureSession, Node.ID, Output, Slot))
									SourceScreen = ImVec2((*Point)[0], (*Point)[1]);
				}
				PF_CHECK(Tests, SourceScreen.has_value());
				if (!SourceScreen) return {};
				const auto DraftRevisionBeforePreview = Drafts.GetContentRevision(ProjectValue, GestureMaterial->ID);
				const uint64_t SessionRevisionBeforePreview = GestureSession->Revision;
				const auto CanvasBounds = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetCanvasScreenBounds(
					*GestureCanvas, *Embedded);
				const auto IsBackground = [&](ImVec2 Point)
				{
					DrawGestureFrame(Point);
					return PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
						*GestureCanvas, *Embedded).PointerInCanvasBackground;
				};
			bool FoundBackground = IsBackground(Drop);
			if (!FoundBackground)
			{
				float BestDistance = (std::numeric_limits<float>::max)();
				for (float Y = static_cast<float>(CanvasBounds.Minimum.Y + 32.0);
					Y < static_cast<float>(CanvasBounds.Maximum.Y - 32.0); Y += 64.0f)
					for (float X = static_cast<float>(CanvasBounds.Minimum.X + 32.0);
						X < static_cast<float>(CanvasBounds.Maximum.X - 32.0); X += 64.0f)
					{
						const float DX = X - Drop.x;
						const float DY = Y - Drop.y;
						const float Distance = DX * DX + DY * DY;
						if (Distance >= BestDistance) continue;
						if (IsBackground(ImVec2(X, Y)))
						{
							Drop = ImVec2(X, Y);
							BestDistance = Distance;
							FoundBackground = true;
						}
					}
			}
			PF_CHECK(Tests, FoundBackground && CanvasBounds.Maximum.X > CanvasBounds.Minimum.X &&
				CanvasBounds.Maximum.Y > CanvasBounds.Minimum.Y);
			if (!FoundBackground) return {};
			const auto Placement = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::ScreenToCanvas(
				*GestureCanvas, *Embedded, { Drop.x, Drop.y });
			DrawGestureFrame(*SourceScreen);
			PF_CHECK(Tests, PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetLastHoveredPin(
				*GestureCanvas, *Embedded) == SourcePin);
			DrawGestureFrame(*SourceScreen, true);
			for (int Step = 1; Step <= 12; ++Step)
			{
				const float T = static_cast<float>(Step) / 12.0f;
				DrawGestureFrame(ImVec2(SourceScreen->x + (Drop.x - SourceScreen->x) * T,
					SourceScreen->y + (Drop.y - SourceScreen->y) * T), true);
			}
			DrawGestureFrame(Drop, true);
			DrawGestureFrame(Drop, false);
			DrawGestureFrame(Drop);
								const auto Search = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
									*GestureCanvas, *Embedded);
			PF_CHECK(Tests, Search.SearchActive && Search.ContextualSearchOpen &&
									!Search.SearchActionTypeKeys.empty());
			PF_CHECK(Tests, CanvasGraph() == Before && Drafts.GetContentRevision(ProjectValue, GestureMaterial->ID) ==
				DraftRevisionBeforePreview && GestureSession->Revision == SessionRevisionBeforePreview &&
				Drafts.IsDirty(ProjectValue, GestureMaterial->ID) == GestureSession->IsDirty());
								PF_CHECK(Tests, Search.FirstSearchResultBounds.Maximum.X > Search.FirstSearchResultBounds.Minimum.X &&
									Search.FirstSearchResultBounds.Maximum.Y > Search.FirstSearchResultBounds.Minimum.Y);
								const auto Action = std::find(Search.SearchActionTypeKeys.begin(), Search.SearchActionTypeKeys.end(), ExpectedType);
								if (Action == Search.SearchActionTypeKeys.end())
								{
									DrawGestureFrame(Drop, false, false, false, true);
									DrawGestureFrame(Drop);
									return {};
								}
								const size_t Index = static_cast<size_t>(std::distance(Search.SearchActionTypeKeys.begin(), Action));
								const double RowHeight = Search.FirstSearchResultBounds.Maximum.Y -
									Search.FirstSearchResultBounds.Minimum.Y;
								const ImVec2 ResultPoint(static_cast<float>((Search.FirstSearchResultBounds.Minimum.X +
									Search.FirstSearchResultBounds.Maximum.X) * 0.5),
									static_cast<float>(Search.FirstSearchResultBounds.Minimum.Y + (Index + 0.5) * RowHeight));
								DrawGestureFrame(ResultPoint);
								DrawGestureFrame(ResultPoint, true);
								DrawGestureFrame(ResultPoint, false);
								DrawGestureFrame(Drop);
								CheckAdapterPublication();
								const auto After = CanvasGraph();
								const auto Created = std::find_if(After.Nodes.begin(), After.Nodes.end(), [&Before](const auto& Node)
								{
									return std::none_of(Before.Nodes.begin(), Before.Nodes.end(),
										[&Node](const auto& Existing) { return Existing.ID == Node.ID; });
								});
				return Created == After.Nodes.end() ? MaterialSearchResult{} : MaterialSearchResult{
					Created->TypeKey, Created->ID, { Placement.X, Placement.Y, 0.0 } };
							};
							const auto FindPinID = [](const PulseForgeEditor::EditorGraph& Graph,
								PulseForge::UUID NodeID, std::string_view Key)
							{
								const auto Node = std::find_if(Graph.Nodes.begin(), Graph.Nodes.end(),
									[NodeID](const auto& Candidate) { return Candidate.ID == NodeID; });
								if (Node == Graph.Nodes.end()) return PulseForge::UUID{};
								const auto Pin = std::find_if(Node->Pins.begin(), Node->Pins.end(),
									[Key](const auto& Candidate) { return Candidate.Key == Key; });
								return Pin == Node->Pins.end() ? PulseForge::UUID{} : Pin->ID;
							};
							const auto InitialGraph = CanvasGraph();
							const PulseForge::UUID SearchScalarBOutput = FindPinID(InitialGraph, ScalarB, "value");
							PF_CHECK(Tests, !SearchScalarBOutput.IsNil());
							const auto SearchDrop = ImVec2(1000.0f, 600.0f);
							const auto BeforeOutputSearch = CanvasGraph();
							const auto AddSearch = SearchAndChoose(SearchScalarBOutput, SearchDrop, "pulseforge.material.add");
							const auto AfterOutputSearch = CanvasGraph();
							PF_CHECK(Tests, AddSearch.Type == "pulseforge.material.add" &&
								AfterOutputSearch.Nodes.size() == BeforeOutputSearch.Nodes.size() + 1 &&
								AfterOutputSearch.Connections.size() == BeforeOutputSearch.Connections.size() + 1);
							const auto BeforeSecondOutputSearch = CanvasGraph();
							const auto SecondOutputSearch = SearchAndChoose(SearchScalarBOutput, ImVec2(1150.0f, 690.0f),
								"pulseforge.material.pbr-output");
							PF_CHECK(Tests, SecondOutputSearch.Type.empty() && CanvasGraph() == BeforeSecondOutputSearch);
							const auto CreatedAdd = std::find_if(AfterOutputSearch.Nodes.begin(), AfterOutputSearch.Nodes.end(),
								[&AddSearch](const auto& Node) { return Node.ID == AddSearch.NodeID; });
							PF_CHECK(Tests, CreatedAdd != AfterOutputSearch.Nodes.end());
							if (CreatedAdd != AfterOutputSearch.Nodes.end())
							{
								PF_CHECK(Tests, std::abs(CreatedAdd->X - AddSearch.Placement.X) < 0.01 &&
									std::abs(CreatedAdd->Y - AddSearch.Placement.Y) < 0.01);
								const auto FreeInput = std::find_if(CreatedAdd->Pins.begin(), CreatedAdd->Pins.end(),
									[&AfterOutputSearch](const auto& Pin)
									{
										return Pin.Direction == PulseForgeEditor::EditorGraphPinDirection::Input &&
											std::none_of(AfterOutputSearch.Connections.begin(), AfterOutputSearch.Connections.end(),
											[&Pin](const auto& Link) { return Link.InputPin == Pin.ID; });
									});
								PF_CHECK(Tests, FreeInput != CreatedAdd->Pins.end());
								if (FreeInput != CreatedAdd->Pins.end())
								{
									const PulseForge::UUID AddInput = FreeInput->ID;
									const auto BeforeInputSearch = CanvasGraph();
									const auto ConstantSearch = SearchAndChoose(AddInput, ImVec2(750.0f, 400.0f),
										"pulseforge.material.float-constant");
									const auto AfterInputSearch = CanvasGraph();
									PF_CHECK(Tests, ConstantSearch.Type == "pulseforge.material.float-constant" &&
										AfterInputSearch.Nodes.size() == BeforeInputSearch.Nodes.size() + 1 &&
										AfterInputSearch.Connections.size() == BeforeInputSearch.Connections.size() + 1);
									const auto InputLink = std::find_if(AfterInputSearch.Connections.begin(), AfterInputSearch.Connections.end(),
										[&](const auto& Link) { return Link.OutputPin == FindPinID(AfterInputSearch, ConstantSearch.NodeID, "value") &&
										Link.InputPin == AddInput; });
									PF_CHECK(Tests, InputLink != AfterInputSearch.Connections.end());
								}
							}
							const PulseForge::UUID ColorOutput = FindPinID(CanvasGraph(), ColorNode, "color");
							const auto ColorSearch = SearchAndChoose(ColorOutput, ImVec2(930.0f, 550.0f),
								"pulseforge.reroute.color");
							const auto ColorGraph = CanvasGraph();
							const auto ColorKnot = std::find_if(ColorGraph.Nodes.begin(), ColorGraph.Nodes.end(),
								[&ColorSearch](const auto& Node) { return Node.ID == ColorSearch.NodeID; });
							PF_CHECK(Tests, ColorSearch.Type == "pulseforge.reroute.color" && ColorKnot != ColorGraph.Nodes.end() &&
								FindPinID(ColorGraph, ColorSearch.NodeID, "in") != PulseForge::UUID{});
							const PulseForge::UUID UVOutput = FindPinID(ColorGraph, UVNode, "uv");
							const auto TextureSearch = SearchAndChoose(UVOutput, ImVec2(980.0f, 530.0f),
								"pulseforge.material.base-color-sample");
							const auto TextureGraph = CanvasGraph();
							const auto UVLink = std::find_if(TextureGraph.Connections.begin(), TextureGraph.Connections.end(),
								[&](const auto& Link) { return Link.OutputPin == UVOutput &&
									Link.InputPin == FindPinID(TextureGraph, TextureSearch.NodeID, "uv"); });
							PF_CHECK(Tests, TextureSearch.Type == "pulseforge.material.base-color-sample" &&
								UVLink != TextureGraph.Connections.end());
							const auto UVRerouteSearch = SearchAndChoose(UVOutput, ImVec2(890.0f, 430.0f),
								"pulseforge.reroute.uv");
							const auto UVRerouteGraph = CanvasGraph();
							PF_CHECK(Tests, UVRerouteSearch.Type == "pulseforge.reroute.uv" &&
								std::any_of(UVRerouteGraph.Connections.begin(), UVRerouteGraph.Connections.end(),
									[&](const auto& Link)
									{
										return Link.OutputPin == UVOutput &&
											Link.InputPin == FindPinID(UVRerouteGraph, UVRerouteSearch.NodeID, "in");
									}));
							const auto SecondAddSearch = SearchAndChoose(SearchScalarBOutput, ImVec2(1200.0f, 850.0f),
								"pulseforge.material.add");
							const auto WithSecondAdd = CanvasGraph();
							const PulseForge::UUID SecondAddA = FindPinID(WithSecondAdd, SecondAddSearch.NodeID, "a");
							const PulseForge::UUID SecondAddB = FindPinID(WithSecondAdd, SecondAddSearch.NodeID, "b");
							const PulseForge::UUID OriginalAddB = FindPinID(WithSecondAdd, AddNode, "b");
							PF_CHECK(Tests, SecondAddSearch.Type == "pulseforge.material.add" && !SecondAddA.IsNil() &&
								!SecondAddB.IsNil() && !OriginalAddB.IsNil() && std::count_if(WithSecondAdd.Connections.begin(),
								WithSecondAdd.Connections.end(), [SearchScalarBOutput](const auto& Link)
								{ return Link.OutputPin == SearchScalarBOutput; }) == 3);
							const auto SecondAddInputSearch = SearchAndChoose(SecondAddB, ImVec2(900.0f, 650.0f),
								"pulseforge.material.float-constant");
							const auto AfterSecondAddInputSearch = CanvasGraph();
							PF_CHECK(Tests, SecondAddInputSearch.Type == "pulseforge.material.float-constant" &&
								AfterSecondAddInputSearch.Nodes.size() == WithSecondAdd.Nodes.size() + 1 &&
								AfterSecondAddInputSearch.Connections.size() == WithSecondAdd.Connections.size() + 1);
							const auto SearchCreatedConstant = std::find_if(AfterSecondAddInputSearch.Nodes.begin(),
								AfterSecondAddInputSearch.Nodes.end(), [&WithSecondAdd](const auto& Node)
								{
									return std::none_of(WithSecondAdd.Nodes.begin(), WithSecondAdd.Nodes.end(),
										[&Node](const auto& Existing) { return Existing.ID == Node.ID; });
								});
							PF_CHECK(Tests, SearchCreatedConstant != AfterSecondAddInputSearch.Nodes.end());
							CheckAdapterPublication();
							PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
								PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == WithSecondAdd);
							PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
								PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterSecondAddInputSearch);
							CheckAdapterPublication();
							DrawGestureFrame(ImVec2(900.0f, 850.0f));
							const auto PresentedNode = [&](PulseForge::UUID NodeID)
							{
								const auto Presentation = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPresentation(
									*GestureCanvas, *Embedded);
								const auto Node = std::find_if(Presentation.begin(), Presentation.end(), [NodeID](const auto& Value)
									{ return Value.NodeID == NodeID; });
								return Node == Presentation.end()
								? std::optional<PulseForgeEditor::EditorGraphCanvasNodePresentation>{}
								: std::optional<PulseForgeEditor::EditorGraphCanvasNodePresentation>{ *Node };
							};
							const auto ColorKnotPresentation = PresentedNode(ColorSearch.NodeID);
							PF_CHECK(Tests, ColorKnotPresentation.has_value());
							if (ColorKnotPresentation)
								PF_CHECK(Tests, ColorKnotPresentation->IsReroute && ColorKnotPresentation->Size.X <= 40.0 &&
									ColorKnotPresentation->Size.Y <= 30.0 && ColorKnotPresentation->Pins.size() == 2);

							// Reconnect one precise saved-Material wire through the shared canvas popup.
							// The alternate scalar output is free, while the original scalar still feeds
							// the arithmetic node through a sibling connection.
							const auto BeforeMaterialReconnect = CanvasGraph();
							const PulseForge::UUID MaterialReconnectID = PulseForge::UUID(41, 3);
							const auto OriginalMaterialLink = std::find_if(BeforeMaterialReconnect.Connections.begin(),
								BeforeMaterialReconnect.Connections.end(), [MaterialReconnectID](const auto& Link)
								{ return Link.ID == MaterialReconnectID; });
							PF_CHECK(Tests, OriginalMaterialLink != BeforeMaterialReconnect.Connections.end());
							const auto MaterialPinScreen = [&](PulseForge::UUID Node, bool Output, uint8_t Slot)
							{
								const auto Point = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
									*GestureSession, Node, Output, Slot);
								return Point ? ImVec2((*Point)[0], (*Point)[1]) : ImVec2(-1000.0f, -1000.0f);
							};
							const auto FindMaterialLinkPoint = [&](PulseForge::UUID LinkID, ImVec2 Start, ImVec2 End)
							{
								FocusGestureHost = true;
								for (int Y = -24; Y <= 24; Y += 4)
									for (int X = -24; X <= 24; X += 4)
									{
										const ImVec2 Point((Start.x + End.x) * 0.5f + X,
											(Start.y + End.y) * 0.5f + Y);
										DrawGestureFrame(Point);
										if (PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetHoveredConnection(
											*GestureCanvas, *Embedded) == LinkID)
											return std::optional<ImVec2>{ Point };
									}
								return std::optional<ImVec2>{};
							};
							const ImVec2 ReconnectStart = MaterialPinScreen(ScalarA, true, 0);
							const ImVec2 ReconnectEnd = MaterialPinScreen(OutputNode, false, 1);
							std::optional<ImVec2> ReconnectHit;
							FocusGestureHost = true;
							for (int Y = -24; Y <= 24 && !ReconnectHit; Y += 4)
								for (int X = -24; X <= 24; X += 4)
								{
									const ImVec2 Point((ReconnectStart.x + ReconnectEnd.x) * 0.5f + X,
										(ReconnectStart.y + ReconnectEnd.y) * 0.5f + Y);
									DrawGestureFrame(Point);
									if (PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetHoveredConnection(
										*GestureCanvas, *Embedded) == MaterialReconnectID)
									{
										ReconnectHit = Point;
										break;
									}
								}
							PF_CHECK(Tests, ReconnectHit.has_value());
							if (ReconnectHit)
							{
								DrawGestureFrame(*ReconnectHit, false, true);
								DrawGestureFrame(*ReconnectHit);
								auto ReconnectPopup = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetReconnectPopup(
									*GestureCanvas, *Embedded);
								for (int Frame = 0; Frame < 4 && !ReconnectPopup.PopupVisible; ++Frame)
								{
									DrawGestureFrame(*ReconnectHit);
									ReconnectPopup = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetReconnectPopup(
										*GestureCanvas, *Embedded);
								}
								PF_CHECK(Tests, ReconnectPopup.ContextValid && ReconnectPopup.PopupVisible &&
									ReconnectPopup.ReconnectOutputBounds.has_value());
								if (ReconnectPopup.ReconnectOutputBounds)
								{
									const auto& Bounds = *ReconnectPopup.ReconnectOutputBounds;
									const ImVec2 SelectOutput(static_cast<float>((Bounds.Minimum.X + Bounds.Maximum.X) * 0.5),
										static_cast<float>((Bounds.Minimum.Y + Bounds.Maximum.Y) * 0.5));
									DrawGestureFrame(SelectOutput);
									DrawGestureFrame(SelectOutput, true);
									DrawGestureFrame(SelectOutput);
									const auto AwaitingOutput = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
										*GestureCanvas, *Embedded);
									PF_CHECK(Tests, AwaitingOutput.Active && AwaitingOutput.AwaitingTargetClick &&
										AwaitingOutput.Direction == PulseForgeEditor::EditorGraphPinDirection::Output);
									const ImVec2 NewOutput = MaterialPinScreen(ScalarFree, true, 0);
									DrawGestureFrame(NewOutput, true);
									DrawGestureFrame(NewOutput);
									const auto Reconnected = CanvasGraph();
									const auto ChangedLink = std::find_if(Reconnected.Connections.begin(), Reconnected.Connections.end(),
										[MaterialReconnectID](const auto& Link) { return Link.ID == MaterialReconnectID; });
									PF_CHECK(Tests, ChangedLink != Reconnected.Connections.end() &&
										ChangedLink->OutputPin == FindPinID(Reconnected, ScalarFree, "value") &&
										std::any_of(Reconnected.Connections.begin(), Reconnected.Connections.end(),
											[&](const auto& Link) { return Link.ID == PulseForge::UUID(41, 4) &&
												Link.OutputPin == FindPinID(Reconnected, ScalarA, "value"); }));
									CheckAdapterPublication();
									PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeMaterialReconnect);
									const PulseForge::UUID ColorReconnectID = PulseForge::UUID(41, 2);
									const auto BeforeColorReconnect = CanvasGraph();
									auto ColorReconnectHit = FindMaterialLinkPoint(ColorReconnectID,
										MaterialPinScreen(ColorReroute, true, 0), MaterialPinScreen(OutputNode, false, 0));
									PF_CHECK(Tests, ColorReconnectHit.has_value());
									if (ColorReconnectHit)
									{
										DrawGestureFrame(*ColorReconnectHit, false, true);
										DrawGestureFrame(*ColorReconnectHit);
										auto ColorPopup = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetReconnectPopup(
											*GestureCanvas, *Embedded);
										for (int Frame = 0; Frame < 4 && !ColorPopup.PopupVisible; ++Frame)
										{
											DrawGestureFrame(*ColorReconnectHit);
											ColorPopup = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetReconnectPopup(
												*GestureCanvas, *Embedded);
										}
										PF_CHECK(Tests, ColorPopup.PopupVisible && ColorPopup.ReconnectOutputBounds.has_value());
										if (ColorPopup.ReconnectOutputBounds)
										{
											const auto& Bounds = *ColorPopup.ReconnectOutputBounds;
											const ImVec2 SelectOutput(static_cast<float>((Bounds.Minimum.X + Bounds.Maximum.X) * 0.5),
												static_cast<float>((Bounds.Minimum.Y + Bounds.Maximum.Y) * 0.5));
											DrawGestureFrame(SelectOutput);
											DrawGestureFrame(SelectOutput, true);
											DrawGestureFrame(SelectOutput);
											DrawGestureFrame(SelectOutput);
											const auto ColorMove = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
												*GestureCanvas, *Embedded);
											PF_CHECK(Tests, ColorMove.Active && ColorMove.Direction ==
												PulseForgeEditor::EditorGraphPinDirection::Output);
											DrawGestureFrame(MaterialPinScreen(ScalarFree, true, 0));
											const auto ScalarColorTarget = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
												*GestureCanvas, *Embedded);
											PF_CHECK(Tests, ScalarColorTarget.Active && ScalarColorTarget.TargetAllowed &&
												CanvasGraph() == BeforeColorReconnect);
											DrawGestureFrame(MaterialPinScreen(UVNode, true, 0));
											const auto RejectedUVColorTarget = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
												*GestureCanvas, *Embedded);
											PF_CHECK(Tests, RejectedUVColorTarget.Active && !RejectedUVColorTarget.TargetAllowed &&
												CanvasGraph() == BeforeColorReconnect);
											DrawGestureFrame(MaterialPinScreen(UVNode, true, 0), false, false, false, true);
											DrawGestureFrame(MaterialPinScreen(UVNode, true, 0));
											PF_CHECK(Tests, !PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPinMove(
												*GestureCanvas, *Embedded).Active && CanvasGraph() == BeforeColorReconnect);
										}
									}
									ColorReconnectHit = FindMaterialLinkPoint(ColorReconnectID,
										MaterialPinScreen(ColorReroute, true, 0), MaterialPinScreen(OutputNode, false, 0));
									PF_CHECK(Tests, ColorReconnectHit.has_value());
									if (ColorReconnectHit)
									{
										DrawGestureFrame(*ColorReconnectHit, false, true);
										DrawGestureFrame(*ColorReconnectHit);
										auto ReopenColorPopup = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetReconnectPopup(
											*GestureCanvas, *Embedded);
										for (int Frame = 0; Frame < 4 && !ReopenColorPopup.PopupVisible; ++Frame)
										{
											DrawGestureFrame(*ColorReconnectHit);
											ReopenColorPopup = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetReconnectPopup(
												*GestureCanvas, *Embedded);
										}
										PF_CHECK(Tests, ReopenColorPopup.PopupVisible && ReopenColorPopup.ReconnectOutputBounds.has_value());
										if (ReopenColorPopup.ReconnectOutputBounds)
										{
											const auto& Bounds = *ReopenColorPopup.ReconnectOutputBounds;
											const ImVec2 SelectOutput(static_cast<float>((Bounds.Minimum.X + Bounds.Maximum.X) * 0.5),
												static_cast<float>((Bounds.Minimum.Y + Bounds.Maximum.Y) * 0.5));
											DrawGestureFrame(SelectOutput);
											DrawGestureFrame(SelectOutput, true);
											DrawGestureFrame(SelectOutput);
											DrawGestureFrame(SelectOutput);
											const ImVec2 ColorReplacement = MaterialPinScreen(SecondColor, true, 0);
											DrawGestureFrame(ColorReplacement, true);
											DrawGestureFrame(ColorReplacement);
											const auto ReconnectedColorGraph = CanvasGraph();
											const auto ChangedColorLink = std::find_if(ReconnectedColorGraph.Connections.begin(),
												ReconnectedColorGraph.Connections.end(), [ColorReconnectID](const auto& Link)
												{ return Link.ID == ColorReconnectID; });
											PF_CHECK(Tests, ChangedColorLink != ReconnectedColorGraph.Connections.end() &&
												ChangedColorLink->OutputPin == FindPinID(ReconnectedColorGraph, SecondColor, "color") &&
												ChangedColorLink->InputPin == FindPinID(ReconnectedColorGraph, OutputNode, "baseColor"));
											CheckAdapterPublication();
											PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
												PulseForgeEditor::EditorDocumentCommand::Undo) &&
											CanvasGraph() == BeforeColorReconnect);
										}
									}
								}
							}

							// Exercise the saved-Material R-route state machine, including held-key repeat
							// suppression and the authoritative per-knot/final-link history sequence.
							// Leave one scalar input temporarily open through the authoritative saved-Material
							// draft transaction. The actual route, each knot, and the final connection below
							// are still driven and published through the registered canvas adapter.
							auto* RouteDraft = Drafts.FindDraft(ProjectValue, GestureMaterial->ID);
							PF_CHECK(Tests, RouteDraft && RouteDraft->Graph.has_value());
							if (!RouteDraft || !RouteDraft->Graph) return;
							const MaterialAssetDesc BeforeRouteSetup = *RouteDraft;
							PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, GestureMaterial->ID, BeforeRouteSetup));
							const auto RouteInputLink = std::find_if(RouteDraft->Graph->Connections.begin(),
								RouteDraft->Graph->Connections.end(), [](const auto& Link) { return Link.ID == PulseForge::UUID(41, 4); });
							PF_CHECK(Tests, RouteInputLink != RouteDraft->Graph->Connections.end());
							if (RouteInputLink != RouteDraft->Graph->Connections.end()) RouteDraft->Graph->Connections.erase(RouteInputLink);
							PF_CHECK(Tests, Documents.MarkEdited(GestureIdentity));
							Drafts.FinalizePendingEdits(false);
							DrawGestureFrame(ImVec2(900.0f, 850.0f));
							PF_CHECK(Tests, MaterialDraftGraph() &&
								MaterialDraftGraph()->Connections.size() + 1 == BeforeRouteSetup.Graph->Connections.size());
							CheckAdapterPublication();
							const auto RouteSourcePoint = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
								*GestureSession, ScalarFree, true, 0);
							const auto RouteTargetPoint = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
								*GestureSession, AddNode, false, 0);
							PF_CHECK(Tests, RouteSourcePoint.has_value() && RouteTargetPoint.has_value());
							if (RouteSourcePoint && RouteTargetPoint)
							{
								const ImVec2 RouteStart((*RouteSourcePoint)[0], (*RouteSourcePoint)[1]);
								const ImVec2 RouteTarget((*RouteTargetPoint)[0], (*RouteTargetPoint)[1]);
								const ImVec2 RouteMiddle((RouteStart.x + RouteTarget.x) * 0.5f,
									(RouteStart.y + RouteTarget.y) * 0.5f);
								const ImVec2 FirstKnot(RouteMiddle.x + 12.0f, RouteMiddle.y - 48.0f);
								const ImVec2 SecondKnot(RouteMiddle.x + 36.0f, RouteMiddle.y + 48.0f);
								const auto BeforeMaterialRoute = CanvasGraph();
								FocusGestureHost = true;
								DrawGestureFrame(RouteStart);
								DrawGestureFrame(RouteStart, true);
								DrawGestureFrame(FirstKnot, true);
								DrawGestureFrame(FirstKnot, true, false, false, false, true);
								auto MaterialRoute = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
									*GestureCanvas, *Embedded);
								PF_CHECK(Tests, MaterialRoute.Active && MaterialRoute.KnotPositions.size() == 1 &&
									CanvasGraph() == BeforeMaterialRoute && MaterialDraftGraph() &&
									CanvasGraph().Connections == BeforeMaterialRoute.Connections);
								DrawGestureFrame(FirstKnot, true, false, false, false, true);
								MaterialRoute = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
									*GestureCanvas, *Embedded);
								PF_CHECK(Tests, MaterialRoute.Active && MaterialRoute.KnotPositions.size() == 1);
								DrawGestureFrame(FirstKnot, true, false, false, false, false);
								DrawGestureFrame(SecondKnot, true, false, false, false, true);
								MaterialRoute = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
									*GestureCanvas, *Embedded);
								PF_CHECK(Tests, MaterialRoute.Active && MaterialRoute.KnotPositions.size() == 2);
								DrawGestureFrame(SecondKnot, true, false, false, false, false);
								DrawGestureFrame(RouteTarget);
								const auto AfterMaterialRoute = CanvasGraph();
								MaterialRoute = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
									*GestureCanvas, *Embedded);
								const auto BeforeFloatReroutes = std::count_if(BeforeMaterialRoute.Nodes.begin(),
									BeforeMaterialRoute.Nodes.end(), [](const auto& Node)
									{ return Node.TypeKey == "pulseforge.reroute.float"; });
								PF_CHECK(Tests, AfterMaterialRoute.Nodes.size() == BeforeMaterialRoute.Nodes.size() + 2 &&
									AfterMaterialRoute.Connections.size() == BeforeMaterialRoute.Connections.size() + 3 &&
									std::count_if(AfterMaterialRoute.Nodes.begin(), AfterMaterialRoute.Nodes.end(),
										[](const auto& Node) { return Node.TypeKey == "pulseforge.reroute.float"; }) ==
										BeforeFloatReroutes + 2);
								CheckAdapterPublication();
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo));
								const auto AfterRouteLinkUndo = CanvasGraph();
								PF_CHECK(Tests, AfterRouteLinkUndo.Nodes.size() == BeforeMaterialRoute.Nodes.size() + 2 &&
									AfterRouteLinkUndo.Connections.size() == BeforeMaterialRoute.Connections.size() + 2);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo));
								const auto AfterSecondKnotUndo = CanvasGraph();
								PF_CHECK(Tests, AfterSecondKnotUndo.Nodes.size() == BeforeMaterialRoute.Nodes.size() + 1 &&
									AfterSecondKnotUndo.Connections.size() == BeforeMaterialRoute.Connections.size() + 1);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeMaterialRoute);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Redo) &&
									EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Redo) &&
									EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterMaterialRoute);
								CheckAdapterPublication();
								const auto BodyStartPoint = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
									*GestureSession, ScalarFree, true, 0);
								const auto AddBody = PresentedNode(AddNode);
								PF_CHECK(Tests, BodyStartPoint.has_value() && AddBody.has_value());
								if (BodyStartPoint && AddBody)
								{
									const ImVec2 BodyStart((*BodyStartPoint)[0], (*BodyStartPoint)[1]);
									const auto AddInputScreen = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
										*GestureSession, AddNode, false, 0);
									const auto AddOutputScreen = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
										*GestureSession, AddNode, true, 0);
									PF_CHECK(Tests, AddInputScreen.has_value() && AddOutputScreen.has_value());
									if (!AddInputScreen || !AddOutputScreen) return;
									const ImVec2 BodyDrop(((*AddInputScreen)[0] + (*AddOutputScreen)[0]) * 0.5f,
										(std::min)((*AddInputScreen)[1], (*AddOutputScreen)[1]) - 20.0f);
									const ImVec2 BodyKnot((BodyStart.x + BodyDrop.x) * 0.5f + 16.0f,
										(BodyStart.y + BodyDrop.y) * 0.5f - 42.0f);
									const auto BeforeBodyDrop = CanvasGraph();
									FocusGestureHost = true;
									DrawGestureFrame(BodyStart);
									DrawGestureFrame(BodyStart, true);
									DrawGestureFrame(BodyKnot, true);
									DrawGestureFrame(BodyKnot, true, false, false, false, true);
									DrawGestureFrame(BodyKnot, true, false, false, false, false);
									DrawGestureFrame(BodyDrop, true);
									const auto BodyHover = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded);
									PF_CHECK(Tests, BodyHover.HoveredNode != 0 && BodyHover.HoveredPin == 0);
									DrawGestureFrame(BodyDrop);
									const auto MaterialBodyDrop = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded);
									const auto AfterBodyDrop = CanvasGraph();
									PF_CHECK(Tests, MaterialBodyDrop.ReleaseCommitSucceeded &&
										MaterialBodyDrop.ReleaseTargetPin.IsNil() && !MaterialBodyDrop.ContextualSearchOpen &&
										AfterBodyDrop.Nodes.size() == BeforeBodyDrop.Nodes.size() + 1 &&
										AfterBodyDrop.Connections.size() == BeforeBodyDrop.Connections.size() + 1);
									if (MaterialBodyDrop.ReleaseCommitSucceeded)
									PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeBodyDrop);
								}
								const auto CancelSourcePoint = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
									*GestureSession, ScalarFree, true, 0);
								if (CancelSourcePoint)
								{
									const ImVec2 CancelStart((*CancelSourcePoint)[0], (*CancelSourcePoint)[1]);
									const ImVec2 CancelKnot((CancelStart.x + RouteTarget.x) * 0.5f,
										(CancelStart.y + RouteTarget.y) * 0.5f - 60.0f);
									const auto BeforeOffCanvasCancel = CanvasGraph();
									const uint64_t RevisionBeforeOffCanvasCancel =
										Drafts.GetContentRevision(ProjectValue, GestureMaterial->ID);
									DrawGestureFrame(CancelStart);
									DrawGestureFrame(CancelStart, true);
									DrawGestureFrame(CancelKnot, true);
									DrawGestureFrame(CancelKnot, true, false, false, false, true);
									PF_CHECK(Tests, PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded).Active);
									DrawGestureFrame(ImVec2(-40.0f, -40.0f));
									const auto CanceledRoute = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded);
									PF_CHECK(Tests, !CanceledRoute.Active && !CanceledRoute.ReleaseCommitRequested &&
										CanvasGraph() == BeforeOffCanvasCancel &&
										Drafts.GetContentRevision(ProjectValue, GestureMaterial->ID) == RevisionBeforeOffCanvasCancel);
								}
							}
							const auto EmptySearchSource = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
								*GestureSession, ScalarFree, true, 0);
							if (EmptySearchSource)
							{
								const auto BeforeEmptySearchRoute = CanvasGraph();
								const ImVec2 EmptyRouteStart((*EmptySearchSource)[0], (*EmptySearchSource)[1]);
								std::vector<ImVec2> EmptyRouteBackground;
								FocusGestureHost = true;
								for (float Y = 260.0f; Y <= 1660.0f && EmptyRouteBackground.size() < 2; Y += 80.0f)
									for (float X = 260.0f; X <= 1360.0f && EmptyRouteBackground.size() < 2; X += 80.0f)
									{
										const ImVec2 Candidate(X, Y);
										DrawGestureFrame(Candidate);
										const auto CandidateState = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
											*GestureCanvas, *Embedded);
										const auto FarEnough = [&EmptyRouteBackground, &EmptyRouteStart](ImVec2 Point)
										{
											const auto DistanceSquared = [](ImVec2 Left, ImVec2 Right)
											{
												const float X = Left.x - Right.x;
												const float Y = Left.y - Right.y;
												return X * X + Y * Y;
											};
											return DistanceSquared(Point, EmptyRouteStart) > 100.0f * 100.0f &&
												std::all_of(EmptyRouteBackground.begin(), EmptyRouteBackground.end(),
													[&](ImVec2 Existing) { return DistanceSquared(Point, Existing) > 180.0f * 180.0f; });
										};
										if (CandidateState.PointerInCanvasBackground && FarEnough(Candidate))
										{
											EmptyRouteBackground.push_back(Candidate);
										}
									}
								PF_CHECK(Tests, EmptyRouteBackground.size() == 2);
								if (EmptyRouteBackground.size() == 2)
								{
									const ImVec2 EmptyRouteKnot = EmptyRouteBackground[0];
									const ImVec2 EmptyRouteDrop = EmptyRouteBackground[1];
									FocusGestureHost = true;
									DrawGestureFrame(EmptyRouteStart);
									DrawGestureFrame(EmptyRouteStart, true);
									const auto EmptyStartState = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded);
									DrawGestureFrame(EmptyRouteKnot, true);
									const auto EmptyDragState = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded);
									DrawGestureFrame(EmptyRouteKnot, true, false, false, false, true);
									const auto EmptyKnotState = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
										*GestureCanvas, *Embedded);
									const bool CapturedKnot = EmptyKnotState.Active && EmptyKnotState.KnotPositions.size() == 1;
									PF_CHECK(Tests, EmptyStartState.HasPendingStart && CapturedKnot &&
										EmptyKnotState.PointerInCanvasBackground);
									if (CapturedKnot)
									{
										DrawGestureFrame(EmptyRouteKnot, true, false, false, false, false);
										std::optional<ImVec2> ActiveRouteDrop;
										const auto TryRouteDrop = [&](ImVec2 Candidate)
										{
											DrawGestureFrame(Candidate, true);
											const auto CandidateState = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
												*GestureCanvas, *Embedded);
											const float DX = Candidate.x - EmptyRouteKnot.x;
											const float DY = Candidate.y - EmptyRouteKnot.y;
											if (CandidateState.Active && CandidateState.PointerInCanvasBackground &&
												DX * DX + DY * DY > 180.0f * 180.0f)
												ActiveRouteDrop = Candidate;
										};
										for (const ImVec2 Candidate : EmptyRouteBackground)
										{
											TryRouteDrop(Candidate);
											if (ActiveRouteDrop) break;
										}
										for (float Y = 260.0f; Y <= 1660.0f && !ActiveRouteDrop; Y += 80.0f)
											for (float X = 260.0f; X <= 1360.0f && !ActiveRouteDrop; X += 80.0f)
												TryRouteDrop(ImVec2(X, Y));
										PF_CHECK(Tests, ActiveRouteDrop.has_value());
										if (ActiveRouteDrop)
										{
											DrawGestureFrame(*ActiveRouteDrop);
											const auto EmptyReleaseState = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
												*GestureCanvas, *Embedded);
							DrawGestureFrame(*ActiveRouteDrop);
											const auto OpenEmptySearch = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
												*GestureCanvas, *Embedded);
							const auto PartialRouteGraph = CanvasGraph();
										const auto NewRouteNode = std::find_if(PartialRouteGraph.Nodes.begin(), PartialRouteGraph.Nodes.end(),
											[&BeforeEmptySearchRoute](const auto& Node)
											{ return std::none_of(BeforeEmptySearchRoute.Nodes.begin(), BeforeEmptySearchRoute.Nodes.end(),
												[&Node](const auto& Existing) { return Existing.ID == Node.ID; }); });
										const PulseForge::UUID RouteSearchPin = NewRouteNode == PartialRouteGraph.Nodes.end()
											? PulseForge::UUID{} : FindPinID(PartialRouteGraph, NewRouteNode->ID, "out");
										const auto DropInCanvas = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::ScreenToCanvas(
											*GestureCanvas, *Embedded, { ActiveRouteDrop->x, ActiveRouteDrop->y });
										const bool EmptySearchRoutePublished = OpenEmptySearch.ContextualSearchOpen &&
											OpenEmptySearch.SearchActive && OpenEmptySearch.SearchSourcePin == RouteSearchPin &&
											!OpenEmptySearch.SearchActionTypeKeys.empty() &&
											OpenEmptySearch.SearchDropScreen.X == ActiveRouteDrop->x &&
											OpenEmptySearch.SearchDropScreen.Y == ActiveRouteDrop->y &&
											std::abs(OpenEmptySearch.SearchDropPoint.X - DropInCanvas.X) < 0.1 &&
											std::abs(OpenEmptySearch.SearchDropPoint.Y - DropInCanvas.Y) < 0.1 &&
											PartialRouteGraph.Nodes.size() == BeforeEmptySearchRoute.Nodes.size() + 1 &&
											PartialRouteGraph.Connections.size() == BeforeEmptySearchRoute.Connections.size() + 1;
										PF_CHECK(Tests, EmptyReleaseState.ReleaseCommitSucceeded &&
											EmptyReleaseState.SearchActive && EmptySearchRoutePublished);
										if (OpenEmptySearch.SearchActive)
										{
											DrawGestureFrame(*ActiveRouteDrop, false, false, false, true);
										DrawGestureFrame(*ActiveRouteDrop);
											const auto DismissedEmptySearch = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
												*GestureCanvas, *Embedded);
											PF_CHECK(Tests, !DismissedEmptySearch.ContextualSearchOpen && CanvasGraph() == PartialRouteGraph);
											CheckAdapterPublication();
											PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
												PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeEmptySearchRoute);
											PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
												PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == PartialRouteGraph);
											PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
												PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeEmptySearchRoute);
											}
										else if (EmptyReleaseState.ReleaseCommitSucceeded)
										{
											DrawGestureFrame(*ActiveRouteDrop, false, false, false, true);
											DrawGestureFrame(*ActiveRouteDrop);
											PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
												PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeEmptySearchRoute);
										}
									}
								}
							}

							}
							// Double-clicking a saved Material wire inserts the domain-typed reroute through
							// the common controller and preserves the selected downstream link identity.
							const PulseForge::UUID MaterialDoubleClickLinkID(41, 9);
							const auto BeforeMaterialDoubleClick = CanvasGraph();
							const auto MaterialDoubleClickHit = FindMaterialLinkPoint(MaterialDoubleClickLinkID,
								MaterialPinScreen(FloatReroute, true, 0), MaterialPinScreen(OutputNode, false, 2));
							PF_CHECK(Tests, MaterialDoubleClickHit.has_value());
							if (MaterialDoubleClickHit)
							{
								DrawGestureFrame(*MaterialDoubleClickHit);
								DrawGestureFrame(*MaterialDoubleClickHit, true);
								DrawGestureFrame(*MaterialDoubleClickHit, false);
								DrawGestureFrame(*MaterialDoubleClickHit);
								DrawGestureFrame(*MaterialDoubleClickHit, true);
								DrawGestureFrame(*MaterialDoubleClickHit, false);
								DrawGestureFrame(*MaterialDoubleClickHit);
								const auto AfterMaterialDoubleClick = CanvasGraph();
								const auto PreservedDownstream = std::find_if(AfterMaterialDoubleClick.Connections.begin(),
									AfterMaterialDoubleClick.Connections.end(), [MaterialDoubleClickLinkID](const auto& Link)
									{ return Link.ID == MaterialDoubleClickLinkID; });
								const auto InsertedMaterialReroute = std::find_if(AfterMaterialDoubleClick.Nodes.begin(),
									AfterMaterialDoubleClick.Nodes.end(), [&BeforeMaterialDoubleClick](const auto& Node)
									{
										return Node.TypeKey == "pulseforge.reroute.float" &&
											std::none_of(BeforeMaterialDoubleClick.Nodes.begin(), BeforeMaterialDoubleClick.Nodes.end(),
											[&Node](const auto& Existing) { return Existing.ID == Node.ID; });
									});
								PF_CHECK(Tests, AfterMaterialDoubleClick.Nodes.size() == BeforeMaterialDoubleClick.Nodes.size() + 1 &&
									AfterMaterialDoubleClick.Connections.size() == BeforeMaterialDoubleClick.Connections.size() + 1 &&
									PreservedDownstream != AfterMaterialDoubleClick.Connections.end() &&
									PreservedDownstream->InputPin == FindPinID(AfterMaterialDoubleClick, OutputNode, "roughness") &&
									InsertedMaterialReroute != AfterMaterialDoubleClick.Nodes.end() &&
									std::any_of(AfterMaterialDoubleClick.Connections.begin(), AfterMaterialDoubleClick.Connections.end(),
										[&](const auto& Link)
										{
											return Link.ID != MaterialDoubleClickLinkID &&
												Link.OutputPin == FindPinID(AfterMaterialDoubleClick, FloatReroute, "out") &&
												Link.InputPin == FindPinID(AfterMaterialDoubleClick, InsertedMaterialReroute->ID, "in");
										}));
								CheckAdapterPublication();
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeMaterialDoubleClick);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterMaterialDoubleClick);
								CheckAdapterPublication();
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeMaterialDoubleClick);
							}

							// Material UV reroute policy must also survive the common live R-route path.
							auto* UVRouteDraft = Drafts.FindDraft(ProjectValue, GestureMaterial->ID);
							const auto BeforeUVRouteSetup = CanvasGraph();
							const PulseForge::UUID UVTextureLinkID(41, 10);
							PF_CHECK(Tests, UVRouteDraft && UVRouteDraft->Graph.has_value());
							if (UVRouteDraft && UVRouteDraft->Graph)
							{
								PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, GestureMaterial->ID, *UVRouteDraft));
								const auto UVTextureLink = std::find_if(UVRouteDraft->Graph->Connections.begin(),
									UVRouteDraft->Graph->Connections.end(), [UVTextureLinkID](const auto& Link)
									{ return Link.ID == UVTextureLinkID; });
								PF_CHECK(Tests, UVTextureLink != UVRouteDraft->Graph->Connections.end());
								if (UVTextureLink != UVRouteDraft->Graph->Connections.end())
									UVRouteDraft->Graph->Connections.erase(UVTextureLink);
								PF_CHECK(Tests, Documents.MarkEdited(GestureIdentity));
								Drafts.FinalizePendingEdits(false);
								DrawGestureFrame(ImVec2(900.0f, 850.0f));
								const auto BeforeUVRoute = CanvasGraph();
								const auto UVRouteStartPoint = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
									*GestureSession, UVNode, true, 0);
								const auto UVRouteTargetPoint = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
									*GestureSession, TextureNode, false, 0);
								PF_CHECK(Tests, UVRouteStartPoint && UVRouteTargetPoint);
								if (UVRouteStartPoint && UVRouteTargetPoint)
								{
									const ImVec2 UVRouteStart((*UVRouteStartPoint)[0], (*UVRouteStartPoint)[1]);
									const ImVec2 UVRouteTarget((*UVRouteTargetPoint)[0], (*UVRouteTargetPoint)[1]);
									const ImVec2 UVKnot((UVRouteStart.x + UVRouteTarget.x) * 0.5f + 18.0f,
										(UVRouteStart.y + UVRouteTarget.y) * 0.5f - 36.0f);
									DrawGestureFrame(UVRouteStart);
									DrawGestureFrame(UVRouteStart, true);
									DrawGestureFrame(UVKnot, true);
									DrawGestureFrame(UVKnot, true, false, false, false, true);
									DrawGestureFrame(UVKnot, true, false, false, false, false);
									DrawGestureFrame(UVRouteTarget);
									const auto AfterUVRoute = CanvasGraph();
									const auto UVReroute = std::find_if(AfterUVRoute.Nodes.begin(), AfterUVRoute.Nodes.end(),
										[&BeforeUVRoute](const auto& Node)
										{
											return Node.TypeKey == "pulseforge.reroute.uv" &&
												std::none_of(BeforeUVRoute.Nodes.begin(), BeforeUVRoute.Nodes.end(),
												[&Node](const auto& Existing) { return Existing.ID == Node.ID; });
										});
									PF_CHECK(Tests, AfterUVRoute.Nodes.size() == BeforeUVRoute.Nodes.size() + 1 &&
										AfterUVRoute.Connections.size() == BeforeUVRoute.Connections.size() + 2 &&
										UVReroute != AfterUVRoute.Nodes.end() &&
										std::any_of(AfterUVRoute.Connections.begin(), AfterUVRoute.Connections.end(),
											[&](const auto& Link)
											{
											return Link.OutputPin == FindPinID(AfterUVRoute, UVNode, "uv") &&
												Link.InputPin == FindPinID(AfterUVRoute, UVReroute->ID, "in");
											}) &&
										std::any_of(AfterUVRoute.Connections.begin(), AfterUVRoute.Connections.end(),
											[&](const auto& Link)
											{
											return Link.OutputPin == FindPinID(AfterUVRoute, UVReroute->ID, "out") &&
												Link.InputPin == FindPinID(AfterUVRoute, TextureNode, "uv");
											}));
									CheckAdapterPublication();
									PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Undo) &&
										CanvasGraph().Connections.size() == BeforeUVRoute.Connections.size() + 1 &&
										CanvasGraph().Nodes.size() == BeforeUVRoute.Nodes.size() + 1);
									PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeUVRoute);
									PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Redo) &&
										EditorRegistry.DispatchFocusedCommand(*GestureSession,
											PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterUVRoute);
									CheckAdapterPublication();
									PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
										PulseForgeEditor::EditorDocumentCommand::Undo) &&
										EditorRegistry.DispatchFocusedCommand(*GestureSession,
											PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeUVRoute);
								}
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeUVRouteSetup);
							}
							const ImVec2 CommandPoint(1000.0f, 600.0f);
							const auto PressGraphKey = [&](ImGuiKey Key, bool Control)
							{
								FocusGestureHost = true;
								DrawGestureFrame(CommandPoint);
								DrawGestureFrame(CommandPoint, false, false, Control, false, false, Key, true);
								DrawGestureFrame(CommandPoint, false, false, Control, false, false, Key, false);
								DrawGestureFrame(CommandPoint);
							};

						// Exercise the common clipboard, deletion and node-move commands through the
						// registered Material document. Every resulting graph is checked against the
						// authoritative Material draft rather than a detached graph fixture.
						PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*GestureCanvas,
							*Embedded, {});
						FocusGestureHost = true;
						DrawGestureFrame(CommandPoint, true);
						DrawGestureFrame(CommandPoint, false);
						PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*GestureCanvas,
							*Embedded, { AddNode, MultiplyNode });
						const auto BeforeClipboard = CanvasGraph();
						PressGraphKey(ImGuiKey_C, true);
						const std::string ScalarClipboard = MaterialGraphTestClipboard;
						PF_CHECK(Tests, ScalarClipboard.find("PulseForgeGraphClipboard") != std::string::npos);
						PressGraphKey(ImGuiKey_V, true);
						const auto AfterPaste = CanvasGraph();
						std::vector<const PulseForgeEditor::EditorGraphNode*> PastedNodes;
						for (const auto& Node : AfterPaste.Nodes)
							if (std::none_of(BeforeClipboard.Nodes.begin(), BeforeClipboard.Nodes.end(),
								[&Node](const auto& Existing) { return Existing.ID == Node.ID; }))
								PastedNodes.push_back(&Node);
						PF_CHECK(Tests, PastedNodes.size() == 2 && AfterPaste.Nodes.size() == BeforeClipboard.Nodes.size() + 2 &&
							AfterPaste.Connections.size() == BeforeClipboard.Connections.size() + 1 &&
							MaterialGraphTestClipboard == ScalarClipboard);
						const auto FindPastedType = [&PastedNodes](std::string_view Type)
						{
							const auto Node = std::find_if(PastedNodes.begin(), PastedNodes.end(), [Type](const auto* Candidate)
								{ return Candidate->TypeKey == Type; });
							return Node == PastedNodes.end() ? static_cast<const PulseForgeEditor::EditorGraphNode*>(nullptr) : *Node;
						};
					const auto* PastedAddNode = FindPastedType("pulseforge.material.add");
					const auto* PastedMultiplyNode = FindPastedType("pulseforge.material.multiply");
						const auto OriginalClipboardAdd = std::find_if(BeforeClipboard.Nodes.begin(), BeforeClipboard.Nodes.end(),
							[AddNode](const auto& Node) { return Node.ID == AddNode; });
						const auto OriginalClipboardMultiply = std::find_if(BeforeClipboard.Nodes.begin(), BeforeClipboard.Nodes.end(),
							[MultiplyNode](const auto& Node) { return Node.ID == MultiplyNode; });
						PF_CHECK(Tests, PastedAddNode && PastedMultiplyNode && OriginalClipboardAdd != BeforeClipboard.Nodes.end() &&
						OriginalClipboardMultiply != BeforeClipboard.Nodes.end() && PastedAddNode->ID != AddNode &&
						PastedMultiplyNode->ID != MultiplyNode &&
						std::abs((PastedMultiplyNode->X - PastedAddNode->X) -
							(OriginalClipboardMultiply->X - OriginalClipboardAdd->X)) < 0.01 &&
							std::any_of(AfterPaste.Connections.begin(), AfterPaste.Connections.end(), [&, PastedAddNode, PastedMultiplyNode](const auto& Link)
								{ return Link.OutputPin == FindPinID(AfterPaste, PastedAddNode->ID, "result") &&
									Link.InputPin == FindPinID(AfterPaste, PastedMultiplyNode->ID, "a"); }));
						if (!PastedAddNode || !PastedMultiplyNode || OriginalClipboardAdd == BeforeClipboard.Nodes.end() ||
							OriginalClipboardMultiply == BeforeClipboard.Nodes.end() ||
							std::abs((PastedMultiplyNode->X - PastedAddNode->X) -
								(OriginalClipboardMultiply->X - OriginalClipboardAdd->X)) >= 0.01)
							std::cerr << "Material multi-paste arrangement: add=" << (PastedAddNode ? PastedAddNode->X : -999.0) << ","
								<< (PastedAddNode ? PastedAddNode->Y : -999.0) << " multiply=" <<
								(PastedMultiplyNode ? PastedMultiplyNode->X : -999.0) << "," <<
								(PastedMultiplyNode ? PastedMultiplyNode->Y : -999.0) << " expectedDelta=" <<
								(OriginalClipboardMultiply != BeforeClipboard.Nodes.end() && OriginalClipboardAdd != BeforeClipboard.Nodes.end()
									? OriginalClipboardMultiply->X - OriginalClipboardAdd->X : -999.0) << "\n";
						if (!std::any_of(AfterPaste.Connections.begin(), AfterPaste.Connections.end(), [&, PastedAddNode, PastedMultiplyNode](const auto& Link)
							{ return PastedAddNode && PastedMultiplyNode && Link.OutputPin == FindPinID(AfterPaste, PastedAddNode->ID, "result") &&
								Link.InputPin == FindPinID(AfterPaste, PastedMultiplyNode->ID, "a"); }))
						{
							std::cerr << "Material pasted internal wire missing: addNode=" << (PastedAddNode ? PastedAddNode->ID.ToString() : "nil")
								<< " multiplyNode=" << (PastedMultiplyNode ? PastedMultiplyNode->ID.ToString() : "nil") << "\n";
							for (const auto* Node : PastedNodes)
							{
								std::cerr << "  pasted " << Node->TypeKey << " id=" << Node->ID.ToString() << " pos=" << Node->X << "," << Node->Y << " pins=";
								for (const auto& Pin : Node->Pins) std::cerr << Pin.Key << ":" << Pin.ID.ToString() << " ";
								std::cerr << "\n";
							}
							for (const auto& Link : AfterPaste.Connections)
								if (Link.ID != PulseForge::UUID(41, 6))
									std::cerr << "  link=" << Link.ID.ToString() << " output=" << Link.OutputPin.ToString() <<
										" input=" << Link.InputPin.ToString() << "\n";
						}
						CheckAdapterPublication();
						const std::string ClipboardBeforeDuplicate = MaterialGraphTestClipboard;
						PressGraphKey(ImGuiKey_D, true);
						const auto AfterDuplicate = CanvasGraph();
						PF_CHECK(Tests, AfterDuplicate.Nodes.size() == AfterPaste.Nodes.size() + 2 &&
							AfterDuplicate.Connections.size() == AfterPaste.Connections.size() + 1 &&
							MaterialGraphTestClipboard == ClipboardBeforeDuplicate);
						CheckAdapterPublication();
						PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*GestureCanvas,
							*Embedded, { ScalarA });
						PressGraphKey(ImGuiKey_X, true);
						const auto AfterCut = CanvasGraph();
						PF_CHECK(Tests, std::none_of(AfterCut.Nodes.begin(), AfterCut.Nodes.end(),
							[ScalarA](const auto& Node) { return Node.ID == ScalarA; }) &&
							AfterCut.Nodes.size() + 1 == AfterDuplicate.Nodes.size());
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
							PulseForgeEditor::EditorDocumentCommand::Undo));
						PF_CHECK(Tests, CanvasGraph() == AfterDuplicate);
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
							PulseForgeEditor::EditorDocumentCommand::Redo));
						PF_CHECK(Tests, CanvasGraph() == AfterCut);
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
							PulseForgeEditor::EditorDocumentCommand::Undo));
						PF_CHECK(Tests, CanvasGraph() == AfterDuplicate);
						DrawGestureFrame(CommandPoint); // Rebuild native handles after the document-history publication.
						PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*GestureCanvas,
							*Embedded, { ScalarA });
						PF_CHECK(Tests, PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetSelectedNodes(
							*GestureCanvas, *Embedded) == std::vector<PulseForge::UUID>{ ScalarA });
						PressGraphKey(ImGuiKey_Delete, false);
						PF_CHECK(Tests, CanvasGraph() == AfterCut);
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
							PulseForgeEditor::EditorDocumentCommand::Undo));
						PF_CHECK(Tests, CanvasGraph() == AfterDuplicate);
						DrawGestureFrame(CommandPoint);
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
							PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == AfterPaste);
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
							PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeClipboard);
						DrawGestureFrame(CommandPoint);
						PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*GestureCanvas, *Embedded, {});
						if (const auto* DraftBeforeSave = Drafts.FindDraft(ProjectValue, GestureMaterial->ID);
							DraftBeforeSave && DraftBeforeSave->Graph)
						{
							const auto SourceValidation = ValidateMaterialGraphSource(*DraftBeforeSave->Graph);
							if (!SourceValidation.IsValid())
								for (const auto& Diagnostic : SourceValidation.Diagnostics)
								{
									std::cerr << "Material graph before mixed-history save: node=" << Diagnostic.Node.ToString() <<
										" pin=" << Diagnostic.Pin.ToString() << " message=" << Diagnostic.Message << "\n";
								}
						}
						PF_CHECK(Tests, EditorRegistry.Save(*GestureSession));
						PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, GestureMaterial->ID) && !GestureSession->IsDirty());
						const auto SavedGraphBeforeMixedHistory = CanvasGraph();
						auto* const MixedHistoryDraft = Drafts.FindDraft(ProjectValue, GestureMaterial->ID);
						PF_CHECK(Tests, MixedHistoryDraft != nullptr);
						if (!MixedHistoryDraft) return;
						const MaterialAssetDesc SavedMaterialBeforeMixedHistory = *MixedHistoryDraft;
						const float SavedRoughnessBeforeMixedHistory = MixedHistoryDraft->RoughnessFactor;
						PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, GestureMaterial->ID, SavedMaterialBeforeMixedHistory));
						MixedHistoryDraft->RoughnessFactor = 0.37f;
						Drafts.FinalizePendingEdits(false);
						PF_CHECK(Tests, Documents.MarkEdited(GestureIdentity) && Drafts.IsDirty(ProjectValue, GestureMaterial->ID) &&
							std::abs(Drafts.FindDraft(ProjectValue, GestureMaterial->ID)->RoughnessFactor - 0.37f) < 1.0e-5f);
						// Details edits publish a new document revision. Let the registered Material
						// workspace refresh the shared pin projection before capturing gesture baselines.
						DrawGestureFrame(CommandPoint);
						const auto BeforeMixedGraphEdit = CanvasGraph();
						const auto ScalarFreeOutput = FindPinID(BeforeMixedGraphEdit, ScalarFree, "value");
						const auto MixedGraphSearch = SearchAndChoose(ScalarFreeOutput, ImVec2(1280.0f, 700.0f),
							"pulseforge.reroute.float");
						const auto AfterMixedGraphEdit = CanvasGraph();
						PF_CHECK(Tests, MixedGraphSearch.Type == "pulseforge.reroute.float" &&
							AfterMixedGraphEdit.Nodes.size() == BeforeMixedGraphEdit.Nodes.size() + 1 &&
							AfterMixedGraphEdit.Connections.size() == BeforeMixedGraphEdit.Connections.size() + 1);
						CheckAdapterPublication();
						const auto MoveBaseline = CanvasGraph();
						const auto ColorMoveNode = std::find_if(MoveBaseline.Nodes.begin(), MoveBaseline.Nodes.end(),
							[&ColorSearch](const auto& Node) { return Node.ID == ColorSearch.NodeID; });
						PF_CHECK(Tests, ColorMoveNode != MoveBaseline.Nodes.end());
						if (ColorMoveNode != MoveBaseline.Nodes.end())
						{
							const auto KnotCenter = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::CanvasToScreen(
								*GestureCanvas, *Embedded, { ColorMoveNode->X, ColorMoveNode->Y });
							const ImVec2 Start(static_cast<float>(KnotCenter.X), static_cast<float>(KnotCenter.Y));
							const ImVec2 End(Start.x + 65.0f, Start.y + 42.0f);
							const auto BeforeMove = CanvasGraph();
							DrawGestureFrame(Start);
							DrawGestureFrame(Start, true);
							DrawGestureFrame(Start, false);
							const auto SelectedKnot = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetSelectedNodes(
								*GestureCanvas, *Embedded);
							PF_CHECK(Tests, std::find(SelectedKnot.begin(), SelectedKnot.end(), ColorSearch.NodeID) != SelectedKnot.end());
							DrawGestureFrame(Start, true);
							DrawGestureFrame(End, true);
							DrawGestureFrame(End, true);
							DrawGestureFrame(End, false);
							const auto AfterMove = CanvasGraph();
							const auto MovedNode = std::find_if(AfterMove.Nodes.begin(), AfterMove.Nodes.end(),
								[&ColorSearch](const auto& Node) { return Node.ID == ColorSearch.NodeID; });
							const auto BeforeMoveNode = std::find_if(BeforeMove.Nodes.begin(), BeforeMove.Nodes.end(),
								[&ColorSearch](const auto& Node) { return Node.ID == ColorSearch.NodeID; });
							PF_CHECK(Tests, MovedNode != AfterMove.Nodes.end() && BeforeMoveNode != BeforeMove.Nodes.end() &&
								(MovedNode->X != BeforeMoveNode->X || MovedNode->Y != BeforeMoveNode->Y) &&
								AfterMove.Connections == BeforeMove.Connections);
							CheckAdapterPublication();
							if (MovedNode != AfterMove.Nodes.end() && BeforeMoveNode != BeforeMove.Nodes.end() &&
								(MovedNode->X != BeforeMoveNode->X || MovedNode->Y != BeforeMoveNode->Y))
							{
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeMove);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterMove);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == MoveBaseline &&
									std::abs(Drafts.FindDraft(ProjectValue, GestureMaterial->ID)->RoughnessFactor - 0.37f) < 1.0e-5f &&
								Drafts.IsDirty(ProjectValue, GestureMaterial->ID));
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == BeforeMixedGraphEdit &&
									std::abs(Drafts.FindDraft(ProjectValue, GestureMaterial->ID)->RoughnessFactor - 0.37f) < 1.0e-5f &&
									Drafts.IsDirty(ProjectValue, GestureMaterial->ID));
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Undo) && CanvasGraph() == SavedGraphBeforeMixedHistory &&
									std::abs(Drafts.FindDraft(ProjectValue, GestureMaterial->ID)->RoughnessFactor -
										SavedRoughnessBeforeMixedHistory) < 1.0e-5f &&
									!Drafts.IsDirty(ProjectValue, GestureMaterial->ID) && !GestureSession->IsDirty());
								const bool RedidDetails = EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Redo);
								const float RedoneRoughness = Drafts.FindDraft(ProjectValue, GestureMaterial->ID)->RoughnessFactor;
								PF_CHECK(Tests, RedidDetails && CanvasGraph() == BeforeMixedGraphEdit &&
								std::abs(RedoneRoughness - 0.37f) < 1.0e-5f);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterMixedGraphEdit);
								PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*GestureSession,
									PulseForgeEditor::EditorDocumentCommand::Redo) && CanvasGraph() == AfterMove &&
									Drafts.IsDirty(ProjectValue, GestureMaterial->ID) && GestureSession->IsDirty());
								CheckAdapterPublication();
								PF_CHECK(Tests, EditorRegistry.Save(*GestureSession) &&
									!Drafts.IsDirty(ProjectValue, GestureMaterial->ID) && !GestureSession->IsDirty());
							}
						}
							CheckAdapterPublication();
							const bool GestureSavedByEditor = EditorRegistry.Save(*GestureSession);
							if (!GestureSavedByEditor) std::cerr << "Registered Material gesture save failed: " << Actions.SaveError << "\n";
							PF_CHECK(Tests, GestureSavedByEditor);
						}
						PF_CHECK(Tests, Documents.Close(GestureIdentity,
							PulseForgeEditor::EditorDocumentCloseChoice::Discard, {}, [](const auto&) { return true; }) ==
							PulseForgeEditor::EditorDocumentCloseStatus::Closed);
					}
				}
			}
			}
		}
		}
		// Exercise the real registered Material workspace with non-default PBR fallbacks. These
		// values are Material fields, so the shared canvas projection must round-trip them through
		// the same draft/history that the Details panel edits.
		{
			MaterialGraphSource FallbackGraph;
			FallbackGraph.GraphID = PulseForge::UUID(90, 1);
			FallbackGraph.Nodes = {
				{ PulseForge::UUID(90, 2), MaterialGraphNodeKind::ColorConstant, 0.0f, {}, 80.0, 80.0 },
				{ PulseForge::UUID(90, 3), MaterialGraphNodeKind::PbrOutput, 0.0f, {}, 520.0, 80.0 },
				{ PulseForge::UUID(90, 4), MaterialGraphNodeKind::FloatConstant, 0.61f, {}, 80.0, 320.0 },
				{ PulseForge::UUID(90, 5), MaterialGraphNodeKind::ColorConstant, 0.0f, {}, 80.0, 520.0 }
			};
			FallbackGraph.Nodes.front().Color = { 0.24f, 0.36f, 0.48f };
			FallbackGraph.Nodes.back().Color = { 1.5f, -0.25f, 0.48f };
			FallbackGraph.Connections = {
				{ PulseForge::UUID(91, 1), PulseForge::UUID(90, 2), PulseForge::UUID(90, 3), 0 }
			};
			MaterialAssetDesc FallbackDescription = Initial;
			FallbackDescription.Graph = FallbackGraph;
			FallbackDescription.BaseColorTexture = {};
			FallbackDescription.MetallicFactor = 0.37f;
			FallbackDescription.RoughnessFactor = 0.92f;
			FallbackDescription.AlphaMode = MaterialAlphaMode::Mask;
			FallbackDescription.AlphaCutoff = 0.4f;
			FallbackDescription.NormalScale = 1.25f;
			FallbackDescription.OcclusionStrength = 0.6f;
			FallbackDescription.EmissiveFactor = { 0.5f, 1.25f, 2.0f };
			auto FallbackAsset = MaterialAssetService::Create(ProjectValue.GetAssetRegistry(), ProjectValue.GetRootPath(),
				"Assets/Materials/OutputFallback.material", Initial);
			PF_CHECK(Tests, FallbackAsset.has_value());
			if (FallbackAsset)
			{
				auto FallbackSaved = MaterialAssetService::Save(FallbackAsset->ID, ProjectValue.GetRootPath(),
					ProjectValue.GetAssetRegistry(), FallbackDescription);
				PF_CHECK(Tests, FallbackSaved.has_value());
				const PulseForgeEditor::EditorDocumentIdentity FallbackIdentity{ ProjectValue.GetDescription().ID,
					FallbackAsset->ID, PulseForgeEditor::EditorDocumentKind::Material };
				auto FallbackOpened = Documents.Open(FallbackIdentity, FallbackAsset->ProjectRelativePath,
					"OutputFallback.material", PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip);
				PF_CHECK(Tests, FallbackOpened.has_value());
				const auto FallbackContext = PulseForgeEditor::EditorDocumentEditorContext{ FallbackIdentity,
					ProjectValue.GetRootPath(), FallbackAsset->ProjectRelativePath, "OutputFallback.material",
					&ProjectValue.GetAssetRegistry() };
				auto* FallbackSession = Documents.Find(FallbackIdentity);
				PF_CHECK(Tests, FallbackSession && MaterialEditor.Open(*FallbackSession, FallbackContext));
				if (FallbackSession)
				{
					PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EnableCanvasTestCapture(*FallbackSession);
					PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::CapturePropertyBounds(MaterialPanel, true);
					struct FallbackCanvasImGuiContext final
					{
						ImGuiContext* Context = ImGui::CreateContext();
						~FallbackCanvasImGuiContext() { if (Context) ImGui::DestroyContext(Context); }
					} FallbackImGuiScope;
					PF_CHECK(Tests, FallbackImGuiScope.Context != nullptr);
					if (FallbackImGuiScope.Context)
					{
						auto& FallbackIO = ImGui::GetIO();
						FallbackIO.IniFilename = nullptr;
						FallbackIO.LogFilename = nullptr;
						FallbackIO.DisplaySize = ImVec2(1440.0f, 2200.0f);
						FallbackIO.DeltaTime = 1.0f / 60.0f;
						FallbackIO.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
						FallbackIO.ConfigErrorRecoveryEnableAssert = false;
						FallbackIO.ConfigErrorRecoveryEnableTooltip = false;
						FallbackIO.ConfigInputTrickleEventQueue = false;
						auto& ClipboardPlatform = ImGui::GetPlatformIO();
						ClipboardPlatform.Platform_GetClipboardTextFn = GetMaterialGraphTestClipboard;
						ClipboardPlatform.Platform_SetClipboardTextFn = SetMaterialGraphTestClipboard;
						bool FallbackMouseDown = false;
						bool FocusFallbackHost = true;
						bool FocusFallbackBrowser = true;
						const auto DrawFallbackFrame = [&](std::optional<std::array<float, 2>> Pointer = std::nullopt,
							std::optional<bool> LeftDown = std::nullopt, bool Control = false,
							ImGuiKey Key = ImGuiKey_None, bool KeyDown = false, const char* Typed = nullptr)
						{
							if (Typed) FallbackIO.AddInputCharactersUTF8(Typed);
							if (Pointer) FallbackIO.AddMousePosEvent((*Pointer)[0], (*Pointer)[1]);
							if (LeftDown)
							{
								FallbackIO.AddMouseButtonEvent(ImGuiMouseButton_Left, *LeftDown);
								FallbackMouseDown = *LeftDown;
							}
							FallbackIO.AddKeyEvent(ImGuiMod_Ctrl, Control);
							if (Key != ImGuiKey_None) FallbackIO.AddKeyEvent(Key, KeyDown);
							ImGui::NewFrame();
							if (Pointer) FallbackIO.MousePos = ImVec2((*Pointer)[0], (*Pointer)[1]);
							FallbackIO.MouseDown[ImGuiMouseButton_Left] = FallbackMouseDown;
							FallbackIO.KeyCtrl = Control;
							if (Key != ImGuiKey_None)
							{
								auto* Data = ImGui::GetKeyData(Key);
								Data->Down = KeyDown;
								Data->DownDuration = KeyDown ? 0.0f : -1.0f;
							}
							if (FocusFallbackHost)
							{
								ImGui::SetNextWindowFocus();
								FocusFallbackHost = false;
							}
							ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
							ImGui::SetNextWindowSize(FallbackIO.DisplaySize);
							ImGui::Begin("RegisteredMaterialFallbackHost", nullptr,
								ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
							PF_CHECK(Tests, EditorRegistry.DrawWorkspace(*FallbackSession));
							ImGui::End();
							ImGui::Render();
						};
						const auto DrawFallbackBrowserDetailsFrame = [&](std::optional<std::array<float, 2>> Pointer = std::nullopt,
							std::optional<bool> LeftDown = std::nullopt, bool Control = false,
							ImGuiKey Key = ImGuiKey_None, bool KeyDown = false, const char* Typed = nullptr)
						{
							if (Typed) FallbackIO.AddInputCharactersUTF8(Typed);
							if (Pointer) FallbackIO.AddMousePosEvent((*Pointer)[0], (*Pointer)[1]);
							if (LeftDown)
							{
								FallbackIO.AddMouseButtonEvent(ImGuiMouseButton_Left, *LeftDown);
								FallbackMouseDown = *LeftDown;
							}
							FallbackIO.AddKeyEvent(ImGuiMod_Ctrl, Control);
							if (Key != ImGuiKey_None) FallbackIO.AddKeyEvent(Key, KeyDown);
							ImGui::NewFrame();
							if (Pointer) FallbackIO.MousePos = ImVec2((*Pointer)[0], (*Pointer)[1]);
							FallbackIO.MouseDown[ImGuiMouseButton_Left] = FallbackMouseDown;
							FallbackIO.KeyCtrl = Control;
							if (Key != ImGuiKey_None)
							{
								auto* Data = ImGui::GetKeyData(Key);
								Data->Down = KeyDown;
								Data->DownDuration = KeyDown ? 0.0f : -1.0f;
							}
							if (FocusFallbackBrowser)
							{
								ImGui::SetNextWindowFocus();
								FocusFallbackBrowser = false;
							}
							ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
							ImGui::SetNextWindowSize(FallbackIO.DisplaySize);
							ImGui::Begin("RegisteredMaterialBrowserDetailsHost", nullptr,
								ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
							std::optional<PulseForge::AssetID> Selected = FallbackAsset->ID;
							const auto Assets = ProjectValue.GetAssetRegistry().GetAssets();
							MaterialPanel.DrawContents(&ProjectValue, Selected, Assets, Drafts, AssetSelector, Style, Actions);
							ImGui::End();
							ImGui::Render();
						};
					const auto FallbackCanvas = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GraphCanvas(*FallbackSession);
					auto* FallbackEmbedded = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EmbeddedGraphSession(*FallbackSession);
					PF_CHECK(Tests, FallbackCanvas && FallbackEmbedded);
					if (FallbackCanvas && FallbackEmbedded)
					{
						const auto CanvasGraph = [&]
						{
							return PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetGraph(*FallbackCanvas,
								*FallbackEmbedded);
						};
						const auto PinDefault = [&](std::string_view Key) -> double
						{
							const auto Graph = CanvasGraph();
							const auto Output = std::find_if(Graph.Nodes.begin(), Graph.Nodes.end(), [](const auto& Node)
								{ return Node.ID == PulseForge::UUID(90, 3); });
							if (Output == Graph.Nodes.end()) return std::numeric_limits<double>::quiet_NaN();
							const auto Pin = std::find_if(Output->Pins.begin(), Output->Pins.end(), [Key](const auto& Candidate)
								{ return Candidate.Key == Key; });
							return Pin != Output->Pins.end() && std::holds_alternative<double>(Pin->DefaultValue)
								? std::get<double>(Pin->DefaultValue) : std::numeric_limits<double>::quiet_NaN();
						};
						const auto PinControl = [&](std::string_view Key) -> std::optional<std::array<float, 4>>
						{
							const uint8_t Slot = Key == "metallic" ? 1 : 2;
							const auto PinID = PulseForge::GetMaterialGraphPinID(PulseForge::UUID(90, 3), false, Slot);
							const auto Presentations = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPresentation(
								*FallbackCanvas, *FallbackEmbedded);
							for (const auto& Node : Presentations)
								for (const auto& Pin : Node.Pins)
									if (Pin.PinID == PinID && Pin.PropertyControl)
									{
										const auto Minimum = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::CanvasToScreen(
											*FallbackCanvas, *FallbackEmbedded, Pin.PropertyControl->Minimum);
										const auto Maximum = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::CanvasToScreen(
											*FallbackCanvas, *FallbackEmbedded, Pin.PropertyControl->Maximum);
										return std::array<float, 4>{ static_cast<float>(Minimum.X), static_cast<float>(Minimum.Y),
											static_cast<float>(Maximum.X), static_cast<float>(Maximum.Y) };
									}
							return std::nullopt;
						};
						const auto ColorPinControl = [&](PulseForge::UUID NodeID) -> std::optional<std::array<float, 4>>
						{
							const auto Graph = CanvasGraph();
							const auto Node = std::find_if(Graph.Nodes.begin(), Graph.Nodes.end(),
								[NodeID](const auto& Candidate) { return Candidate.ID == NodeID; });
							if (Node == Graph.Nodes.end()) return std::nullopt;
							const auto ColorPin = std::find_if(Node->Pins.begin(), Node->Pins.end(),
								[](const auto& Pin) { return Pin.Key == "color"; });
							if (ColorPin == Node->Pins.end()) return std::nullopt;
							const auto Presentations = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPresentation(
								*FallbackCanvas, *FallbackEmbedded);
							for (const auto& PresentedNode : Presentations)
								for (const auto& Pin : PresentedNode.Pins)
									if (Pin.PinID == ColorPin->ID && Pin.PropertyControl)
									{
										const auto Minimum = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::CanvasToScreen(
											*FallbackCanvas, *FallbackEmbedded, Pin.PropertyControl->Minimum);
										const auto Maximum = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::CanvasToScreen(
											*FallbackCanvas, *FallbackEmbedded, Pin.PropertyControl->Maximum);
										return std::array<float, 4>{ static_cast<float>(Minimum.X), static_cast<float>(Minimum.Y),
											static_cast<float>(Maximum.X), static_cast<float>(Maximum.Y) };
									}
							return std::nullopt;
						};
						const auto ColorPinDefault = [&](PulseForge::UUID NodeID) -> std::optional<PulseForgeEditor::EditorGraphVector3>
						{
							const auto Graph = CanvasGraph();
							const auto Node = std::find_if(Graph.Nodes.begin(), Graph.Nodes.end(),
								[NodeID](const auto& Candidate) { return Candidate.ID == NodeID; });
							if (Node == Graph.Nodes.end()) return std::nullopt;
							const auto Pin = std::find_if(Node->Pins.begin(), Node->Pins.end(),
								[](const auto& Candidate) { return Candidate.Key == "color"; });
							if (Pin == Node->Pins.end() || !std::holds_alternative<PulseForgeEditor::EditorGraphVector3>(Pin->DefaultValue))
								return std::nullopt;
							return std::get<PulseForgeEditor::EditorGraphVector3>(Pin->DefaultValue);
						};
						const auto TypeColorComponent = [&](PulseForge::UUID NodeID, size_t Component, const char* Typed)
						{
							const auto Bounds = ColorPinControl(NodeID);
							PF_CHECK(Tests, Bounds.has_value() && Component < 3);
							if (!Bounds || Component >= 3) return;
							const float Gap = ImGui::GetStyle().ItemInnerSpacing.x;
							const float FieldWidth = ((*Bounds)[2] - (*Bounds)[0] - 2.0f * Gap) / 3.0f;
							const std::array<float, 2> Point{
								(*Bounds)[0] + Component * (FieldWidth + Gap) + FieldWidth * 0.5f,
								((*Bounds)[1] + (*Bounds)[3]) * 0.5f };
							const bool RestoreMacBehavior = FallbackIO.ConfigMacOSXBehaviors;
							FallbackIO.ConfigMacOSXBehaviors = false;
							DrawFallbackFrame(Point, false, true);
							DrawFallbackFrame(Point, true, true);
							DrawFallbackFrame(Point, false);
							DrawFallbackFrame(Point, false, false, ImGuiKey_None, false, Typed);
							DrawFallbackFrame(Point, false, false, ImGuiKey_Enter, true);
							DrawFallbackFrame(Point, false, false, ImGuiKey_Enter, false);
							FallbackIO.ConfigMacOSXBehaviors = RestoreMacBehavior;
							Drafts.FinalizePendingEdits(ProjectValue, false, Documents);
							DrawFallbackFrame();
						};
						const auto DragDetailsControl = [&](std::optional<std::array<float, 4>> Bounds, float DeltaX)
						{
							PF_CHECK(Tests, Bounds.has_value());
							if (!Bounds) return;
							const float X = ((*Bounds)[0] + (*Bounds)[2]) * 0.5f;
							const float Y = ((*Bounds)[1] + (*Bounds)[3]) * 0.5f;
							DrawFallbackFrame(std::array<float, 2>{ X, Y }, false);
							DrawFallbackFrame(std::array<float, 2>{ X, Y }, true);
							DrawFallbackFrame(std::array<float, 2>{ X + DeltaX, Y }, true);
							DrawFallbackFrame(std::array<float, 2>{ X + DeltaX, Y }, false);
							DrawFallbackFrame();
							Drafts.FinalizePendingEdits(ProjectValue, false, Documents);
							DrawFallbackFrame();
						};
					for (int Frame = 0; Frame < 3; ++Frame) DrawFallbackFrame();
					const auto OutputCommandPin = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
						*FallbackSession, PulseForge::UUID(90, 3), false, 0);
					const std::optional<std::array<float, 2>> CanvasCommandPoint = OutputCommandPin;
					PF_CHECK(Tests, CanvasCommandPoint.has_value());
					const uint64_t InitialFallbackRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					const auto InitialFallbackSessionRevision = FallbackSession->Revision;
					PF_CHECK(Tests, std::abs(PinDefault("metallic") - 0.37) < 1.0e-6 &&
						std::abs(PinDefault("roughness") - 0.92) < 1.0e-6 &&
						Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor == 0.37f &&
						Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor == 0.92f);
					PF_CHECK(Tests, PinControl("metallic").has_value() && PinControl("roughness").has_value() &&
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::MetallicControlBounds(MaterialPanel).has_value() &&
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::RoughnessControlBounds(MaterialPanel).has_value());
					PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, FallbackAsset->ID) && !FallbackSession->IsDirty() &&
						!Drafts.CanUndo(ProjectValue, FallbackAsset->ID) &&
						Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == InitialFallbackRevision &&
						FallbackSession->Revision == InitialFallbackSessionRevision);
					const auto GraphBeforeToolbarSearch = CanvasGraph();
					const uint64_t ToolbarCancelRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					const size_t ToolbarCancelHistoryCount = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					const bool ToolbarCancelDirty = Drafts.IsDirty(ProjectValue, FallbackAsset->ID);
					const auto AddButtonBounds = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetAddNodeButtonScreenBounds(
						*FallbackCanvas, *FallbackEmbedded);
					const std::array<float, 2> AddButtonPoint{
						static_cast<float>((AddButtonBounds.Minimum.X + AddButtonBounds.Maximum.X) * 0.5),
						static_cast<float>((AddButtonBounds.Minimum.Y + AddButtonBounds.Maximum.Y) * 0.5) };
					DrawFallbackFrame(AddButtonPoint, false);
					DrawFallbackFrame(AddButtonPoint, true);
					DrawFallbackFrame(AddButtonPoint, false);
					PF_CHECK(Tests, PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
						*FallbackCanvas, *FallbackEmbedded).SearchActive);
					DrawFallbackFrame(std::nullopt, std::nullopt, false, ImGuiKey_Escape, true);
					DrawFallbackFrame(std::nullopt, std::nullopt, false, ImGuiKey_Escape, false);
					PF_CHECK(Tests, !PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
						*FallbackCanvas, *FallbackEmbedded).SearchActive && CanvasGraph() == GraphBeforeToolbarSearch &&
						Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == ToolbarCancelRevision &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == ToolbarCancelHistoryCount &&
						Drafts.IsDirty(ProjectValue, FallbackAsset->ID) == ToolbarCancelDirty);
					const auto AddStandaloneMaterialNode = [&](std::string_view Query, std::string_view ExpectedType)
						-> PulseForge::UUID
					{
						const auto GraphBeforeSearch = CanvasGraph();
						const uint64_t RevisionBeforeSearch = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
						const bool WasDirtyBeforeSearch = Drafts.IsDirty(ProjectValue, FallbackAsset->ID);
						const auto ButtonBounds = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetAddNodeButtonScreenBounds(
							*FallbackCanvas, *FallbackEmbedded);
						PF_CHECK(Tests, ButtonBounds.Maximum.X > ButtonBounds.Minimum.X &&
							ButtonBounds.Maximum.Y > ButtonBounds.Minimum.Y);
						if (ButtonBounds.Maximum.X <= ButtonBounds.Minimum.X || ButtonBounds.Maximum.Y <= ButtonBounds.Minimum.Y)
							return {};
						const std::array<float, 2> ButtonPoint{
							static_cast<float>((ButtonBounds.Minimum.X + ButtonBounds.Maximum.X) * 0.5),
							static_cast<float>((ButtonBounds.Minimum.Y + ButtonBounds.Maximum.Y) * 0.5) };
						DrawFallbackFrame(ButtonPoint, false);
						DrawFallbackFrame(ButtonPoint, true);
						DrawFallbackFrame(ButtonPoint, false);
						const auto AfterToolbarClick = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
							*FallbackCanvas, *FallbackEmbedded);
						PF_CHECK(Tests, AfterToolbarClick.SearchActive);
						DrawFallbackFrame();
						const std::string SearchText(Query);
						DrawFallbackFrame(std::nullopt, std::nullopt, false, ImGuiKey_None, false, SearchText.c_str());
						DrawFallbackFrame();
						const auto Search = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetWireRoute(
							*FallbackCanvas, *FallbackEmbedded);
						PF_CHECK(Tests, Search.SearchActionTypeKeys.size() == 1 &&
							Search.SearchActionTypeKeys.front() == ExpectedType &&
							Search.FirstSearchResultBounds.Maximum.X > Search.FirstSearchResultBounds.Minimum.X &&
							Search.FirstSearchResultBounds.Maximum.Y > Search.FirstSearchResultBounds.Minimum.Y);
						PF_CHECK(Tests, CanvasGraph() == GraphBeforeSearch &&
							Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == RevisionBeforeSearch &&
							Drafts.IsDirty(ProjectValue, FallbackAsset->ID) == WasDirtyBeforeSearch);
						if (Search.SearchActionTypeKeys.size() != 1 ||
							Search.FirstSearchResultBounds.Maximum.X <= Search.FirstSearchResultBounds.Minimum.X ||
							Search.FirstSearchResultBounds.Maximum.Y <= Search.FirstSearchResultBounds.Minimum.Y) return {};
						const auto& ResultBounds = Search.FirstSearchResultBounds;
						const std::array<float, 2> ResultPoint{
							static_cast<float>((ResultBounds.Minimum.X + ResultBounds.Maximum.X) * 0.5),
							static_cast<float>((ResultBounds.Minimum.Y + ResultBounds.Maximum.Y) * 0.5) };
						DrawFallbackFrame(ResultPoint, false);
						DrawFallbackFrame(ResultPoint, true);
						DrawFallbackFrame(ResultPoint, false);
						DrawFallbackFrame();
						const auto Committed = CanvasGraph();
						const auto Added = std::find_if(Committed.Nodes.begin(), Committed.Nodes.end(),
							[&](const auto& Node)
							{
								return Node.TypeKey == ExpectedType && std::none_of(GraphBeforeSearch.Nodes.begin(),
									GraphBeforeSearch.Nodes.end(), [&](const auto& Existing) { return Existing.ID == Node.ID; });
							});
						PF_CHECK(Tests, Added != Committed.Nodes.end() && Committed.Connections == GraphBeforeSearch.Connections &&
							Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->Graph->Nodes.size() == Committed.Nodes.size() &&
							Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == RevisionBeforeSearch + 1 &&
							Drafts.IsDirty(ProjectValue, FallbackAsset->ID) && FallbackSession->IsDirty() &&
							PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GetEmbeddedError(*FallbackSession).empty());
						return Added == Committed.Nodes.end() ? PulseForge::UUID{} : Added->ID;
					};
					const PulseForge::UUID ToolbarColorNode = AddStandaloneMaterialNode(
						"Color Constant", "pulseforge.material.color-constant");
					PF_CHECK(Tests, !ToolbarColorNode.IsNil());
					const auto GraphAfterToolbarColor = CanvasGraph();
					const PulseForge::UUID ToolbarScalarNode = AddStandaloneMaterialNode(
						"Scalar Constant", "pulseforge.material.float-constant");
					PF_CHECK(Tests, !ToolbarScalarNode.IsNil());
					const auto GraphAfterToolbarNodes = CanvasGraph();
					PF_CHECK(Tests, GraphAfterToolbarNodes.Nodes.size() == GraphBeforeToolbarSearch.Nodes.size() + 2 &&
						GraphAfterToolbarNodes.Connections == GraphBeforeToolbarSearch.Connections);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphAfterToolbarColor);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphBeforeToolbarSearch && !Drafts.IsDirty(ProjectValue, FallbackAsset->ID) &&
						!FallbackSession->IsDirty());
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphAfterToolbarColor);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphAfterToolbarNodes && Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					PF_CHECK(Tests, EditorRegistry.Save(*FallbackSession) &&
						!Drafts.IsDirty(ProjectValue, FallbackAsset->ID) && !FallbackSession->IsDirty());
					// Exercise the Color Constant's three real shared-canvas scalar controls. A value
					// that normalizes to the existing endpoint must not create a revision or history state.
					const PulseForgeEditor::EditorGraphVector3 InitialColorValue{ 0.24, 0.36, 0.48 };
					const PulseForgeEditor::EditorGraphVector3 ExistingOutOfRangeColor{ 1.5, -0.25, 0.48 };
					const auto NearColor = [](const std::optional<PulseForgeEditor::EditorGraphVector3>& Actual,
						const PulseForgeEditor::EditorGraphVector3& Expected)
					{
						return Actual && std::abs(Actual->X - Expected.X) < 1.0e-5 &&
							std::abs(Actual->Y - Expected.Y) < 1.0e-5 && std::abs(Actual->Z - Expected.Z) < 1.0e-5;
					};
					const auto ColorBeforeEdits = ColorPinDefault(PulseForge::UUID(90, 2));
					PF_CHECK(Tests, NearColor(ColorBeforeEdits, InitialColorValue));
					PF_CHECK(Tests, NearColor(ColorPinDefault(PulseForge::UUID(90, 5)), ExistingOutOfRangeColor));
					const auto ColorHistoryBefore = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					const auto ColorRevisionBefore = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					TypeColorComponent(PulseForge::UUID(90, 2), 0, "-2.5");
					const auto RedClamped = ColorPinDefault(PulseForge::UUID(90, 2));
					PF_CHECK(Tests, RedClamped && RedClamped->X == 0.0 && std::abs(RedClamped->Y - 0.36) < 1.0e-5 &&
						std::abs(RedClamped->Z - 0.48) < 1.0e-5 &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == ColorHistoryBefore + 1);
					TypeColorComponent(PulseForge::UUID(90, 2), 1, "2.5");
					const auto GreenClamped = ColorPinDefault(PulseForge::UUID(90, 2));
					PF_CHECK(Tests, GreenClamped && GreenClamped->X == 0.0 && GreenClamped->Y == 1.0 &&
						std::abs(GreenClamped->Z - 0.48) < 1.0e-5 &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == ColorHistoryBefore + 2);
					const auto NoOpAtColorBoundRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					const auto NoOpAtColorBoundHistory = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					TypeColorComponent(PulseForge::UUID(90, 2), 1, "1.25");
					PF_CHECK(Tests, ColorPinDefault(PulseForge::UUID(90, 2)) == GreenClamped &&
						Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == NoOpAtColorBoundRevision &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == NoOpAtColorBoundHistory);
					TypeColorComponent(PulseForge::UUID(90, 2), 2, "0.375");
					const auto ColorAfterEdits = ColorPinDefault(PulseForge::UUID(90, 2));
					PF_CHECK(Tests, ColorAfterEdits && ColorAfterEdits->X == 0.0 && ColorAfterEdits->Y == 1.0 &&
						ColorAfterEdits->Z == 0.375 && Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == ColorRevisionBefore + 3 &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == ColorHistoryBefore + 3 &&
						Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					for (const auto Expected : { *GreenClamped, *RedClamped, InitialColorValue })
					{
						PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
							PulseForgeEditor::EditorDocumentCommand::Undo));
						DrawFallbackFrame();
						const auto Undone = ColorPinDefault(PulseForge::UUID(90, 2));
						PF_CHECK(Tests, NearColor(Undone, Expected));
					}
					PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, FallbackAsset->ID) && !FallbackSession->IsDirty());
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					const auto RedoneRed = ColorPinDefault(PulseForge::UUID(90, 2));
					PF_CHECK(Tests, NearColor(RedoneRed, *RedClamped));
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					const auto RedoneGreen = ColorPinDefault(PulseForge::UUID(90, 2));
					PF_CHECK(Tests, NearColor(RedoneGreen, *GreenClamped));
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					PF_CHECK(Tests, ColorPinDefault(PulseForge::UUID(90, 2)) == ColorAfterEdits);
					PF_CHECK(Tests, EditorRegistry.Save(*FallbackSession) && !Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					const auto CleanColorRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					const auto CleanColorHistory = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					TypeColorComponent(PulseForge::UUID(90, 2), 1, "1.25");
					TypeColorComponent(PulseForge::UUID(90, 2), 0, "nan");
					PF_CHECK(Tests, ColorPinDefault(PulseForge::UUID(90, 2)) == ColorAfterEdits &&
						Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == CleanColorRevision &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == CleanColorHistory &&
						!Drafts.IsDirty(ProjectValue, FallbackAsset->ID) && !FallbackSession->IsDirty());
					const auto LegacyEditHistory = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					TypeColorComponent(PulseForge::UUID(90, 5), 2, "0.625");
					const PulseForgeEditor::EditorGraphVector3 EditedOutOfRangeColor{ 1.5, -0.25, 0.625 };
					PF_CHECK(Tests, NearColor(ColorPinDefault(PulseForge::UUID(90, 5)), EditedOutOfRangeColor) &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == LegacyEditHistory + 1);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, NearColor(ColorPinDefault(PulseForge::UUID(90, 5)), ExistingOutOfRangeColor));
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					PF_CHECK(Tests, NearColor(ColorPinDefault(PulseForge::UUID(90, 5)), EditedOutOfRangeColor));
					PF_CHECK(Tests, EditorRegistry.Save(*FallbackSession) && !Drafts.IsDirty(ProjectValue, FallbackAsset->ID));


					const auto TypeDetailsFactor = [&](bool Metallic, const char* Typed)
					{
						const auto Bounds = Metallic
							? PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::MetallicControlBounds(MaterialPanel)
							: PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::RoughnessControlBounds(MaterialPanel);
						PF_CHECK(Tests, Bounds.has_value());
						if (!Bounds) return;
						const std::array<float, 2> Point{ ((*Bounds)[0] + (*Bounds)[2]) * 0.5f,
							((*Bounds)[1] + (*Bounds)[3]) * 0.5f };
						// Replay the Windows Ctrl-click gesture on all CI hosts.
						const bool RestoreMacBehavior = FallbackIO.ConfigMacOSXBehaviors;
						FallbackIO.ConfigMacOSXBehaviors = false;
						DrawFallbackFrame(Point, false, true);
						DrawFallbackFrame(Point, true, true);
						DrawFallbackFrame(Point, false);
						DrawFallbackFrame(Point, false, false, ImGuiKey_None, false, Typed);
						DrawFallbackFrame(Point, false, false, ImGuiKey_Enter, true);
						DrawFallbackFrame(Point, false, false, ImGuiKey_Enter, false);
						FallbackIO.ConfigMacOSXBehaviors = RestoreMacBehavior;
						Drafts.FinalizePendingEdits(ProjectValue, false, Documents);
						DrawFallbackFrame();
					};
						const auto TypeDetailsControl = [&](auto&& DrawFrame,
							std::optional<std::array<float, 4>> Bounds, size_t Component, size_t Count, const char* Typed)
						{
							PF_CHECK(Tests, Bounds.has_value() && Count > 0 && Component < Count);
							if (!Bounds || Count == 0 || Component >= Count) return;
							const float Gap = ImGui::GetStyle().ItemInnerSpacing.x;
							const float Width = ((*Bounds)[2] - (*Bounds)[0] - (Count - 1) * Gap) / Count;
							const std::array<float, 2> Point{ (*Bounds)[0] + Component * (Width + Gap) + Width * 0.5f,
								((*Bounds)[1] + (*Bounds)[3]) * 0.5f };
							const bool RestoreMacBehavior = FallbackIO.ConfigMacOSXBehaviors;
							FallbackIO.ConfigMacOSXBehaviors = false;
							DrawFrame(Point, false, true);
							DrawFrame(Point, true, true);
							DrawFrame(Point, false);
							DrawFrame(Point, false, false, ImGuiKey_None, false, Typed);
							DrawFrame(Point, false, false, ImGuiKey_Enter, true);
							DrawFrame(Point, false, false, ImGuiKey_Enter, false);
							FallbackIO.ConfigMacOSXBehaviors = RestoreMacBehavior;
							Drafts.FinalizePendingEdits(ProjectValue, false, Documents);
							DrawFrame();
						};
					for (const bool Metallic : { true, false })
					{
						const char* Key = Metallic ? "metallic" : "roughness";
						const auto Factor = [&]
						{
							const auto* Draft = Drafts.FindDraft(ProjectValue, FallbackAsset->ID);
							return Metallic ? Draft->MetallicFactor : Draft->RoughnessFactor;
						};
						const float Original = Factor();
						const auto Revision = [&] { return Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID); };
						TypeDetailsFactor(Metallic, "-0.25");
						PF_CHECK(Tests, Factor() == 0.0f && PinDefault(Key) == 0.0);
						TypeDetailsFactor(Metallic, "1.25");
						PF_CHECK(Tests, Factor() == 1.0f && PinDefault(Key) == 1.0);
						const auto AtUpperBound = Revision();
						TypeDetailsFactor(Metallic, "1.25");
						PF_CHECK(Tests, Revision() == AtUpperBound && Factor() == 1.0f);
						(void)Drafts.ApplyHistoryStep(ProjectValue, FallbackAsset->ID, false, Documents);
						DrawFallbackFrame();
						PF_CHECK(Tests, Factor() == 0.0f && PinDefault(Key) == 0.0);
						(void)Drafts.ApplyHistoryStep(ProjectValue, FallbackAsset->ID, true, Documents);
						DrawFallbackFrame();
						PF_CHECK(Tests, Factor() == 1.0f && PinDefault(Key) == 1.0);
						(void)Drafts.ApplyHistoryStep(ProjectValue, FallbackAsset->ID, false, Documents);
						(void)Drafts.ApplyHistoryStep(ProjectValue, FallbackAsset->ID, false, Documents);
						DrawFallbackFrame();
						PF_CHECK(Tests, Factor() == Original && !Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					}

					const auto ReadDetailsMaterial = [&]() -> const MaterialAssetDesc&
						{ return *Drafts.FindDraft(ProjectValue, FallbackAsset->ID); };
					const auto InitialDetailsRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					const auto InitialDetailsHistory = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					TypeDetailsControl(DrawFallbackFrame,
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
						3, 4, "1.25");
					TypeDetailsControl(DrawFallbackFrame,
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
						1, 4, "nan");
					PF_CHECK(Tests, ReadDetailsMaterial().BaseColorFactor.a == 1.0f &&
						std::abs(ReadDetailsMaterial().BaseColorFactor.g - 0.3f) < 1.0e-5f &&
						Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == InitialDetailsRevision &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == InitialDetailsHistory &&
						!Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					TypeDetailsControl(DrawFallbackFrame,
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
						0, 4, "-0.25");
					TypeDetailsControl(DrawFallbackFrame,
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
						2, 4, "0.625");
					TypeDetailsControl(DrawFallbackFrame,
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
						3, 4, "0.75");
					TypeDetailsControl(DrawFallbackFrame,
						PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
						3, 4, "1.25");
					const auto BoundedBaseColor = ReadDetailsMaterial().BaseColorFactor;
					PF_CHECK(Tests, BoundedBaseColor.r == 0.0f && std::abs(BoundedBaseColor.g - 0.3f) < 1.0e-5f &&
						std::abs(BoundedBaseColor.b - 0.625f) < 1.0e-5f && BoundedBaseColor.a == 1.0f);
				const auto BaseColorAfterEditsRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
				const auto BaseColorAfterEditsHistory = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
				TypeDetailsControl(DrawFallbackFrame,
					PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::BaseColorFactorControlBounds(MaterialPanel),
					0, 4, "-2.0");
				PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == BaseColorAfterEditsRevision &&
					Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == BaseColorAfterEditsHistory &&
					ReadDetailsMaterial().BaseColorFactor == BoundedBaseColor);
				PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
					PulseForgeEditor::EditorDocumentCommand::Undo));
				DrawFallbackFrame();
			PF_CHECK(Tests, std::abs(ReadDetailsMaterial().BaseColorFactor.a - 0.75f) < 1.0e-5f);
			PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
				PulseForgeEditor::EditorDocumentCommand::Redo));
			DrawFallbackFrame();
				PF_CHECK(Tests, glm::all(glm::equal(ReadDetailsMaterial().BaseColorFactor, BoundedBaseColor)));

			TypeDetailsControl(DrawFallbackFrame,
				PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::AlphaCutoffControlBounds(MaterialPanel), 0, 1, "1.5");
			PF_CHECK(Tests, ReadDetailsMaterial().AlphaMode == MaterialAlphaMode::Mask &&
				ReadDetailsMaterial().AlphaCutoff == 1.0f);
		TypeDetailsControl(DrawFallbackFrame,
			PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::NormalScaleControlBounds(MaterialPanel), 0, 1, "10.0");
		PF_CHECK(Tests, ReadDetailsMaterial().NormalScale == 4.0f);
		PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
			PulseForgeEditor::EditorDocumentCommand::Undo));
		DrawFallbackFrame();
		PF_CHECK(Tests, std::abs(ReadDetailsMaterial().NormalScale - 1.25f) < 1.0e-5f);
		PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
			PulseForgeEditor::EditorDocumentCommand::Redo));
		DrawFallbackFrame();
		PF_CHECK(Tests, ReadDetailsMaterial().NormalScale == 4.0f);
		TypeDetailsControl(DrawFallbackFrame,
			PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::OcclusionStrengthControlBounds(MaterialPanel), 0, 1, "-1.0");
		PF_CHECK(Tests, ReadDetailsMaterial().OcclusionStrength == 0.0f);
		TypeDetailsControl(DrawFallbackFrame,
			PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::OcclusionStrengthControlBounds(MaterialPanel), 0, 1, "0.95");
		DragDetailsControl(PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::OcclusionStrengthControlBounds(MaterialPanel), 6.0f);
		PF_CHECK(Tests, ReadDetailsMaterial().OcclusionStrength == 1.0f);
		TypeDetailsControl(DrawFallbackFrame,
			PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::EmissiveFactorControlBounds(MaterialPanel), 0, 3, "5000.25");
		TypeDetailsControl(DrawFallbackFrame,
			PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::EmissiveFactorControlBounds(MaterialPanel), 1, 3, "-1.0");
		const glm::vec3 BoundedEmissive = ReadDetailsMaterial().EmissiveFactor;
		const auto EmissiveInvalidRevision = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
		const auto EmissiveInvalidHistory = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
		TypeDetailsControl(DrawFallbackFrame,
			PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::EmissiveFactorControlBounds(MaterialPanel), 2, 3, "nan");
		PF_CHECK(Tests, std::abs(BoundedEmissive.x - 5000.25f) < 1.0e-3f && BoundedEmissive.y == 0.0f &&
			std::abs(BoundedEmissive.z - 2.0f) < 1.0e-5f &&
			glm::all(glm::equal(ReadDetailsMaterial().EmissiveFactor, BoundedEmissive)) &&
			Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == EmissiveInvalidRevision &&
			Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == EmissiveInvalidHistory);
		PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) > InitialDetailsRevision &&
			Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) > InitialDetailsHistory &&
			Drafts.IsDirty(ProjectValue, FallbackAsset->ID));

					// The actual Details widgets edit the same values displayed on the shared canvas pins.
					DragDetailsControl(PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::MetallicControlBounds(MaterialPanel), 10.0f);
					const float DetailsMetallic = Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor;
					PF_CHECK(Tests, DetailsMetallic > 0.37f && DetailsMetallic <= 0.47f + 1.0e-4f &&
						std::abs(PinDefault("metallic") - DetailsMetallic) < 1.0e-5 &&
						std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor - 0.92f) < 1.0e-5f &&
						Drafts.CanUndo(ProjectValue, FallbackAsset->ID) && Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor - 0.37f) < 1.0e-5f &&
						std::abs(PinDefault("metallic") - 0.37) < 1.0e-5 && Drafts.CanUndo(ProjectValue, FallbackAsset->ID) &&
						Drafts.CanRedo(ProjectValue, FallbackAsset->ID));
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor - DetailsMetallic) < 1.0e-5f &&
						std::abs(PinDefault("metallic") - DetailsMetallic) < 1.0e-5);

					// Drag the Details roughness widget, then use the shared pin widget's +/- step buttons.
					DragDetailsControl(PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::RoughnessControlBounds(MaterialPanel), -10.0f);
					const float DetailsRoughness = Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor;
					PF_CHECK(Tests, DetailsRoughness < 0.92f && DetailsRoughness > 0.0f &&
						std::abs(PinDefault("roughness") - DetailsRoughness) < 1.0e-5);
					const auto ClickPinStep = [&](std::string_view Key, bool Plus)
					{
						DrawFallbackFrame();
						const auto Bounds = PinControl(Key);
						PF_CHECK(Tests, Bounds.has_value());
						if (!Bounds) return;
						const float Height = (*Bounds)[3] - (*Bounds)[1];
						const float X = (*Bounds)[2] - Height * (Plus ? 0.5f : 1.5f);
						const float Y = ((*Bounds)[1] + (*Bounds)[3]) * 0.5f;
						DrawFallbackFrame(std::array<float, 2>{ X, Y });
						DrawFallbackFrame(std::array<float, 2>{ X, Y }, true);
						DrawFallbackFrame(std::array<float, 2>{ X, Y }, false);
						DrawFallbackFrame();
					};
					const size_t HistoryBeforePinEdit = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					ClickPinStep("roughness", true);
					const float PinEditedRoughness = Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor;
					PF_CHECK(Tests, std::abs(PinEditedRoughness - (DetailsRoughness + 0.01f)) < 1.0e-4f &&
						std::abs(PinDefault("roughness") - PinEditedRoughness) < 1.0e-5 &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforePinEdit + 1);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor - DetailsRoughness) < 1.0e-5f &&
						std::abs(PinDefault("roughness") - DetailsRoughness) < 1.0e-5);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor - PinEditedRoughness) < 1.0e-5f);
					ClickPinStep("roughness", false);
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor - DetailsRoughness) < 1.0e-4f);
					const size_t HistoryBeforeMetallicPinEdit = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					ClickPinStep("metallic", true);
					const float PinEditedMetallic = Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor;
					PF_CHECK(Tests, std::abs(PinEditedMetallic - (DetailsMetallic + 0.01f)) < 1.0e-4f &&
						std::abs(PinDefault("metallic") - PinEditedMetallic) < 1.0e-5 &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeMetallicPinEdit + 1);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor - DetailsMetallic) < 1.0e-5f);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Redo));
					DrawFallbackFrame();
					ClickPinStep("metallic", false);
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor - DetailsMetallic) < 1.0e-4f);

					// Exercise both scalar inputs through the registered canvas. The wired channel hides
					// its inline fallback control; disconnecting it reveals the unchanged stored value.
					const auto DragScalarToMaterialInput = [&](uint8_t Slot)
					{
						DrawFallbackFrame();
						const auto ScalarOutput = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
							*FallbackSession, PulseForge::UUID(90, 4), true, 0);
						const auto TargetInput = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::PinScreenPosition(
							*FallbackSession, PulseForge::UUID(90, 3), false, Slot);
						PF_CHECK(Tests, ScalarOutput && TargetInput);
						if (!ScalarOutput || !TargetInput) return;
						DrawFallbackFrame(*ScalarOutput);
						DrawFallbackFrame(*ScalarOutput, true);
						for (int Step = 1; Step <= 10; ++Step)
						{
							const float T = static_cast<float>(Step) / 10.0f;
							DrawFallbackFrame(std::array<float, 2>{
								(*ScalarOutput)[0] + ((*TargetInput)[0] - (*ScalarOutput)[0]) * T,
								(*ScalarOutput)[1] + ((*TargetInput)[1] - (*ScalarOutput)[1]) * T }, true);
						}
						DrawFallbackFrame(*TargetInput, true);
						DrawFallbackFrame(*TargetInput, false);
					};
					const auto HasMaterialConnection = [](const PulseForge::MaterialAssetDesc& Material,
						uint8_t Slot)
					{
						return Material.Graph && std::any_of(Material.Graph->Connections.begin(), Material.Graph->Connections.end(),
							[Slot](const auto& Connection)
							{ return Connection.InputNode == PulseForge::UUID(90, 3) && Connection.InputSlot == Slot; });
					};
					DragScalarToMaterialInput(1);
					for (int Frame = 0; Frame < 3 && PinControl("metallic").has_value(); ++Frame) DrawFallbackFrame();
					const auto* MetallicConnectedDraft = Drafts.FindDraft(ProjectValue, FallbackAsset->ID);
					PF_CHECK(Tests, MetallicConnectedDraft && MetallicConnectedDraft->Graph &&
						MetallicConnectedDraft->Graph->Connections.size() == 2 && HasMaterialConnection(*MetallicConnectedDraft, 1) &&
						std::abs(MetallicConnectedDraft->MetallicFactor - DetailsMetallic) < 1.0e-5f &&
						std::abs(MetallicConnectedDraft->RoughnessFactor - DetailsRoughness) < 1.0e-5f &&
						!PinControl("metallic").has_value() && PinControl("roughness").has_value() &&
						std::abs(PinDefault("metallic") - DetailsMetallic) < 1.0e-5);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, !HasMaterialConnection(*Drafts.FindDraft(ProjectValue, FallbackAsset->ID), 1) &&
						PinControl("metallic").has_value() &&
						std::abs(PinDefault("metallic") - DetailsMetallic) < 1.0e-5);

					DragScalarToMaterialInput(2);
					for (int Frame = 0; Frame < 3 && PinControl("roughness").has_value(); ++Frame) DrawFallbackFrame();
					const auto* RoughnessConnectedDraft = Drafts.FindDraft(ProjectValue, FallbackAsset->ID);
					PF_CHECK(Tests, RoughnessConnectedDraft && RoughnessConnectedDraft->Graph &&
						RoughnessConnectedDraft->Graph->Connections.size() == 2 && HasMaterialConnection(*RoughnessConnectedDraft, 2) &&
						std::abs(RoughnessConnectedDraft->MetallicFactor - DetailsMetallic) < 1.0e-5f &&
						std::abs(RoughnessConnectedDraft->RoughnessFactor - DetailsRoughness) < 1.0e-5f &&
						PinControl("metallic").has_value() && !PinControl("roughness").has_value() &&
						std::abs(PinDefault("roughness") - DetailsRoughness) < 1.0e-5);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, !HasMaterialConnection(*Drafts.FindDraft(ProjectValue, FallbackAsset->ID), 2) &&
						PinControl("roughness").has_value() &&
						std::abs(PinDefault("roughness") - DetailsRoughness) < 1.0e-5);

					// Leave the output linked while checking that rejected deletion never changes this snapshot.
					DragScalarToMaterialInput(1);
					for (int Frame = 0; Frame < 3 && PinControl("metallic").has_value(); ++Frame) DrawFallbackFrame();

					// Establish a redo branch while keeping the output connected, then verify rejected
					// destructive actions preserve that branch and all document state.
					const float RoughnessBeforeRedoBranch = Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor;
					DragDetailsControl(PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::RoughnessControlBounds(MaterialPanel), 4.0f);
					PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor != RoughnessBeforeRedoBranch);
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					PF_CHECK(Tests, Drafts.CanRedo(ProjectValue, FallbackAsset->ID));

					// Native Delete and Cut reject a protected output before changing its wires, history,
					// clipboard or document state. Mixed selections reject atomically too.
					const auto GraphBeforeDelete = CanvasGraph();
					const auto OutputIsPresented = [&]
					{
						const auto Presentation = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetPresentation(
							*FallbackCanvas, *FallbackEmbedded);
						return std::any_of(Presentation.begin(), Presentation.end(), [](const auto& Node)
							{ return Node.NodeID == PulseForge::UUID(90, 3); });
					};
					PF_CHECK(Tests, GraphBeforeDelete.Connections.size() > 0 && OutputIsPresented());
					const uint64_t RevisionBeforeDelete = Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID);
					const uint64_t SessionRevisionBeforeDelete = FallbackSession->Revision;
					const bool DirtyBeforeDelete = Drafts.IsDirty(ProjectValue, FallbackAsset->ID);
					const bool SessionDirtyBeforeDelete = FallbackSession->IsDirty();
					const bool CanUndoBeforeDelete = Drafts.CanUndo(ProjectValue, FallbackAsset->ID);
					const bool CanRedoBeforeDelete = Drafts.CanRedo(ProjectValue, FallbackAsset->ID);
					Drafts.FinalizePendingEdits(ProjectValue, false, Documents);
					const size_t HistoryBeforeDelete = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*FallbackCanvas,
						*FallbackEmbedded, { PulseForge::UUID(90, 3) });
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_Delete, true);
					PF_CHECK(Tests, CanvasGraph() == GraphBeforeDelete && OutputIsPresented());
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_Delete, false);
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphBeforeDelete &&
						Drafts.GetContentRevision(ProjectValue, FallbackAsset->ID) == RevisionBeforeDelete &&
						FallbackSession->Revision == SessionRevisionBeforeDelete &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeDelete &&
						Drafts.IsDirty(ProjectValue, FallbackAsset->ID) == DirtyBeforeDelete &&
						FallbackSession->IsDirty() == SessionDirtyBeforeDelete &&
						Drafts.CanUndo(ProjectValue, FallbackAsset->ID) == CanUndoBeforeDelete &&
						Drafts.CanRedo(ProjectValue, FallbackAsset->ID) == CanRedoBeforeDelete &&
						PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::GetEmbeddedError(*FallbackSession).find(
							"PBR Output is required") != std::string::npos);
					MaterialGraphTestClipboard = "keep protected-cut clipboard";
					PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*FallbackCanvas,
						*FallbackEmbedded, { PulseForge::UUID(90, 3) });
					DrawFallbackFrame(CanvasCommandPoint, false, true, ImGuiKey_X, true);
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_X, false);
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphBeforeDelete && MaterialGraphTestClipboard == "keep protected-cut clipboard" &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeDelete &&
						Drafts.CanRedo(ProjectValue, FallbackAsset->ID) == CanRedoBeforeDelete);
					PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*FallbackCanvas,
						*FallbackEmbedded, { PulseForge::UUID(90, 2), PulseForge::UUID(90, 3) });
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_Delete, true);
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_Delete, false);
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == GraphBeforeDelete &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeDelete &&
						Drafts.CanRedo(ProjectValue, FallbackAsset->ID) == CanRedoBeforeDelete);
					PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*FallbackCanvas,
						*FallbackEmbedded, { PulseForge::UUID(90, 2) });
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_Delete, true);
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_Delete, false);
					DrawFallbackFrame();
					const auto GraphAfterOrdinaryDelete = CanvasGraph();
					PF_CHECK(Tests, std::none_of(GraphAfterOrdinaryDelete.Nodes.begin(), GraphAfterOrdinaryDelete.Nodes.end(),
						[](const auto& Node) { return Node.ID == PulseForge::UUID(90, 2); }));
					PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*FallbackSession,
						PulseForgeEditor::EditorDocumentCommand::Undo));
					DrawFallbackFrame();
					const auto GraphAfterOrdinaryUndo = CanvasGraph();
					PF_CHECK(Tests, std::any_of(GraphAfterOrdinaryUndo.Nodes.begin(), GraphAfterOrdinaryUndo.Nodes.end(),
						[](const auto& Node) { return Node.ID == PulseForge::UUID(90, 2); }));
					PulseForgeEditor::EditorGraphDocumentEditorTestAccess::SetSelectedNodes(*FallbackCanvas,
						*FallbackEmbedded, { PulseForge::UUID(90, 3) });
					const auto BeforeDuplicateOutput = CanvasGraph();
					const size_t HistoryBeforeOutputAttempts = Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID);
					DrawFallbackFrame(CanvasCommandPoint, false, true, ImGuiKey_D, true);
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_D, false);
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == BeforeDuplicateOutput &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeOutputAttempts);
					const auto CanvasBounds = PulseForgeEditor::EditorGraphDocumentEditorTestAccess::GetCanvasScreenBounds(
						*FallbackCanvas, *FallbackEmbedded);
					const std::array<float, 2> CanvasCenter{
						static_cast<float>((CanvasBounds.Minimum.X + CanvasBounds.Maximum.X) * 0.5),
						static_cast<float>((CanvasBounds.Minimum.Y + CanvasBounds.Maximum.Y) * 0.5) };
					DrawFallbackFrame(CanvasCommandPoint, false, true, ImGuiKey_C, true);
					DrawFallbackFrame(CanvasCommandPoint, false, false, ImGuiKey_C, false);
					const std::string OutputClipboard = MaterialGraphTestClipboard;
					DrawFallbackFrame(CanvasCenter, false, true, ImGuiKey_V, true);
					DrawFallbackFrame(CanvasCenter, false, false, ImGuiKey_V, false);
					DrawFallbackFrame();
					PF_CHECK(Tests, CanvasGraph() == BeforeDuplicateOutput && MaterialGraphTestClipboard == OutputClipboard &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeOutputAttempts);
					const auto OutputAdd = FallbackCanvas->AddNode(*FallbackEmbedded, "pulseforge.material.pbr-output", 900.0, 400.0);
					PF_CHECK(Tests, !OutputAdd && CanvasGraph() == BeforeDuplicateOutput &&
						Drafts.GetHistoryStateCount(ProjectValue, FallbackAsset->ID) == HistoryBeforeOutputAttempts);
					const auto GraphBeforeFallbackSave = *Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->Graph;
					const auto SameGraphContent = [](PulseForge::MaterialGraphSource Left, PulseForge::MaterialGraphSource Right)
					{
						std::sort(Left.Nodes.begin(), Left.Nodes.end(), [](const auto& A, const auto& B) { return A.ID < B.ID; });
						std::sort(Right.Nodes.begin(), Right.Nodes.end(), [](const auto& A, const auto& B) { return A.ID < B.ID; });
						std::sort(Left.Connections.begin(), Left.Connections.end(),
							[](const auto& A, const auto& B) { return A.ID < B.ID; });
						std::sort(Right.Connections.begin(), Right.Connections.end(),
							[](const auto& A, const auto& B) { return A.ID < B.ID; });
						return Left == Right;
					};
					PF_CHECK(Tests, EditorRegistry.Save(*FallbackSession));
					const auto FallbackLoaded = MaterialAssetService::LoadSourceSnapshot(
						FallbackAsset->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
					PF_CHECK(Tests, FallbackLoaded.has_value());
					if (FallbackLoaded)
					{
						PF_CHECK(Tests, FallbackLoaded->Description.Graph.has_value());
						if (FallbackLoaded->Description.Graph)
							PF_CHECK(Tests, SameGraphContent(*FallbackLoaded->Description.Graph, GraphBeforeFallbackSave));
						PF_CHECK(Tests, std::abs(FallbackLoaded->Description.MetallicFactor - DetailsMetallic) < 1.0e-5f);
						PF_CHECK(Tests, std::abs(FallbackLoaded->Description.RoughnessFactor - DetailsRoughness) < 1.0e-5f);
						PF_CHECK(Tests, glm::all(glm::equal(FallbackLoaded->Description.BaseColorFactor, BoundedBaseColor)) &&
							FallbackLoaded->Description.AlphaMode == MaterialAlphaMode::Mask &&
							FallbackLoaded->Description.AlphaCutoff == 1.0f && FallbackLoaded->Description.NormalScale == 4.0f &&
							FallbackLoaded->Description.OcclusionStrength == 1.0f &&
							glm::all(glm::equal(FallbackLoaded->Description.EmissiveFactor, BoundedEmissive)));
					}
					PF_CHECK(Tests, Documents.Close(FallbackIdentity, PulseForgeEditor::EditorDocumentCloseChoice::Discard, {},
						[](const auto&) { return true; }) == PulseForgeEditor::EditorDocumentCloseStatus::Closed);
					auto ReopenedFallback = Documents.Open(FallbackIdentity, FallbackAsset->ProjectRelativePath,
						"OutputFallback.material", PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip);
					PF_CHECK(Tests, ReopenedFallback.has_value());
					FallbackSession = Documents.Find(FallbackIdentity);
					PF_CHECK(Tests, FallbackSession && MaterialEditor.Open(*FallbackSession, FallbackContext));
					if (FallbackSession)
					{
						PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EnableCanvasTestCapture(*FallbackSession);
						FallbackEmbedded = PulseForgeEditor::EditorMaterialDocumentEditorTestAccess::EmbeddedGraphSession(*FallbackSession);
						DrawFallbackFrame();
						PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->MetallicFactor - DetailsMetallic) < 1.0e-5f &&
							std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor - DetailsRoughness) < 1.0e-5f &&
							std::abs(PinDefault("metallic") - DetailsMetallic) < 1.0e-5 &&
							std::abs(PinDefault("roughness") - DetailsRoughness) < 1.0e-5 &&
							ColorPinDefault(PulseForge::UUID(90, 2)) == ColorAfterEdits &&
							NearColor(ColorPinDefault(PulseForge::UUID(90, 5)), EditedOutOfRangeColor) &&
							glm::all(glm::equal(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->BaseColorFactor, BoundedBaseColor)) &&
							Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->AlphaCutoff == 1.0f &&
							Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->NormalScale == 4.0f &&
							Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->OcclusionStrength == 1.0f &&
							glm::all(glm::equal(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->EmissiveFactor, BoundedEmissive)) &&
							!Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
						DrawFallbackBrowserDetailsFrame();
						TypeDetailsControl(DrawFallbackBrowserDetailsFrame,
							PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::OcclusionStrengthControlBounds(MaterialPanel),
							0, 1, "0.35");
						PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->OcclusionStrength - 0.35f) < 1.0e-5f &&
							Drafts.IsDirty(ProjectValue, FallbackAsset->ID));
						DrawFallbackFrame();
						DragDetailsControl(PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::RoughnessControlBounds(MaterialPanel), 4.0f);
					PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, FallbackAsset->ID) &&
						EditorRegistry.Discard(*FallbackSession));
					DrawFallbackFrame();
					PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, FallbackAsset->ID)->RoughnessFactor - DetailsRoughness) < 1.0e-5f &&
						std::abs(PinDefault("roughness") - DetailsRoughness) < 1.0e-5 &&
						!Drafts.IsDirty(ProjectValue, FallbackAsset->ID) && !FallbackSession->IsDirty());
					PF_CHECK(Tests, Documents.Close(FallbackIdentity, PulseForgeEditor::EditorDocumentCloseChoice::Discard, {},
						[](const auto&) { return true; }) == PulseForgeEditor::EditorDocumentCloseStatus::Closed);
					}
					PulseForgeEditor::EditorMaterialDetailsPanelTestAccess::CapturePropertyBounds(MaterialPanel, false);
				}
			}
		}
		}
		}
		// Cook the source saved by the real Material document and load its typed product with the source hidden.
		const std::filesystem::path CookScenePath = Root / "Assets" / "Scenes" / "MaterialCook.scene";
		const std::filesystem::path CookOutput = Root.parent_path() / (Root.filename().string() + "-CookedGraph");
		std::filesystem::create_directories(CookScenePath.parent_path(), Error);
		PF_CHECK(Tests, !Error);
		Scene CookScene;
		auto CookEntity = CookScene.CreateEntity("Saved material graph cook consumer");
		PF_CHECK(Tests, CookEntity.has_value());
		if (CookEntity)
		{
			MeshRendererComponent Renderer;
			Renderer.MeshAsset = CookMeshMetadata->ID;
			Renderer.MaterialAsset = Material->ID;
			PF_CHECK(Tests, CookEntity->SetMeshRenderer(Renderer).has_value());
		}
		PF_CHECK(Tests, SceneSerializer::SaveToFile(CookScene, CookScenePath).has_value());
		const auto CookSceneMetadata = AssetMetadataSerializer::CreateForNewAsset(CookScenePath);
		PF_CHECK(Tests, CookSceneMetadata.has_value());
		if (CookSceneMetadata)
		{
			PF_CHECK(Tests, ProjectValue.GetAssetRegistry().Rebuild(Root).has_value());
			PF_CHECK(Tests, ProjectValue.SetStartScene(CookSceneMetadata->ID).has_value());
			auto CookSnapshot = AssetDependencyCatalogBuilder::Build(
				Root, ProjectValue.GetDescription().ID, 1);
			PF_CHECK(Tests, CookSnapshot.has_value());
			if (CookSnapshot)
			{
#if defined(_WIN32)
				const CookedAssetCompatibility Compatibility{ "Windows", "Vulkan", "pulseforge-runtime-v1" };
#elif defined(__APPLE__)
				const CookedAssetCompatibility Compatibility{ "macOS", "Vulkan", "pulseforge-runtime-v1" };
#else
				const CookedAssetCompatibility Compatibility{ "Linux", "Vulkan", "pulseforge-runtime-v1" };
#endif
				AssetCookRequest CookRequest{ *CookSnapshot, ProjectValue.GetFilePath(), CookSceneMetadata->ID,
					{ CookSceneMetadata->ID }, Compatibility, CookOutput };
				const auto Cooked = AssetCookService::Cook(CookRequest);
				if (!Cooked) std::cerr << "Saved Material graph cook failed: " << Cooked.error().Message << "\n";
				PF_CHECK(Tests, Cooked.has_value());
				if (Cooked)
				{
					const std::filesystem::path SavedSourcePath = Root / Material->ProjectRelativePath;
					const std::filesystem::path SavedSidecarPath = AssetMetadataSerializer::GetSidecarPath(SavedSourcePath);
					const std::filesystem::path HiddenSourcePath = SavedSourcePath.string() + ".hidden";
					const std::filesystem::path HiddenSidecarPath = SavedSidecarPath.string() + ".hidden";
					struct RestoreHiddenFile final
					{
						std::filesystem::path Original;
						std::filesystem::path Hidden;
						std::error_code Error;
						bool Hide()
						{
							std::filesystem::rename(Original, Hidden, Error);
							return !Error;
						}
						bool Restore()
						{
							if (std::filesystem::exists(Hidden, Error) && !Error)
								std::filesystem::rename(Hidden, Original, Error);
							return !Error;
						}
						~RestoreHiddenFile()
						{
							if (!Error && std::filesystem::exists(Hidden, Error) && !Error)
								std::filesystem::rename(Hidden, Original, Error);
						}
					} SourceRestore{ SavedSourcePath, HiddenSourcePath }, SidecarRestore{ SavedSidecarPath, HiddenSidecarPath };
					PF_CHECK(Tests, SourceRestore.Hide());
					if (!SourceRestore.Error)
					{
						PF_CHECK(Tests, SidecarRestore.Hide());
						if (!SidecarRestore.Error)
						{
							auto Provider = CookedContentProvider::Open(CookOutput, Compatibility);
							PF_CHECK(Tests, Provider.has_value());
							if (Provider)
							{
								const auto Product = (*Provider)->LoadGraphMaterialProduct(Material->ID);
								PF_CHECK(Tests, Product && Product->RecipeFingerprint.size() == 32 &&
									!Product->SpirV.empty());
								SceneRuntimeDesc RuntimeDescription;
								RuntimeDescription.Audio.OutputBackend = AudioOutputBackend::Null;
								PlayerSession CookedSession(*Provider, RuntimeDescription);
								PF_CHECK(Tests, CookedSession.Start().has_value() && CookedSession.IsCookedSession() &&
									CookedSession.GetProject() == nullptr);
								if (CookedSession.GetActiveScene())
								{
									const auto CookedEntity = CookedSession.GetActiveScene()->FindEntity(CookEntity->GetUUID());
									PF_CHECK(Tests, CookedEntity.has_value());
									if (CookedEntity)
									{
										const auto CookedRenderer = CookedEntity->GetMeshRenderer();
										PF_CHECK(Tests, CookedRenderer && CookedRenderer->has_value() &&
											(**CookedRenderer).MaterialAsset == std::optional<AssetID>(Material->ID));
									}
								}
								else PF_CHECK(Tests, false);
								MaterialAssetCache MaterialCache(*Provider);
								const auto RuntimeMaterial = MaterialCache.GetOrLoad(Material->ID);
								PF_CHECK(Tests, RuntimeMaterial.has_value());
								if (RuntimeMaterial)
								{
									const auto& BaseColor = RuntimeMaterial->get().BaseColorFactor;
									PF_CHECK(Tests, std::abs(BaseColor.r - 0.2f) < 1.0e-5f &&
										std::abs(BaseColor.g - 0.3f) < 1.0e-5f &&
										std::abs(BaseColor.b - 0.4f) < 1.0e-5f);
								}
								CookedSession.Stop();
							}
						}
						PF_CHECK(Tests, SidecarRestore.Restore());
					}
					PF_CHECK(Tests, SourceRestore.Restore());
				}
			}
		}
		std::filesystem::remove_all(CookOutput, Error);
		PF_CHECK(Tests, !Error);
		auto SecondMaterial = MaterialAssetService::Create(ProjectValue.GetAssetRegistry(), ProjectValue.GetRootPath(),
			"Assets/Materials/Independent.material", Initial);
		PF_CHECK(Tests, SecondMaterial.has_value());
		if (!SecondMaterial) return;
		const PulseForgeEditor::EditorDocumentIdentity SecondIdentity{ ProjectValue.GetDescription().ID, SecondMaterial->ID,
			PulseForgeEditor::EditorDocumentKind::Material };
		auto SecondSessionResult = Documents.Open(SecondIdentity, SecondMaterial->ProjectRelativePath, "Independent.material",
			PulseForgeEditor::EditorDocumentOpenPreference::NewNativeWindow);
		PF_CHECK(Tests, SecondSessionResult.has_value());
		if (!SecondSessionResult) return;
		auto* SecondSession = Documents.Find(SecondIdentity);
		PF_CHECK(Tests, SecondSession != nullptr);
		if (!SecondSession) return;
		const PulseForgeEditor::EditorDocumentEditorContext SecondContext{ SecondIdentity, ProjectValue.GetRootPath(),
			SecondMaterial->ProjectRelativePath, "Independent.material", &ProjectValue.GetAssetRegistry() };
		PF_CHECK(Tests, MaterialEditor.Open(*SecondSession, SecondContext));
		const auto FirstStart = *Drafts.FindDraft(ProjectValue, Material->ID);
		const auto SecondStart = *Drafts.FindDraft(ProjectValue, SecondMaterial->ID);
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, FirstStart));
		Drafts.FindDraft(ProjectValue, Material->ID)->MetallicFactor = 0.35f;
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, SecondMaterial->ID, SecondStart));
		Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->RoughnessFactor = 0.25f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Documents.MarkEdited(Identity));
		PF_CHECK(Tests, Documents.MarkEdited(SecondIdentity));
		const uint64_t SecondGeneration = SecondSession->SessionGeneration;
		const uint64_t SecondRevision = SecondSession->Revision;
		const std::string NativeHostID = SecondSession->HostID;
		const auto Transferred = Documents.Transfer(SecondIdentity, PulseForgeEditor::EditorDocumentManager::MainHostID, 1);
		PF_CHECK(Tests, Transferred && Transferred->Changed);
		PF_CHECK(Tests, SecondSession->SessionGeneration == SecondGeneration && SecondSession->HostID ==
			PulseForgeEditor::EditorDocumentManager::MainHostID && SecondSession->Revision == SecondRevision);
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, SecondMaterial->ID) &&
			std::abs(Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->RoughnessFactor - 0.25f) < 1.0e-5f &&
			Drafts.CanUndo(ProjectValue, SecondMaterial->ID));
		PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*SecondSession, PulseForgeEditor::EditorDocumentCommand::Undo));
		PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->RoughnessFactor - SecondStart.RoughnessFactor) < 1.0e-5f);
		PF_CHECK(Tests, EditorRegistry.DispatchFocusedCommand(*SecondSession, PulseForgeEditor::EditorDocumentCommand::Redo));
		PF_CHECK(Tests, SecondSession->SessionGeneration == SecondGeneration && SecondSession->HostID != NativeHostID &&
			std::abs(Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->RoughnessFactor - 0.25f) < 1.0e-5f);
		PF_CHECK(Tests, EditorRegistry.Save(*MaterialSession));
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, SecondMaterial->ID) && SecondSession->IsDirty());
		PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->RoughnessFactor - 0.25f) < 1.0e-5f);
		PF_CHECK(Tests, EditorRegistry.Save(*SecondSession));
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, SecondMaterial->ID) && !SecondSession->IsDirty());

		auto UnknownAsset = PulseForge::UUID::Generate();
		PF_CHECK(Tests, UnknownAsset.has_value());
		if (UnknownAsset) PF_CHECK(Tests, !Drafts.Save(ProjectValue, *UnknownAsset, Documents));

		const std::filesystem::path WrongTypePath = Root / "Assets" / "Materials" / "not-a-material.txt";
		{
			std::ofstream Output(WrongTypePath, std::ios::binary | std::ios::trunc);
			Output << "not a material";
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const auto WrongTypeRecord = AssetMetadataSerializer::CreateForNewAsset(WrongTypePath);
		PF_CHECK(Tests, WrongTypeRecord.has_value());
		PF_CHECK(Tests, ProjectValue.GetAssetRegistry().Rebuild(Root).has_value());
		if (WrongTypeRecord) PF_CHECK(Tests, !Drafts.Save(ProjectValue, WrongTypeRecord->ID, Documents));

		auto RemovedAsset = MaterialAssetService::Create(
			ProjectValue.GetAssetRegistry(), ProjectValue.GetRootPath(), "Assets/Materials/removed.material", Initial);
		PF_CHECK(Tests, RemovedAsset.has_value());
		if (!RemovedAsset) return;
		auto RemovedDraft = Drafts.LoadDraft(ProjectValue, RemovedAsset->ID);
		PF_CHECK(Tests, RemovedDraft.has_value());
		const PulseForgeEditor::EditorDocumentIdentity RemovedIdentity{ ProjectValue.GetDescription().ID, RemovedAsset->ID,
			PulseForgeEditor::EditorDocumentKind::Material };
		PF_CHECK(Tests, Documents
							.Open(RemovedIdentity, RemovedAsset->ProjectRelativePath, "removed.material",
								PulseForgeEditor::EditorDocumentOpenPreference::MainDocumentStrip)
							.has_value());
		const std::filesystem::path RemovedPath = Root / RemovedAsset->ProjectRelativePath;
		std::filesystem::remove(RemovedPath, Error);
		PF_CHECK(Tests, !Error);
		const std::filesystem::path RemovedSidecar = AssetMetadataSerializer::GetSidecarPath(RemovedPath);
		std::filesystem::remove(RemovedSidecar, Error);
		PF_CHECK(Tests, !Error);
		PF_CHECK(Tests, ProjectValue.GetAssetRegistry().Rebuild(Root).has_value());
		PF_CHECK(Tests, !Drafts.Save(ProjectValue, RemovedAsset->ID, Documents));
		PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, RemovedAsset->ID) != nullptr);
		PF_CHECK(Tests, Documents.Find(RemovedIdentity) != nullptr);

		const MaterialAssetDesc EditStart = Loaded->get();
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, EditStart));
		Loaded->get().BaseColorFactor.r = 0.85f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, Documents.MarkEdited(Identity));
		PF_CHECK(Tests, Drafts.CanUndo(ProjectValue, Material->ID));

		const auto Undone = Drafts.ApplyHistoryStep(ProjectValue, Material->ID, false, Documents);
		PF_CHECK(Tests, Undone.has_value() && *Undone);
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, !Documents.Find(Identity)->IsDirty());
		PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r - 0.2f) < 1.0e-5f);
		const uint64_t UnchangedSourceRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
		Drafts.ReconcileProjectSources(ProjectValue);
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID) && Drafts.CanRedo(ProjectValue, Material->ID));
		PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) == UnchangedSourceRevision);

		const auto Redone = Drafts.ApplyHistoryStep(ProjectValue, Material->ID, true, Documents);
		PF_CHECK(Tests, Redone.has_value() && *Redone);
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, Documents.Find(Identity)->IsDirty());
		auto RenamedMaterial = AssetOperations::Move(ProjectValue.GetAssetRegistry(), ProjectValue.GetRootPath(), Material->ID,
			"Assets/Materials/Renamed-draft.material");
		PF_CHECK(Tests, RenamedMaterial && RenamedMaterial->ID == Material->ID);
		if (RenamedMaterial)
		{
			const uint64_t DirtyContentRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
			*Material = *RenamedMaterial;
			Drafts.ReconcileProjectSources(ProjectValue);
			PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID) && Drafts.CanUndo(ProjectValue, Material->ID));
			PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r - 0.85f) < 1.0e-5f);
			PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) == DirtyContentRevision);
		}
		const uint64_t DirtyMaterialRevision = Drafts.GetContentRevision(ProjectValue, Material->ID);
		const uint64_t CleanMaterialRevision = Drafts.GetContentRevision(ProjectValue, SecondMaterial->ID);
		MaterialAssetDesc ExternalEdit = *Drafts.FindDraft(ProjectValue, Material->ID);
		ExternalEdit.BaseColorFactor = { 0.1f, 0.2f, 0.9f, 1.0f };
		PF_CHECK(Tests, MaterialAssetSerializer::SaveToFile(ExternalEdit, Root / Material->ProjectRelativePath).has_value());
		const auto ExternalBytes = MaterialAssetSerializer::Serialize(ExternalEdit);
		PF_CHECK(Tests, ExternalBytes.has_value());
		MaterialAssetDesc CleanExternalEdit = *Drafts.FindDraft(ProjectValue, SecondMaterial->ID);
		CleanExternalEdit.BaseColorFactor = { 0.65f, 0.55f, 0.45f, 1.0f };
		PF_CHECK(Tests, MaterialAssetSerializer::SaveToFile(CleanExternalEdit, Root / SecondMaterial->ProjectRelativePath).has_value());
		PF_CHECK(Tests, ProjectValue.GetAssetRegistry().Rebuild(Root).has_value());
		Drafts.ReconcileProjectSources(ProjectValue);
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, SecondMaterial->ID));
		PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, SecondMaterial->ID) != CleanMaterialRevision);
		PF_CHECK(Tests, Drafts.GetContentRevision(ProjectValue, Material->ID) == DirtyMaterialRevision);
		PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->BaseColorFactor.r - 0.65f) < 1.0e-5f);
		PF_CHECK(Tests, !Drafts.FindError(ProjectValue, SecondMaterial->ID));
		const auto RefreshedCleanSave = Drafts.Save(ProjectValue, SecondMaterial->ID, Documents);
		PF_CHECK(Tests, RefreshedCleanSave.has_value());
		const MaterialAssetDesc CleanEditStart = *Drafts.FindDraft(ProjectValue, SecondMaterial->ID);
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, SecondMaterial->ID, CleanEditStart));
		Drafts.FindDraft(ProjectValue, SecondMaterial->ID)->MetallicFactor = 0.42f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Documents.MarkEdited(SecondIdentity));
		const auto CleanAfterRefreshSave = Drafts.Save(ProjectValue, SecondMaterial->ID, Documents);
		PF_CHECK(Tests, CleanAfterRefreshSave.has_value() && !Drafts.IsDirty(ProjectValue, SecondMaterial->ID));
		PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r == 0.85f);
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, Documents.Find(Identity)->IsDirty());
		PF_CHECK(Tests, Drafts.FindError(ProjectValue, Material->ID) != nullptr);
		PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r - 0.85f) < 1.0e-5f);
		const bool ConflictedSave = MaterialSession && !EditorRegistry.Save(*MaterialSession);
		PF_CHECK(Tests, ConflictedSave);
		PF_CHECK(Tests, MaterialSession && MaterialSession->IsDirty());
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, Documents.Find(Identity)->IsDirty());
		{
			std::ifstream Input(Root / Material->ProjectRelativePath, std::ios::binary);
			const std::string OnDisk((std::istreambuf_iterator<char>(Input)), std::istreambuf_iterator<char>());
			PF_CHECK(Tests, ExternalBytes && OnDisk == *ExternalBytes);
		}
		auto ConflictSource = MaterialAssetService::Load(Material->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
		PF_CHECK(Tests, ConflictSource && std::abs(ConflictSource->BaseColorFactor.r - 0.1f) < 1.0e-5f);
		PF_CHECK(Tests, MaterialSession && EditorRegistry.Discard(*MaterialSession));
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, std::abs(Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r - 0.1f) < 1.0e-5f);
		const auto DiscardBaseline = MaterialAssetService::LoadSourceSnapshot(
			Material->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
		PF_CHECK(Tests, DiscardBaseline && Drafts.Save(ProjectValue, Material->ID, Documents));
		const MaterialAssetDesc RetryStart = *Drafts.FindDraft(ProjectValue, Material->ID);
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, RetryStart));
		Drafts.FindDraft(ProjectValue, Material->ID)->BaseColorFactor.r = 0.85f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Documents.MarkEdited(Identity));
		const bool Saved = MaterialSession && EditorRegistry.Save(*MaterialSession);
		PF_CHECK(Tests, Saved);
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, !Documents.Find(Identity)->IsDirty());
		auto Persisted = MaterialAssetService::Load(Material->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
		PF_CHECK(Tests, Persisted && std::abs(Persisted->BaseColorFactor.r - 0.85f) < 1.0e-5f);

		const MaterialAssetDesc SavedState = *Drafts.FindDraft(ProjectValue, Material->ID);
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, SavedState));
		Drafts.FindDraft(ProjectValue, Material->ID)->MetallicFactor = 0.7f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Documents.MarkEdited(Identity));
		PF_CHECK(Tests, Drafts.Reload(ProjectValue, Material->ID, Documents).has_value());
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, !Documents.Find(Identity)->IsDirty());
		PF_CHECK(Tests, Drafts.FindDraft(ProjectValue, Material->ID)->MetallicFactor == SavedState.MetallicFactor);

		const MaterialAssetDesc RevertStart = *Drafts.FindDraft(ProjectValue, Material->ID);
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, RevertStart));
		Drafts.FindDraft(ProjectValue, Material->ID)->RoughnessFactor = 0.15f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Documents.MarkEdited(Identity));
		const auto MaterialPath = Root / Material->ProjectRelativePath;
#if defined(_WIN32)
		const auto LastSavedBytes = MaterialAssetSerializer::Serialize(SavedState);
		HANDLE LockedMaterial = CreateFileW(MaterialPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		PF_CHECK(Tests, LockedMaterial != INVALID_HANDLE_VALUE);
		if (LockedMaterial != INVALID_HANDLE_VALUE)
		{
			const auto FailedReplacement = Drafts.Save(ProjectValue, Material->ID, Documents);
			PF_CHECK(Tests, !FailedReplacement);
			PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID) && Documents.Find(Identity)->IsDirty());
			{
				std::ifstream Input(MaterialPath, std::ios::binary);
				const std::string UnchangedBytes((std::istreambuf_iterator<char>(Input)), std::istreambuf_iterator<char>());
				PF_CHECK(Tests, LastSavedBytes && UnchangedBytes == *LastSavedBytes);
			}
			CloseHandle(LockedMaterial);
			const auto RetriedReplacement = Drafts.Save(ProjectValue, Material->ID, Documents);
			PF_CHECK(Tests, RetriedReplacement.has_value());
			PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID) && !Documents.Find(Identity)->IsDirty());
		}
#endif
		const MaterialAssetDesc MissingSourceEditStart = *Drafts.FindDraft(ProjectValue, Material->ID);
		PF_CHECK(Tests, Drafts.BeginEdit(ProjectValue, Material->ID, MissingSourceEditStart));
		Drafts.FindDraft(ProjectValue, Material->ID)->RoughnessFactor = 0.35f;
		Drafts.FinalizePendingEdits(false);
		PF_CHECK(Tests, Documents.MarkEdited(Identity));
		const auto BaselineBeforeMissingSource = MaterialAssetService::LoadSourceSnapshot(
			Material->ID, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry());
		PF_CHECK(Tests, BaselineBeforeMissingSource.has_value());
		std::filesystem::remove(MaterialPath, Error);
		PF_CHECK(Tests, !Error);
		std::filesystem::create_directory(MaterialPath, Error);
		PF_CHECK(Tests, !Error);
		const auto FailedSave = Drafts.Save(ProjectValue, Material->ID, Documents);
		PF_CHECK(Tests, !FailedSave);
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID));
		PF_CHECK(Tests, Documents.Find(Identity)->IsDirty());
		PF_CHECK(Tests, !Drafts.Reload(ProjectValue, Material->ID, Documents));
		PF_CHECK(Tests, Drafts.IsDirty(ProjectValue, Material->ID));
		const auto DirtyAssets = Drafts.GetDirtyAssets(ProjectValue);
		PF_CHECK(Tests, DirtyAssets.size() == 1 && DirtyAssets.front() == Material->ID);
		std::filesystem::remove_all(MaterialPath, Error);
		PF_CHECK(Tests, !Error);
		if (BaselineBeforeMissingSource)
		{
			std::ofstream Output(MaterialPath, std::ios::binary | std::ios::trunc);
			Output.write(BaselineBeforeMissingSource->SourceBytes.data(),
				static_cast<std::streamsize>(BaselineBeforeMissingSource->SourceBytes.size()));
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const auto MissingSourceRetry = Drafts.Save(ProjectValue, Material->ID, Documents);
		PF_CHECK(Tests, MissingSourceRetry.has_value());
		PF_CHECK(Tests, !Drafts.IsDirty(ProjectValue, Material->ID) && !Documents.Find(Identity)->IsDirty());
	}
	void TestProjectFiles(TestRunner& Tests)
	{
		using namespace PulseForge;
		const auto ProjectIdentifier = PulseForge::UUID::Generate();
		PF_CHECK(Tests, ProjectIdentifier.has_value());
		if (!ProjectIdentifier) return;

		std::error_code FileError;
		const std::filesystem::path TemporaryDirectory = std::filesystem::temp_directory_path(FileError);
		PF_CHECK(Tests, !FileError);
		if (FileError) return;

		const std::filesystem::path Root = TemporaryDirectory / ("PulseForgeProject-" + ProjectIdentifier->ToString());
		const std::filesystem::path RelocatedRoot = Root.parent_path() / (Root.filename().string() + "-relocated");
		struct ProjectCleanup
		{
			std::filesystem::path First;
			std::filesystem::path Second;
			~ProjectCleanup()
			{
				std::error_code Error;
				std::filesystem::remove_all(First, Error);
				Error.clear();
				std::filesystem::remove_all(Second, Error);
			}
		} Cleanup{ Root, RelocatedRoot };

		const std::filesystem::path ProjectFile = Root / "Example.pfproj";
		auto Created = Project::Create(ProjectFile, "Example Project");
		PF_CHECK(Tests, Created.has_value());
		if (!Created) return;
		std::stop_source CancelledOpen;
		CancelledOpen.request_stop();
		const auto CancelledProjectOpen = Project::Open(ProjectFile, nullptr, CancelledOpen.get_token());
		PF_CHECK(Tests, !CancelledProjectOpen && CancelledProjectOpen.error().Code == ProjectErrorCode::Cancelled);
		PF_CHECK(Tests, Created->GetDescription().Name == "Example Project");
		PF_CHECK(Tests, !Created->GetDescription().StartScene.has_value());
		PF_CHECK(Tests, std::filesystem::is_directory(Root / "Assets"));
		PF_CHECK(Tests, !Project::Create(ProjectFile, "Duplicate Project"));
		PF_CHECK(Tests, !ProjectSerializer::Deserialize("{broken"));
		for (const std::string_view UnsupportedVersion : { "0", "3", "99" })
		{
			const std::string UnsupportedProject = "{\"format\":\"PulseForgeProject\",\"version\":" + std::string(UnsupportedVersion) + "}";
			const auto Result = ProjectSerializer::Deserialize(UnsupportedProject);
			PF_CHECK(Tests, !Result && Result.error().Code == ProjectErrorCode::UnsupportedVersion);
		}
		for (const std::string_view InvalidVersion : { "1.5", "\"1\"", "null" })
		{
			const std::string InvalidProject = "{\"format\":\"PulseForgeProject\",\"version\":" + std::string(InvalidVersion) + "}";
			const auto Result = ProjectSerializer::Deserialize(InvalidProject);
			PF_CHECK(Tests, !Result && Result.error().Code == ProjectErrorCode::InvalidDocument);
		}
		const auto MissingProjectVersion = ProjectSerializer::Deserialize("{\"format\":\"PulseForgeProject\"}");
		PF_CHECK(Tests, !MissingProjectVersion && MissingProjectVersion.error().Code == ProjectErrorCode::InvalidDocument);
		const auto SerializedDescription = ProjectSerializer::Serialize(Created->GetDescription());
		PF_CHECK(Tests, SerializedDescription.has_value());
		if (SerializedDescription)
		{
			const auto ProjectV1 = ProjectSerializer::Deserialize(*SerializedDescription);
			PF_CHECK(Tests, ProjectV1 && ProjectV1->ID == Created->GetDescription().ID &&
								ProjectV1->Name == Created->GetDescription().Name && !ProjectV1->StartScene);
			auto ProjectWithUnknownField = nlohmann::json::parse(*SerializedDescription);
			ProjectWithUnknownField["futureProjectData"] = nlohmann::json::object({ { "keep", true } });
			PF_CHECK(Tests, !ProjectSerializer::Deserialize(ProjectWithUnknownField.dump()));
			std::string ExactBoundaryProject = *SerializedDescription;
			ExactBoundaryProject.resize(ProjectSerializer::MaximumDocumentBytes, ' ');
			PF_CHECK(Tests, ProjectSerializer::Deserialize(ExactBoundaryProject).has_value());
			ExactBoundaryProject.push_back(' ');
			const auto OversizedProject = ProjectSerializer::Deserialize(ExactBoundaryProject);
			PF_CHECK(Tests, !OversizedProject && OversizedProject.error().Code == ProjectErrorCode::DocumentTooLarge);
		}

		const std::filesystem::path OversizedProjectFile = Root / "Oversized.pfproj";
		std::ofstream(OversizedProjectFile, std::ios::binary | std::ios::trunc).close();
		std::filesystem::resize_file(OversizedProjectFile, ProjectSerializer::MaximumDocumentBytes + 1, FileError);
		PF_CHECK(Tests, !FileError);
		const auto OversizedProjectLoad = Project::Open(OversizedProjectFile);
		PF_CHECK(Tests, !OversizedProjectLoad && OversizedProjectLoad.error().Code == ProjectErrorCode::FileReadFailed);
		PF_CHECK(Tests, OversizedProjectLoad.error().Message.find("1 MiB") != std::string::npos);

		const std::filesystem::path ScenesDirectory = Root / "Assets" / "Scenes";
		std::filesystem::create_directories(ScenesDirectory, FileError);
		PF_CHECK(Tests, !FileError);
		const std::filesystem::path ScenePath = ScenesDirectory / "start.SCENE";
		{
			std::ofstream Output(ScenePath, std::ios::binary | std::ios::trunc);
			Output << "{}";
			PF_CHECK(Tests, static_cast<bool>(Output));
		}
		const auto SceneMetadata = AssetMetadataSerializer::CreateForNewAsset(ScenePath);
		PF_CHECK(Tests, SceneMetadata.has_value());
		if (!SceneMetadata) return;
		PF_CHECK(Tests, Created->GetAssetRegistry().Rebuild(Root).has_value());
		PF_CHECK(Tests, Created->SetStartScene(SceneMetadata->ID).has_value());
		PF_CHECK(Tests, Created->GetDescription().StartScene == SceneMetadata->ID);

		const std::filesystem::path WrongTypePath = Root / "Assets" / "not-a-scene.txt";
		{
			std::ofstream Output(WrongTypePath, std::ios::binary | std::ios::trunc);
			Output << "asset";
		}
		const auto WrongTypeMetadata = AssetMetadataSerializer::CreateForNewAsset(WrongTypePath);
		PF_CHECK(Tests, WrongTypeMetadata.has_value());
		PF_CHECK(Tests, Created->GetAssetRegistry().Rebuild(Root).has_value());
		if (WrongTypeMetadata)
		{
			const auto WrongType = Created->SetStartScene(WrongTypeMetadata->ID);
			PF_CHECK(Tests, !WrongType && WrongType.error().Code == ProjectErrorCode::StartSceneWrongType);
			PF_CHECK(Tests, Created->GetDescription().StartScene == SceneMetadata->ID);
		}

		Created = Project::Open(ProjectFile);
		PF_CHECK(Tests, Created && Created->GetDescription().StartScene == SceneMetadata->ID);
		if (!Created) return;
		std::filesystem::rename(Root, RelocatedRoot, FileError);
		PF_CHECK(Tests, !FileError);
		const auto RelocatedProject = Project::Open(RelocatedRoot / "Example.pfproj");
		PF_CHECK(Tests, RelocatedProject.has_value());
		PF_CHECK(Tests, RelocatedProject && RelocatedProject->GetAssetRegistry().Find(SceneMetadata->ID).has_value());
		PF_CHECK(Tests, RelocatedProject && RelocatedProject->GetRootPath() == RelocatedRoot);
	}
} // namespace

void RunEditorMaterialProjectTests(TestRunner& Tests)
{
	TestSavedMaterialGraphAdapterRoundTrip(Tests);
	TestMaterialAssets(Tests);
	TestMaterialDraftController(Tests);
	TestProjectFiles(Tests);
}
