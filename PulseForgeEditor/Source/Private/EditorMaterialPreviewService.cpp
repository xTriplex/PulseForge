#include "Editor/EditorMaterialPreviewService.h"
#include "Editor/EditorMaterialPreviewPublication.h"

#include "Assets/AssetTypes.h"
#include "Assets/MaterialAsset.h"
#include "Assets/CookedProductCodec.h"
#include "Assets/DerivedDataArtifactStore.h"
#include "Assets/MaterialGraphCompiler.h"
#include "Assets/Project.h"
#include "Editor/EditorTextureRegistry.h"
#include "Renderer/RenderDevice.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/MeshData.h"
#include "Renderer/Mesh.h"
#include "Renderer/SceneRenderer.h"
#include "Scene/Components/DirectionalLightComponent.h"
#include "Scene/Components/MeshRendererComponent.h"
#include "Scene/Components/TransformComponent.h"
#include "Scene/Scene.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/constants.hpp>
#include <limits>
#include <span>
#include <vector>

namespace PulseForgeEditor
{
	namespace
	{
		constexpr uint32_t PreviewWidth = 320;
		constexpr uint32_t PreviewHeight = 240;
		constexpr size_t MaximumPreviewSessions = 512;
		constexpr uint32_t SphereSegments = 32;
		constexpr uint32_t SphereRings = 20;

		struct PreviewVertex final
		{
			float Position[3];
			float Color[4];
			float UV[2];
			float Normal[3];
			float Tangent[4];
		};

		PulseForge::MeshCreateResult CreatePreviewSphere(PulseForge::RenderDevice& Runtime)
		{
			std::vector<PreviewVertex> Vertices;
			std::vector<uint32_t> Indices;
			Vertices.reserve((SphereSegments + 1) * (SphereRings + 1));
			Indices.reserve(SphereSegments * SphereRings * 6);
			for (uint32_t Ring = 0; Ring <= SphereRings; ++Ring)
			{
				const float V = static_cast<float>(Ring) / SphereRings;
				const float Latitude = glm::pi<float>() * V;
				for (uint32_t Segment = 0; Segment <= SphereSegments; ++Segment)
				{
					const float U = static_cast<float>(Segment) / SphereSegments;
					const float Longitude = glm::two_pi<float>() * U;
					const float X = std::sin(Latitude) * std::cos(Longitude);
					const float Y = std::cos(Latitude);
					const float Z = std::sin(Latitude) * std::sin(Longitude);
					Vertices.push_back({ { X, Y, Z }, { 1.0f, 1.0f, 1.0f, 1.0f }, { U, V }, { X, Y, Z },
						{ -std::sin(Longitude), 0.0f, std::cos(Longitude), 1.0f } });
				}
			}
			for (uint32_t Ring = 0; Ring < SphereRings; ++Ring)
				for (uint32_t Segment = 0; Segment < SphereSegments; ++Segment)
				{
					const uint32_t First = Ring * (SphereSegments + 1) + Segment;
					const uint32_t Next = First + SphereSegments + 1;
					Indices.insert(Indices.end(), { First, First + 1, Next, First + 1, Next + 1, Next });
				}

			PulseForge::MeshDesc Description;
			Description.VertexLayout.Stride = sizeof(PreviewVertex);
			Description.VertexLayout.Attributes = {
				{ PulseForge::VertexSemantic::Position, PulseForge::VertexFormat::Float3, offsetof(PreviewVertex, Position) },
				{ PulseForge::VertexSemantic::Color, PulseForge::VertexFormat::Float4, offsetof(PreviewVertex, Color) },
				{ PulseForge::VertexSemantic::TexCoord, PulseForge::VertexFormat::Float2, offsetof(PreviewVertex, UV) },
				{ PulseForge::VertexSemantic::Normal, PulseForge::VertexFormat::Float3, offsetof(PreviewVertex, Normal) },
				{ PulseForge::VertexSemantic::Tangent, PulseForge::VertexFormat::Float4, offsetof(PreviewVertex, Tangent) } };
			Description.VertexData = std::as_bytes(std::span(Vertices));
			Description.Indices = Indices;
			Description.DebugName = "PulseForge editor fixed-PBR material preview sphere";
			return Runtime.CreateMesh(Description);
		}

	}

	struct EditorMaterialPreviewService::Entry final
	{
		PulseForge::UUID Project;
		PulseForge::UUID Material;
		PulseForge::RenderDevice* Runtime = nullptr;
		EditorTextureRegistry* Textures = nullptr;
		std::unique_ptr<PulseForge::Scene> Scene;
		PulseForge::MeshHandle PreviewMesh;
		std::unique_ptr<PulseForge::SceneRenderer> Renderer;
		PulseForge::AssetID PreviewMeshIdentity;
		std::array<PulseForge::RenderTargetHandle, 2> Targets;
		std::array<uint64_t, 2> TextureIDs{};
		uint64_t DraftFingerprint = 0;
		uint64_t RequestedFingerprint = 0;
		uint64_t AssetRevision = 1;
		uint64_t RequestedDraftContentRevision = 0;
		uint64_t PreparedFingerprint = 0;
		uint64_t PreparedAssetRevision = 0;
		uint64_t PreparedDraftContentRevision = 0;
		EditorMaterialPreviewPublication Publication;
		EditorMaterialPreviewCompileState GraphCompileState;
		PulseForge::AssetPreparationService::Subscription GraphCompileSubscription;
		PulseForge::AssetPreparationAdmissionBackoff CompileAdmissionBackoff;
		uint64_t LastTouchedFrame = 0;
		bool Prepared = false;
		bool RetryRequested = false;
		std::string Error;
		uint64_t GraphCompileFingerprint = 0;
		std::optional<PulseForge::MaterialGraphCompileIdentity> GraphCompileIdentity;
		uint64_t GraphCompileIdentityDraftContentRevision = 0;
		uint64_t GraphCompileToolchainGeneration = 0;
		std::string GraphCompileIdentityError;
		std::shared_ptr<const PulseForge::MaterialGraphCompiledCode> GraphCompiledCode;
		uint64_t ValidationCompileAdmissionAttempts = 0;
		uint64_t ValidationAcceptedCompileRequests = 0;
		uint64_t ValidationTemporaryAdmissionDeferrals = 0;

		~Entry()
		{
			if (Textures)
				for (const uint64_t TextureID : TextureIDs)
					if (TextureID != 0) Textures->UnregisterTexture(TextureID);
		}
	};

	PulseForge::AssetPreparationRequestIdentity MakeEditorMaterialPreviewCompileRequestIdentity(
		const PulseForge::UUID& Project, uint64_t ProjectAssetGeneration, std::string_view RecipeFingerprint)
	{
		return { Project.ToString() + ":" + std::to_string(ProjectAssetGeneration), std::string(RecipeFingerprint) };
	}

	void PollEditorMaterialPreviewCompile(PulseForge::AssetPreparationService::Subscription& Subscription,
		EditorMaterialPreviewCompileState& State, uint64_t Fingerprint, std::string_view Recipe,
		PulseForge::MaterialGraphCompiledCodeCache& Cache,
		std::shared_ptr<const PulseForge::MaterialGraphCompiledCode>& Code, std::string& Error)
	{
		using namespace PulseForge;
		if (!Subscription || !State.IsPending(Fingerprint)) return;
		const AssetPreparationSnapshot Completion = Subscription.Poll();
		if (Completion.Status == AssetPreparationStatus::CpuReady)
		{
			Code.reset();
			using CodePayload = AssetPreparationValue<std::shared_ptr<const MaterialGraphCompiledCode>>;
			const auto Payload = std::dynamic_pointer_cast<const CodePayload>(Completion.CpuPayload);
			if (!Payload || !Payload->Get() || Payload->Get()->RecipeFingerprint != Recipe)
				Error = "Material graph preparation returned no code for the requested recipe.";
			else if (auto Adopted = Cache.Adopt(Payload->Get()); Adopted)
				Code = std::move(*Adopted);
			else
				Error = "Could not retain compiled material preview code: " + Adopted.error();
			(void)State.Complete(Fingerprint, static_cast<bool>(Code));
			Subscription.Cancel();
		}
		else if (Completion.Status == AssetPreparationStatus::Failed || Completion.Status == AssetPreparationStatus::Cancelled)
		{
			if (State.Complete(Fingerprint, false))
				Error = Completion.Error ? Completion.Error->Message : "Material graph preparation was cancelled.";
			Subscription.Cancel();
		}
	}

	EditorMaterialPreviewService::EditorMaterialPreviewService()
		: m_ToolchainPreparation(PulseForge::AssetPreparationServiceLimits{ .MaximumWorkers = 1 }),
		  m_ToolchainIdentity(m_ToolchainPreparation)
	{
	}
	EditorMaterialPreviewService::~EditorMaterialPreviewService()
	{
		Clear();
	}

	void EditorMaterialPreviewService::BeginFrame()
	{
		++m_Frame;
		// Hidden tabs do not run Prepare. Drain their terminal jobs without publishing a frame.
		for (auto& [Session, Preview] : m_Entries)
		{
			(void)Session;
			if (Preview->GraphCompileIdentity)
				PollEditorMaterialPreviewCompile(Preview->GraphCompileSubscription, Preview->GraphCompileState,
					Preview->GraphCompileFingerprint, Preview->GraphCompileIdentity->RecipeFingerprint,
					m_GraphCodeCache, Preview->GraphCompiledCode, Preview->Error);
		}
	}

	void EditorMaterialPreviewService::Clear() noexcept
	{
		m_Entries.clear();
		m_GraphCodeCache.Clear();
		m_GraphArtifacts.reset();
		m_ProjectID = {};
	}

	void EditorMaterialPreviewService::RefreshCompilerToolchain() noexcept
	{
		m_ToolchainIdentity.Refresh();
		for (auto& [Generation, Preview] : m_Entries)
		{
			(void)Generation;
			Preview->GraphCompileSubscription.Cancel();
			Preview->GraphCompiledCode.reset();
			Preview->GraphCompileFingerprint = 0;
			Preview->GraphCompileState.Reset();
			Preview->GraphCompileIdentity.reset();
			Preview->GraphCompileIdentityDraftContentRevision = 0;
			Preview->GraphCompileToolchainGeneration = 0;
			Preview->GraphCompileIdentityError.clear();
			Preview->Prepared = false;
		}
	}

	void EditorMaterialPreviewService::RefreshProjectAssets() noexcept
	{
		if (m_AssetRevision != (std::numeric_limits<uint64_t>::max)()) ++m_AssetRevision;
		for (auto& [Generation, Preview] : m_Entries)
		{
			(void)Generation;
			if (Preview->Renderer) Preview->Renderer->RefreshProjectAssets();
			Preview->GraphCompileSubscription.Cancel();
			Preview->GraphCompiledCode.reset();
			Preview->GraphCompileFingerprint = 0;
			Preview->GraphCompileState.Reset();
			Preview->GraphCompileIdentity.reset();
			Preview->GraphCompileIdentityDraftContentRevision = 0;
			Preview->GraphCompileToolchainGeneration = 0;
			Preview->GraphCompileIdentityError.clear();
			Preview->AssetRevision = m_AssetRevision;
			Preview->Prepared = false;
			Preview->Publication.Invalidate(Preview->AssetRevision);
			Preview->Error = "Material preview assets were refreshed; preparing a replacement while retaining the last complete preview.";
		}
	}

	void EditorMaterialPreviewService::RetainSessions(std::span<const uint64_t> SessionGenerations) noexcept
	{
		std::erase_if(m_Entries, [SessionGenerations](const auto& Entry)
		{
			return std::find(SessionGenerations.begin(), SessionGenerations.end(), Entry.first) == SessionGenerations.end();
		});
	}

	EditorMaterialPreviewService::Entry* EditorMaterialPreviewService::FindOrCreate(
		PulseForge::RenderDevice& Runtime, EditorTextureRegistry& Textures, PulseForge::Project& Project,
		const PulseForge::UUID& Material, uint64_t SessionGeneration, const std::filesystem::path& CompiledShaderDirectory)
	{
		if (m_ProjectID != Project.GetDescription().ID)
		{
			Clear();
			m_ProjectID = Project.GetDescription().ID;
		}
		if (auto Existing = m_Entries.find(SessionGeneration); Existing != m_Entries.end())
		{
			if (Existing->second->Project == m_ProjectID && Existing->second->Material == Material)
				return Existing->second.get();
			m_Entries.erase(Existing);
		}
		if (m_Entries.size() >= MaximumPreviewSessions)
		{
			return nullptr;
		}

		auto New = std::make_unique<Entry>();
		New->Project = m_ProjectID;
		New->Material = Material;
		New->Runtime = &Runtime;
		New->Textures = &Textures;
		New->AssetRevision = m_AssetRevision;
		if (!m_GraphArtifacts)
			m_GraphArtifacts = std::make_shared<PulseForge::DerivedDataArtifactStore>(
				PulseForge::DerivedDataArtifactStoreOptions{ Project.GetRootPath() / ".pulseforge" / "DerivedData" });
		auto Renderer = PulseForge::SceneRenderer::Create(Runtime, Project, CompiledShaderDirectory);
		if (!Renderer)
		{
			New->Error = "Could not create the material preview renderer: " + Renderer.error().Message;
			return m_Entries.emplace(SessionGeneration, std::move(New)).first->second.get();
		}
		New->Renderer = std::move(*Renderer);
		auto Scene = std::make_unique<PulseForge::Scene>();
		auto CreatedPreviewMesh = CreatePreviewSphere(Runtime);
		if (!CreatedPreviewMesh)
			New->Error = "Could not create the built-in material preview sphere: " + CreatedPreviewMesh.error().Message;
		else
		{
			New->PreviewMesh = std::move(*CreatedPreviewMesh);
			New->PreviewMeshIdentity = PulseForge::UUID::Generate().value_or(PulseForge::UUID{});
			auto MeshEntity = Scene->CreateEntity("Material preview mesh");
			auto LightEntity = Scene->CreateEntity("Material preview light");
			if (!MeshEntity || !LightEntity)
				New->Error = "Could not create the isolated material preview scene.";
			else
			{
				const auto MeshSet = MeshEntity->SetMeshRenderer({ New->PreviewMeshIdentity, Material });
				PulseForge::DirectionalLightComponent Light;
				Light.Intensity = 3.0f;
				Light.CastShadows = false;
				const auto LightSet = LightEntity->SetDirectionalLight(Light);
				PulseForge::TransformComponent LightTransform;
				LightTransform.Rotation = glm::quat(glm::vec3(glm::radians(-35.0f), glm::radians(25.0f), 0.0f));
				const auto TransformSet = LightEntity->SetTransform(LightTransform);
				if (!MeshSet || !LightSet || !TransformSet)
					New->Error = "Could not configure the isolated material preview scene.";
				else
				{
					New->Scene = std::move(Scene);
					New->Renderer->SetTransientPreviewMesh(New->PreviewMeshIdentity, New->PreviewMesh.get());
				}
			}
		}

		for (size_t Index = 0; Index < New->Targets.size(); ++Index)
		{
			PulseForge::RenderTargetDesc TargetDescription;
			TargetDescription.Width = PreviewWidth;
			TargetDescription.Height = PreviewHeight;
			TargetDescription.ColorFormat = PulseForge::ColorTargetFormat::RGBA8_Srgb;
			TargetDescription.DebugName = "PulseForge material draft preview candidate";
			if (auto Target = Runtime.CreateRenderTarget(TargetDescription); Target)
			{
				if (const PulseForge::Texture* Color = (*Target)->GetColorTexture())
				{
					if (auto TextureID = Textures.RegisterTexture(*Color); TextureID)
					{
						New->TextureIDs[Index] = *TextureID;
						New->Targets[Index] = std::move(*Target);
					}
					else New->Error = "Could not register the material preview image: " + TextureID.error();
				}
				else New->Error = "The material preview target has no color texture.";
			}
			else New->Error = "Could not create the material preview target: " + Target.error().Message;
		}

		Entry* Result = New.get();
		m_Entries.emplace(SessionGeneration, std::move(New));
		return Result;
	}

	void EditorMaterialPreviewService::Prepare(PulseForge::RenderDevice& Runtime, EditorTextureRegistry& Textures,
		PulseForge::Project& Project, const PulseForge::UUID& Material, uint64_t SessionGeneration, uint64_t DraftRevision,
		uint64_t DraftContentRevision,
		const PulseForge::MaterialAssetDesc& Draft, const std::filesystem::path& CompiledShaderDirectory)
	{
		if (const auto Existing = m_Entries.find(SessionGeneration); Existing != m_Entries.end() &&
			Existing->second->RetryRequested && !Existing->second->Publication.HasPublishedFrame())
			m_Entries.erase(Existing);
		Entry* const Preview = FindOrCreate(Runtime, Textures, Project, Material, SessionGeneration, CompiledShaderDirectory);
		if (!Preview) return;
		Preview->LastTouchedFrame = m_Frame;
		Preview->Prepared = false;
		Preview->RequestedDraftContentRevision = DraftContentRevision;
		if (!Preview->Renderer || !Preview->Scene || !Preview->Targets[0] || !Preview->Targets[1]) return;

		auto Serialized = PulseForge::MaterialAssetSerializer::Serialize(Draft);
		if (!Serialized)
		{
			Preview->GraphCompileSubscription.Cancel();
			Preview->GraphCompiledCode.reset();
			Preview->GraphCompileFingerprint = 0;
			Preview->GraphCompileState.Reset();
			Preview->Error = "Draft preview is invalid: " + Serialized.error().Message;
			return;
		}
		const uint64_t Fingerprint = ComputeEditorMaterialPreviewFingerprint(*Serialized);
		const bool DraftChanged = Fingerprint != Preview->RequestedFingerprint;
		uint64_t CompileFingerprint = Preview->GraphCompileFingerprint;
		std::shared_ptr<const PulseForge::MaterialGraphCompilerToolchainIdentity> ActiveToolchainIdentity;
		if (DraftChanged)
		{
			Preview->GraphCompileIdentity.reset();
			Preview->GraphCompileIdentityDraftContentRevision = 0;
			Preview->GraphCompileToolchainGeneration = 0;
			Preview->GraphCompileIdentityError.clear();
		}
		if (Draft.Graph)
		{
			const PulseForge::MaterialGraphToolchainIdentitySnapshot Toolchain = m_ToolchainIdentity.Request();
			if (Toolchain.Status == PulseForge::MaterialGraphToolchainIdentityStatus::Pending)
			{
				Preview->Prepared = false;
				Preview->Error = "Preparing the host shader compiler identity; the last complete preview is retained.";
				return;
			}
			if (Toolchain.Status == PulseForge::MaterialGraphToolchainIdentityStatus::Failed)
			{
				Preview->Prepared = false;
				Preview->Error = "Could not identify the configured material compiler: " + Toolchain.Error;
				return;
			}
			ActiveToolchainIdentity = Toolchain.Identity;
			const bool NeedsDescription = DraftChanged || Preview->GraphCompileIdentityDraftContentRevision != DraftContentRevision ||
				Preview->GraphCompileToolchainGeneration != Toolchain.Generation ||
				(!Preview->GraphCompileIdentity && Preview->GraphCompileIdentityError.empty());
			if (DraftChanged || Preview->GraphCompileIdentityDraftContentRevision != DraftContentRevision ||
				Preview->GraphCompileToolchainGeneration != Toolchain.Generation)
			{
				Preview->GraphCompileIdentity.reset();
				Preview->GraphCompileIdentityError.clear();
			}
			if (NeedsDescription)
			{
				auto Identity = PulseForge::MaterialGraphCompiler::Describe(*Draft.Graph, Toolchain.Identity->Fingerprint);
				Preview->GraphCompileIdentityDraftContentRevision = DraftContentRevision;
				Preview->GraphCompileToolchainGeneration = Toolchain.Generation;
				if (Identity) Preview->GraphCompileIdentity = std::move(*Identity);
				else Preview->GraphCompileIdentityError = Identity.error().Message;
			}
			if (!Preview->GraphCompileIdentity)
			{
				Preview->GraphCompileSubscription.Cancel();
				Preview->GraphCompiledCode.reset();
				Preview->GraphCompileFingerprint = 0;
				Preview->GraphCompileState.Reset();
				Preview->RequestedFingerprint = Fingerprint;
				Preview->Prepared = false;
				Preview->Error = "Material graph identity failed: " + Preview->GraphCompileIdentityError;
				return;
			}
			CompileFingerprint = ComputeEditorMaterialPreviewFingerprint(Preview->GraphCompileIdentity->RecipeFingerprint);
		}
		else if (DraftChanged)
		{
			Preview->GraphCompileIdentity.reset();
			CompileFingerprint = Fingerprint;
		}
		Preview->RequestedFingerprint = Fingerprint;
		if (Draft.Graph && Preview->GraphCompileFingerprint != CompileFingerprint)
		{
			Preview->GraphCompileSubscription.Cancel();
			Preview->GraphCompiledCode.reset();
			Preview->GraphCompileFingerprint = 0;
			Preview->GraphCompileState.Reset();
			Preview->CompileAdmissionBackoff.Reset();
		}
		else if (Preview->GraphCompileIdentity)
			PollEditorMaterialPreviewCompile(Preview->GraphCompileSubscription, Preview->GraphCompileState,
				CompileFingerprint, Preview->GraphCompileIdentity->RecipeFingerprint, m_GraphCodeCache,
				Preview->GraphCompiledCode, Preview->Error);
		if (Preview->Publication.IsCurrent(Fingerprint, Preview->AssetRevision))
		{
			Preview->Prepared = false;
			Preview->Error.clear();
			return;
		}
		if (Draft.Graph)
		{
			auto QueueCompile = [&]
			{
				Preview->Error = "Compiling the current material graph; the last complete preview is retained.";
				auto Graph = *Draft.Graph;
				const auto CapturedToolchainIdentity = ActiveToolchainIdentity;
				auto ArtifactStore = m_GraphArtifacts;
				const std::string RequestRecipe = Preview->GraphCompileIdentity->RecipeFingerprint;
				PulseForge::AssetPreparationRequestIdentity RequestIdentity =
					MakeEditorMaterialPreviewCompileRequestIdentity(Preview->Project, m_AssetRevision, RequestRecipe);
				++Preview->ValidationCompileAdmissionAttempts;
				auto Requested = m_ToolchainPreparation.Request(std::move(RequestIdentity),
					PulseForge::AssetPreparationPriority::Interactive, 96ull * 1024ull * 1024ull,
					[Graph = std::move(Graph), CompileFingerprint, CapturedToolchainIdentity, ArtifactStore]
					(std::stop_token Stop) -> std::expected<PulseForge::AssetPreparationService::CpuPayload,
						PulseForge::AssetPreparationError>
				{
					try
					{
						PulseForge::MaterialGraphCompileRequest Request;
						Request.Source = Graph;
						Request.CompilerExecutable = CapturedToolchainIdentity->Configuration.CompilerExecutable;
						Request.ToolchainFingerprint = CapturedToolchainIdentity->Fingerprint;
						Request.Timeout = std::chrono::minutes(2);
						Request.MaximumOutputBytes = 64 * 1024 * 1024;
						Request.Generation = CompileFingerprint;
						Request.CancellationToken = Stop;
						Request.ArtifactStore = ArtifactStore.get();
						auto Result = PulseForge::MaterialGraphCompiler::Compile(Request);
						if (!Result)
						{
							std::string Message = Result.error().Message;
							if (!Result.error().Diagnostics.empty())
								Message += " (" + Result.error().Diagnostics.front().Message + ")";
							return std::unexpected(PulseForge::AssetPreparationError{
								PulseForge::AssetPreparationErrorCode::ProcessingFailed, std::move(Message) });
						}
						if (!Result->Code)
							return std::unexpected(PulseForge::AssetPreparationError{
								PulseForge::AssetPreparationErrorCode::ProcessingFailed,
								"Material graph compiler returned no immutable code payload." });
						const size_t RetainedBytes = Result->Code->GetRetainedCapacityBytes();
						return PulseForge::MakeAssetPreparationValue(std::move(Result->Code), RetainedBytes);
					}
					catch (const std::exception& Exception)
					{
						return std::unexpected(PulseForge::AssetPreparationError{
							PulseForge::AssetPreparationErrorCode::ProcessingFailed, Exception.what() });
					}
				});
				if (Requested)
				{
					++Preview->ValidationAcceptedCompileRequests;
					Preview->GraphCompileSubscription = std::move(*Requested);
					Preview->CompileAdmissionBackoff.Reset();
				}
				else if (PulseForge::IsAssetPreparationAdmissionTemporarilyUnavailable(Requested.error().Code))
				{
					++Preview->ValidationTemporaryAdmissionDeferrals;
					Preview->CompileAdmissionBackoff.Defer(m_Frame);
					Preview->Error = "Material compiler capacity is busy; the request will retry while the last complete preview remains available.";
				}
				else
				{
					(void)Preview->GraphCompileState.Complete(CompileFingerprint, false);
					Preview->Error = "Could not queue material graph compilation: " + Requested.error().Message;
				}
			};
			if (CompileFingerprint != Preview->GraphCompileFingerprint)
			{
				Preview->GraphCompileFingerprint = CompileFingerprint;
				Preview->CompileAdmissionBackoff.Reset();
				(void)Preview->GraphCompileState.Request(CompileFingerprint);
				Preview->GraphCompiledCode = m_GraphCodeCache.Find(Preview->GraphCompileIdentity->RecipeFingerprint);
				if (Preview->GraphCompiledCode)
					(void)Preview->GraphCompileState.Complete(CompileFingerprint, true);
			}
			if (!Preview->GraphCompiledCode && Preview->GraphCompileState.IsPending(CompileFingerprint))
			{
				if (Preview->GraphCompileSubscription)
					Preview->Error = "Compiling the current material graph; the last complete preview is retained.";
				else if (Preview->CompileAdmissionBackoff.ShouldAttempt(m_Frame))
					QueueCompile();
				else
					Preview->Error = "Material compiler capacity is busy; the request will retry while the last complete preview remains available.";
				if (Preview->CompileAdmissionBackoff.IsDeferred()) return;
			}
			if (Preview->GraphCompileState.IsPending(CompileFingerprint) || Preview->GraphCompileState.HasFailed(CompileFingerprint) ||
				!Preview->GraphCompileState.IsCurrent(CompileFingerprint) || !Preview->GraphCompiledCode) return;
			if (Preview->DraftFingerprint != Fingerprint)
			{
				std::vector<PulseForge::CookedGraphMaterialProduct::Parameter> Parameters;
				for (const auto& Parameter : Preview->GraphCompileIdentity->Parameters)
					Parameters.push_back({ Parameter.ID, Parameter.Name, Parameter.DefaultValue });
				const uint64_t Revision = (DraftRevision ^ Fingerprint) ? (DraftRevision ^ Fingerprint) : 1;
				if (auto Updated = Preview->Renderer->SetTransientGraphMaterialOverride(
						Material, Draft, Preview->GraphCompiledCode, std::move(Parameters), Revision); !Updated)
				{
					Preview->Error = Updated.error().Message;
					return;
				}
				Preview->DraftFingerprint = Fingerprint;
			}
		}
		else if (Preview->GraphCompileFingerprint != 0 || Preview->GraphCompileSubscription)
		{
			Preview->GraphCompileSubscription.Cancel();
			Preview->GraphCompileFingerprint = 0;
			Preview->GraphCompileState.Reset();
			Preview->GraphCompiledCode.reset();
			Preview->Renderer->ClearTransientGraphMaterialOverride();
		}
		if (Fingerprint != Preview->DraftFingerprint)
		{
			if (auto Updated = Preview->Renderer->SetTransientMaterialOverride(Material, Draft,
				(DraftRevision ^ Fingerprint) ? (DraftRevision ^ Fingerprint) : 1); !Updated)
			{
				Preview->Error = Updated.error().Message;
				return;
			}
			Preview->DraftFingerprint = Fingerprint;
		}

		const glm::vec3 CameraPosition(3.0f, 2.25f, 4.25f);
		const glm::mat4 View = glm::lookAt(CameraPosition, glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
		const glm::mat4 Projection = glm::perspective(glm::radians(42.0f),
			static_cast<float>(PreviewWidth) / static_cast<float>(PreviewHeight), 0.1f, 100.0f);
		auto Prepared = Preview->Renderer->PrepareScene(*Preview->Scene, View, Projection, CameraPosition, 0.1f, 100.0f);
		if (!Prepared)
		{
			Preview->Error = Prepared.error().Message;
			return;
		}
		if (Preview->Renderer->IsAssetPreparationPending())
		{
			Preview->Error = "Preview resources are still preparing; the last complete preview is retained.";
			return;
		}
		if (Preview->Renderer->GetPreparedMeshCount() != 1)
		{
			Preview->Error = "The preview scene did not prepare its required material geometry.";
			return;
		}
		Preview->Prepared = true;
		Preview->PreparedFingerprint = Fingerprint;
		Preview->PreparedAssetRevision = Preview->AssetRevision;
		Preview->PreparedDraftContentRevision = DraftContentRevision;
		Preview->Error = "A complete material preview candidate is ready.";
	}

	bool EditorMaterialPreviewService::RequestRetry(uint64_t SessionGeneration, uint64_t CurrentDraftContentRevision) noexcept
	{
		const auto Found = m_Entries.find(SessionGeneration);
		if (Found == m_Entries.end()) return false;
		if (m_ToolchainIdentity.Request().Status == PulseForge::MaterialGraphToolchainIdentityStatus::Failed)
			RefreshCompilerToolchain();
		Entry& Preview = *Found->second;
		if (Preview.RequestedFingerprint != 0 && Preview.RequestedDraftContentRevision == CurrentDraftContentRevision &&
			Preview.Publication.IsCurrent(Preview.RequestedFingerprint, Preview.AssetRevision)) return false;
		if (!Preview.Publication.HasPublishedFrame())
		{
			Preview.RetryRequested = true;
			return true;
		}
		if (!Preview.Renderer) return false;
		Preview.Renderer->RefreshProjectAssets();
		Preview.GraphCompileSubscription.Cancel();
		Preview.GraphCompiledCode.reset();
		Preview.GraphCompileFingerprint = 0;
		Preview.GraphCompileState.Reset();
		if (m_AssetRevision != (std::numeric_limits<uint64_t>::max)()) ++m_AssetRevision;
		Preview.AssetRevision = m_AssetRevision;
		Preview.Publication.Invalidate(Preview.AssetRevision);
		Preview.Prepared = false;
		Preview.Error = "Retrying material preview preparation; the last complete preview remains available.";
		return true;
	}

	bool EditorMaterialPreviewService::Draw(
		uint64_t SessionGeneration, uint64_t CurrentDraftContentRevision, float Width, float Height)
	{
		const auto Found = m_Entries.find(SessionGeneration);
		if (Found == m_Entries.end()) return false;
		Entry& Preview = *Found->second;
		Preview.LastTouchedFrame = m_Frame;
		if (Preview.Prepared && Preview.Renderer &&
			Preview.PreparedDraftContentRevision == CurrentDraftContentRevision &&
			Preview.PreparedAssetRevision == Preview.AssetRevision)
		{
			const size_t Candidate = Preview.Publication.GetCandidateSlot();
			auto Rendered = Preview.Renderer->RenderPreparedSceneToOutput(*Preview.Targets[Candidate]);
			const size_t GeometryDrawCount = Rendered ? Rendered->GeometryDrawCount : 0;
			if (Preview.Publication.PublishCandidate(Preview.PreparedFingerprint,
				Preview.PreparedAssetRevision, Preview.AssetRevision,
				Preview.PreparedDraftContentRevision, CurrentDraftContentRevision,
				true, Rendered.has_value(), GeometryDrawCount))
			{
				Preview.Error.clear();
			}
			else Preview.Error = Rendered
				? "The candidate rendered without the required material geometry; the last complete preview is retained."
				: Rendered.error().Message;
			Preview.Prepared = false;
		}
		else if (Preview.Prepared)
		{
			Preview.Prepared = false;
			Preview.Error = Preview.PreparedAssetRevision != Preview.AssetRevision
				? "Preview assets changed after preparation; retaining the last complete preview."
				: "The material draft changed after preview preparation; retaining the last complete preview.";
		}
		if (Preview.Publication.HasPublishedFrame() && Preview.TextureIDs[Preview.Publication.GetDisplayedSlot()] != 0)
		{
			const float DrawWidth = (std::max)(1.0f, Width);
			const float DrawHeight = (std::max)(1.0f, Height);
			ImGui::Image(ImTextureRef(static_cast<ImTextureID>(Preview.TextureIDs[Preview.Publication.GetDisplayedSlot()])), ImVec2(DrawWidth, DrawHeight));
			return true;
		}
		return false;
	}

	const std::string& EditorMaterialPreviewService::GetError(uint64_t SessionGeneration) const noexcept
	{
		static const std::string Empty;
		const auto Found = m_Entries.find(SessionGeneration);
		return Found == m_Entries.end() ? Empty : Found->second->Error;
	}

#if defined(PF_G11_GPU_VALIDATION_TESTS)
	std::expected<PulseForge::AssetPreparationService::Subscription, PulseForge::AssetPreparationError>
	EditorMaterialPreviewService::EnqueuePreparationForValidation(PulseForge::AssetPreparationService::Processor Processor)
	{
		if (!Processor)
			return std::unexpected(PulseForge::AssetPreparationError{
				PulseForge::AssetPreparationErrorCode::InvalidRequest, "Validation processor is empty" });
		const std::string Recipe = "preview-validation/" + std::to_string(++m_ValidationPreparationRequest);
		return m_ToolchainPreparation.Request({ "editor-material-preview-validation", Recipe },
			PulseForge::AssetPreparationPriority::Interactive, 1, std::move(Processor));
	}

	PulseForge::AssetPreparationServiceStats EditorMaterialPreviewService::GetPreparationStatsForValidation() const noexcept
	{
		return m_ToolchainPreparation.GetStats();
	}

	EditorMaterialPreviewService::ValidationStats EditorMaterialPreviewService::GetValidationStats(
		uint64_t SessionGeneration) const noexcept
	{
		const auto Found = m_Entries.find(SessionGeneration);
		if (Found == m_Entries.end()) return {};
		const Entry& Preview = *Found->second;
		return { Preview.ValidationCompileAdmissionAttempts, Preview.ValidationAcceptedCompileRequests,
			Preview.ValidationTemporaryAdmissionDeferrals, Preview.RequestedFingerprint,
			Preview.Publication.GetPublishedFingerprint(), Preview.Publication.HasPublishedFrame() };
	}

	const PulseForge::Texture* EditorMaterialPreviewService::GetPublishedTextureForValidation(
		uint64_t SessionGeneration) const noexcept
	{
		const auto Found = m_Entries.find(SessionGeneration);
		if (Found == m_Entries.end() || !Found->second->Publication.HasPublishedFrame()) return nullptr;
		const Entry& Preview = *Found->second;
		const size_t Slot = Preview.Publication.GetDisplayedSlot();
		return Slot < Preview.Targets.size() && Preview.Targets[Slot]
			? Preview.Targets[Slot]->GetColorTexture() : nullptr;
	}
#endif
}
