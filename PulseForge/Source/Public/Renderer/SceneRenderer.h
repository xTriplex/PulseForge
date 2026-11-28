#pragma once

#include "Assets/AssetPreparationService.h"
#include "Assets/CookedProductCodec.h"
#include "Core/Core.h"
#include "Renderer/Graphics.h"
#include "Renderer/AssetCache/AssetCacheInventoryStats.h"
#include "Renderer/SceneRendererResourceCacheStats.h"
#include "Renderer/Binding.h"
#include "Renderer/EnvironmentLightingTextures.h"
#include "Renderer/RenderDevice.h"
#include "Renderer/RenderTarget.h"
#include "Renderer/Mesh.h"
#include "Renderer/DepthCubemap.h"
#include "Renderer/DirectionalShadowMath.h"
#include "Renderer/SpotlightShadowMath.h"
#include "Renderer/PointLightShadowMath.h"
#include "UI/RuntimeUI.h"
#include "Renderer/ToneMapping.h"
#include "Renderer/LocalLighting.h"
#include "Scene/SceneRenderSnapshot.h"

#include <expected>
#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace PulseForge
{
	class RuntimeUIRenderPass;
	struct MaterialAssetDesc;
	class Project;
	class Scene;
	class SceneRendererPipelineCache;
	class SceneRendererMaterialBindingCache;
	class Mesh;
	class CookedContentProvider;
	struct GraphMaterialRuntime;
	struct GraphMaterialShaderRuntime;
	struct MaterialGraphCompiledCode;
	struct ImportedGltfSkeletalMesh;

	using PreparedMeshResourceMap = std::unordered_map<UUID, const Mesh*, UUIDHash>;
	using PreparedMaterialBindingMap = std::unordered_map<UUID, const BindingSet*, UUIDHash>;

	enum class SceneRendererErrorCode : uint8_t
	{
		ShaderLoadFailed,
		ResourceCreationFailed,
		SnapshotBuildFailed,
		AssetLoadFailed,
		AssetLoadPending,
		MissingMaterial,
		UnsupportedVertexLayout,
		DrawFailed
	};

	struct SceneRendererError
	{
		SceneRendererErrorCode Code;
		std::optional<UUID> Entity;
		std::optional<AssetID> Asset;
		std::string Message;
	};

	struct HdrSceneRenderResult
	{
		// Borrowed from SceneRenderer; valid until the next HDR render at a different extent or renderer destruction.
		const Texture* ColorTexture = nullptr;
		const Texture* DepthTexture = nullptr;
		uint32_t Width = 0;
		uint32_t Height = 0;
		size_t GeometryDrawCount = 0;
		size_t SpotlightShadowPassCount = 0;
		size_t SpotlightShadowCasterDrawCount = 0;
		bool EnvironmentBackgroundDrawn = false;
		uint64_t TargetGeneration = 0;
		uint64_t SpotlightShadowResourceGeneration = 0;
		size_t PointShadowPassCount = 0;
		size_t PointShadowCasterDrawCount = 0;
		uint64_t PointShadowResourceGeneration = 0;
		::PulseForge::PointShadowSlotOwners PointShadowSlotOwners{};
	};

	struct RuntimeUIOverlayFrameStats final
	{
		bool CanvasPresent = false;
		bool TransparentFallbackBound = true;
		uint32_t BoundTextureWidth = 0;
		uint32_t BoundTextureHeight = 0;
		uint64_t BoundTextureLogicalPayloadBytes = 0;
		uint32_t RetainedOverlayWidth = 0;
		uint32_t RetainedOverlayHeight = 0;
		uint64_t RetainedOverlayLogicalPayloadBytes = 0;
		uint64_t OverlayTargetCreationCount = 0;
		uint64_t OverlayClearCount = 0;
		uint64_t ToneMappingBindingCreationCount = 0;
		uint64_t RuntimeUITextureBindingCreationCount = 0;
	};

	struct SceneRenderOutputResult
	{
		size_t GeometryDrawCount = 0;
		uint64_t HdrTargetGeneration = 0;
		ColorTargetFormat DestinationFormat = ColorTargetFormat::Swapchain;
		bool ShaderSrgbEncoded = false;
		size_t SpotlightShadowPassCount = 0;
		size_t SpotlightShadowCasterDrawCount = 0;
		uint64_t SpotlightShadowResourceGeneration = 0;
		// Diagnostic ownership snapshot for the completed frame, ordered by physical shadow-map slot.
		::PulseForge::SpotlightShadowSlotOwners SpotlightShadowSlotOwners{};
		size_t PointShadowPassCount = 0;
		size_t PointShadowCasterDrawCount = 0;
		uint64_t PointShadowResourceGeneration = 0;
		::PulseForge::PointShadowSlotOwners PointShadowSlotOwners{};
		size_t RuntimeUIQuadCount = 0;
		size_t RuntimeUIBatchCount = 0;
		size_t RuntimeUITextureCount = 0;
		size_t RuntimeUIFontAtlasCount = 0;
		RuntimeUIOverlayFrameStats RuntimeUIOverlay{};
	};

	struct AmbientOcclusionSettings
	{
		bool Enabled = true;
		float Radius = 0.65f;
		float Bias = 0.025f;
		float Strength = 1.15f;
	};

	// Runtime renderer for opaque, masked, and sorted alpha-blended PBR materials. The device and unmoved Project must outlive it.
	// Call PrepareScene before the active frame and RenderPreparedScene only during a renderer frame.
	class PULSEFORGE_API SceneRenderer final
	{
	public:
		static constexpr size_t MaxLocalLights = MaxLocalLightCount;
		[[nodiscard]] static std::expected<std::unique_ptr<SceneRenderer>, SceneRendererError> Create(
			RenderDevice& Runtime, const Project& SourceProject, const std::filesystem::path& CompiledShaderDirectory);
		[[nodiscard]] static std::expected<std::unique_ptr<SceneRenderer>, SceneRendererError> Create(
			RenderDevice& Runtime, std::shared_ptr<const CookedContentProvider> Content,
			const std::filesystem::path& CompiledShaderDirectory);

		SceneRenderer(const SceneRenderer&) = delete;
		SceneRenderer& operator=(const SceneRenderer&) = delete;
		~SceneRenderer();

		[[nodiscard]] std::expected<void, SceneRendererError> PrepareScene(
			const Scene& Source,
			UUID CameraEntity,
			float AspectRatio);
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareScene(
			const Scene& Source,
			float AspectRatio);
		// Prepares scene geometry with a transient view and explicit world-space camera position.
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareScene(
			const Scene& Source,
			const glm::mat4& ViewProjection,
			const glm::vec3& CameraWorldPosition);
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareScene(
			const Scene& Source,
			const glm::mat4& View,
			const glm::mat4& Projection,
			const glm::vec3& CameraWorldPosition,
			float NearClipPlane,
			float FarClipPlane);
		// Excludes editor-hidden entities and their render contributions without changing authored/runtime scene state.
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareSceneFiltered(
			const Scene& Source,
			const glm::mat4& View,
			const glm::mat4& Projection,
			const glm::vec3& CameraWorldPosition,
			float NearClipPlane,
			float FarClipPlane,
			std::span<const UUID> ExcludedEntities);
#if defined(PF_G11_GPU_VALIDATION_TESTS)
		// Validation-only entry point for separating snapshot construction from renderer resource preparation timings.
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareSnapshotForValidation(
			std::expected<SceneRenderSnapshot, SceneRenderSnapshotError> Snapshot)
		{
			return PrepareSnapshot(std::move(Snapshot));
		}
#endif
		[[nodiscard]] std::expected<size_t, SceneRendererError> RenderPreparedScene();
		// Begins, clears, renders to, and ends Target during the active renderer frame.
		[[nodiscard]] std::expected<size_t, SceneRendererError> RenderPreparedScene(
			const RenderTarget& Target,
			const RenderTargetClearValue& ClearValue = {});
		// Renders the prepared scene into a persistent RGBA16F+D32 target during an active frame.
		// A scene snapshot must have been prepared beforehand. The returned color texture is borrowed and
		// returned color/depth textures remain valid until this renderer next renders at a different extent or is destroyed.
		[[nodiscard]] std::expected<HdrSceneRenderResult, SceneRendererError> RenderPreparedSceneToHdr(
			uint32_t Width,
			uint32_t Height);
		// Renders once to the persistent HDR target, then tone maps to the active swapchain.
		[[nodiscard]] std::expected<SceneRenderOutputResult, SceneRendererError> RenderPreparedSceneToOutput();
		// Renders once to HDR, then tone maps into the supplied SDR offscreen target.
		[[nodiscard]] std::expected<SceneRenderOutputResult, SceneRendererError> RenderPreparedSceneToOutput(const RenderTarget& Target);
		// Supplies an owned copy of the active screen-space UI frame for composition after tone mapping.
		// Supplies an owned frame snapshot. Canvas presence is separate from its prepared draw-list size.
		void SetRuntimeUIFrame(
			std::span<const RuntimeUIDrawCommand> Commands, const RuntimeUIViewport& Viewport, bool CanvasPresent = true);
		// Renderer-local draft input for isolated Editor previews. The caller validates the description before this call;
		// this never changes project or material asset data.
		[[nodiscard]] std::expected<void, SceneRendererError> SetTransientMaterialOverride(
			const AssetID& Material, const MaterialAssetDesc& Description, uint64_t Revision);
		[[nodiscard]] std::expected<void, SceneRendererError> SetTransientGraphMaterialOverride(
			const AssetID& Material, const MaterialAssetDesc& Description,
			const CookedGraphMaterialProduct& Product, uint64_t Revision);
		[[nodiscard]] std::expected<void, SceneRendererError> SetTransientGraphMaterialOverride(
			const AssetID& Material, const MaterialAssetDesc& Description,
			std::shared_ptr<const MaterialGraphCompiledCode> Code,
			std::vector<CookedGraphMaterialProduct::Parameter> Parameters, uint64_t Revision);
		void SetTransientPreviewMesh(const AssetID& Identity, const Mesh* Geometry) noexcept;
		void ClearTransientMaterialOverride() noexcept;
		void ClearTransientGraphMaterialOverride() noexcept;
		[[nodiscard]] bool SetToneMappingSettings(const ToneMappingSettings& Settings) noexcept;
		[[nodiscard]] const ToneMappingSettings& GetToneMappingSettings() const noexcept;
		[[nodiscard]] bool SetAmbientOcclusionSettings(const AmbientOcclusionSettings& Settings) noexcept;
		[[nodiscard]] const AmbientOcclusionSettings& GetAmbientOcclusionSettings() const noexcept;
		// Clears cached material descriptions and binding sets after an explicit material-asset save.
		void RefreshMaterialAssets() noexcept;
		void RefreshMaterialAsset(const AssetID& Material) noexcept;
		// Explicitly reacquires the host compiler identity after DXC or its companion files are repaired/replaced.
		void RefreshMaterialCompilerToolchain() noexcept;
		// Invalidates project asset data and dependent bindings at an update boundary before command recording.
		void RefreshProjectAssets() noexcept;
		[[nodiscard]] bool IsEnvironmentLightingPending() const noexcept { return m_EnvironmentLightingPending; }
		[[nodiscard]] bool IsAssetPreparationPending() const noexcept { return m_AssetPreparationPending; }
		[[nodiscard]] size_t GetPreparedMeshCount() const noexcept
		{
			return m_PreparedSnapshot ? m_PreparedSnapshot->Meshes.size() : 0;
		}
#if defined(PF_G11_GPU_VALIDATION_TESTS)
		// Holds a source Material compile worker so GPU validation can prove scene preparation stays responsive.
		void SetGraphMaterialCompileGateForValidation(std::function<void(std::stop_token)> Gate)
		{
			m_GraphMaterialCompileGateForValidation = std::move(Gate);
		}
		void SetGraphMaterialResolutionInterleaveForValidation(
			std::function<void(const AssetID&, UUID)> Interleave)
		{
			m_GraphMaterialResolutionInterleaveForValidation = std::move(Interleave);
		}
		[[nodiscard]] bool HasPreparedGraphMaterialResolutionForValidation(UUID Entity) const noexcept;
		[[nodiscard]] size_t GetPreparedGraphMaterialStrongOwnerCountForValidation(UUID Entity) const noexcept;
		[[nodiscard]] bool MarkGraphMaterialBindingsStaleForValidation(const AssetID& Material) noexcept;
		[[nodiscard]] std::optional<uint64_t> GetPreparedGraphMaterialPointShadowGenerationForValidation(UUID Entity) const noexcept;
		[[nodiscard]] uint64_t GetPointShadowResourceGenerationForValidation() const noexcept;
#if !defined(PF_COOKED_RUNTIME_ONLY)
		[[nodiscard]] bool WaitForGraphMaterialCompileReadyForValidation(
			const AssetID& Material, std::chrono::milliseconds Timeout);
#endif
		[[nodiscard]] std::optional<std::string> GetPreparedGraphMaterialRecipeForValidation(UUID Entity) const;
		[[nodiscard]] std::weak_ptr<const void> GetGraphMaterialRuntimeWeakForValidation(const AssetID& Material) const noexcept;
		void SetGraphMaterialCompilerExecutableForValidation(std::filesystem::path Executable)
		{
			m_GraphMaterialCompilerExecutableForValidation = std::move(Executable);
		}
		void SetGraphMaterialToolchainFingerprintGateForValidation(std::function<void(std::stop_token)> Gate);
		[[nodiscard]] std::optional<bool> GetPreparedCameraVisibilityForValidation(UUID Entity) const noexcept
		{
			if (!m_PreparedSnapshot) return std::nullopt;
			for (const SceneMeshInstance& Instance : m_PreparedSnapshot->Meshes)
				if (Instance.Entity == Entity) return Instance.CameraVisible;
			return std::nullopt;
		}
#endif
		[[nodiscard]] AssetPreparationServiceStats GetAssetPreparationStats() const noexcept;
		// Read-only point-in-time cache accounting. Call on the renderer owner thread.
#ifndef PF_COOKED_RUNTIME_ONLY
		[[nodiscard]] SceneRendererResourceCacheStats GetResourceCacheStats() const noexcept;
#endif
#if defined(PF_G11_GPU_VALIDATION_TESTS)
		[[nodiscard]] std::expected<AssetPreparationService::Subscription, AssetPreparationError>
			EnqueuePreparationForValidation(AssetPreparationService::Processor Processor);
		[[nodiscard]] std::expected<void, SceneRendererError> SeedSkeletalProductForValidation(
			const AssetID& SourceAsset,
			std::string_view ProductKey,
			std::shared_ptr<const ImportedGltfSkeletalMesh> Product);
#endif
		[[nodiscard]] bool HasPreparedEnvironmentLighting() const noexcept { return m_PreparedEnvironmentReady; }
#if defined(PF_DEBUG)
		[[nodiscard]] const Texture* GetHdrColorTextureForValidation() const noexcept;
		[[nodiscard]] const Texture* GetHdrDepthTextureForValidation() const noexcept;
#endif
		// Narrow diagnostic access used by the opt-in GPU validation harness to read actual cubemap face depth.
		[[nodiscard]] const Texture* GetPointShadowFaceTextureForValidation(size_t Slot, uint32_t Face) const noexcept;
		[[nodiscard]] const Texture* GetDirectionalShadowTextureForValidation(size_t Cascade) const noexcept;
		[[nodiscard]] const Texture* GetSpotlightShadowTextureForValidation(size_t Slot) const noexcept;
		[[nodiscard]] const Texture* GetAmbientOcclusionDepthTextureForValidation() const noexcept;
		[[nodiscard]] const Texture* GetAmbientOcclusionTextureForValidation() const noexcept;

	private:
		struct ProjectAssetCaches;
		class ToneMappingStage;
		class AmbientOcclusionPass;
		class HdrTargetCache;
		class ShadowTargetCache;
		class LocalLightingState;
		class ShadowPass;
		struct TransientMaterialOverride;
#if !defined(PF_COOKED_RUNTIME_ONLY)
		struct GraphMaterialCompileState;
#endif

		SceneRenderer(RenderDevice& Runtime, const Project& SourceProject);
		SceneRenderer(RenderDevice& Runtime, std::shared_ptr<const CookedContentProvider> Content);
		[[nodiscard]] std::expected<void, SceneRendererError> Initialize(
			const std::filesystem::path& CompiledShaderDirectory);
		[[nodiscard]] std::expected<void, SceneRendererError> RenderShadowCascades();
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareGraphMaterialBindings();
		[[nodiscard]] std::expected<void, SceneRendererError> ApplyPendingGraphMaterialParameters();
		[[nodiscard]] std::expected<void, SceneRendererError> RenderAmbientOcclusion(uint32_t Width, uint32_t Height);
		[[nodiscard]] std::expected<size_t, SceneRendererError> RenderPreparedSceneForFormat(
			ColorTargetFormat ColorFormat,
			uint32_t Width,
			uint32_t Height);
		[[nodiscard]] std::expected<const MaterialAssetDesc*, SceneRendererError> ResolveMaterialDescription(
			const SceneMeshInstance& Instance);
		[[nodiscard]] const BindingSet* FindPreparedMaterialBinding(UUID Entity) const noexcept;
		[[nodiscard]] std::expected<void, SceneRendererError> PrepareSnapshot(
			std::expected<SceneRenderSnapshot, SceneRenderSnapshotError> Snapshot);
		[[nodiscard]] std::expected<void, SceneRendererError> ApplyPendingSkeletalMeshUpdates();
		[[nodiscard]] std::expected<const Texture*, SceneRendererError> PrepareRuntimeUIOverlay(uint32_t Width, uint32_t Height);
		[[nodiscard]] RuntimeUIOverlayFrameStats GetRuntimeUIOverlayFrame(const Texture& BoundTexture) const noexcept;

		[[nodiscard]] std::expected<const BindingSet*, SceneRendererError> ResolveMaterialBinding(const SceneMeshInstance& Instance);

		struct alignas(16) ObjectConstants
		{
			glm::mat4 Model{ 1.0f };
			glm::mat4 ModelViewProjection{ 1.0f };
			glm::mat4 NormalTransform{ 1.0f };
		};
		static_assert(sizeof(ObjectConstants) == 192);

		struct alignas(16) FrameConstants
		{
			float CameraWorldPosition[4]{};
			float LightRayDirection[4]{ 0.0f, 0.0f, -1.0f, 0.0f };
			float LightColorIntensity[4]{};
			float EnvironmentInverseRotation[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			float EnvironmentParameters[4]{};
			glm::mat4 InverseViewProjection{ 1.0f };
			glm::mat4 View{ 1.0f };
			glm::mat4 Projection{ 1.0f };
			glm::vec4 OutputSize{ 1.0f };
			float CascadeSplitDepths[4]{};
			float ShadowParameters[4]{}; // enabled, receiver normal bias, PCF radius texels, max distance
			std::array<glm::mat4, 4> CascadeViewProjection{ glm::mat4(1.0f), glm::mat4(1.0f), glm::mat4(1.0f), glm::mat4(1.0f) };
			std::array<glm::mat4, MaxSpotlightShadowMapCount> SpotShadowViewProjection{};
			std::array<glm::vec4, MaxSpotlightShadowMapCount> SpotShadowParameters{}; // depth bias, normal bias, PCF radius, enabled
			std::array<glm::vec4, MaxPointLightShadowCount> PointShadowParameters{}; // radial bias, normal bias, PCF radius, enabled
		};
		static_assert(sizeof(FrameConstants) == 928);

		struct alignas(16) PointShadowObjectConstants
		{
			glm::mat4 ViewProjection{ 1.0f };
			glm::vec4 LightPositionRange{ 0.0f, 0.0f, 0.0f, 1.0f };
			glm::mat4 Model{ 1.0f };
		};
		static_assert(sizeof(PointShadowObjectConstants) == 144);

		RenderDevice& m_Runtime;
		const Project* m_Project = nullptr;
		std::unique_ptr<ProjectAssetCaches> m_ProjectAssetCaches;
		std::unique_ptr<SceneRendererPipelineCache> m_PipelineCache;
		std::unique_ptr<ToneMappingStage> m_ToneMappingStage;
		std::unique_ptr<HdrTargetCache> m_HdrTargetCache;
		std::unique_ptr<ShadowTargetCache> m_ShadowTargetCache;
		std::unique_ptr<LocalLightingState> m_LocalLightingState;
		SamplerHandle m_ShadowSampler;
		BindingLayoutHandle m_BindingLayout;
		BindingLayoutHandle m_ShadowBindingLayout;
		BindingLayoutHandle m_PointShadowBindingLayout;
		BindingLayoutHandle m_ShadowObjectBindingLayout;
		BindingLayoutHandle m_PointShadowObjectBindingLayout;
		BindingSetHandle m_ShadowObjectBindingSet;
		BindingSetHandle m_PointShadowObjectBindingSet;
		BufferHandle m_ObjectConstantsBuffer;
		BufferHandle m_ShadowObjectConstantsBuffer;
		BufferHandle m_PointShadowObjectConstantsBuffer;
		BufferHandle m_FrameConstantsBuffer;
		BufferHandle m_LocalLightingConstantsBuffer;
		BufferHandle m_BackgroundTriangleBuffer;
		TextureHandle m_FallbackPointShadowTexture;
		EnvironmentLightingTextures m_FallbackEnvironmentTextures;
		std::optional<SceneRenderSnapshot> m_PreparedSnapshot;
		// Strong per-entity and per-asset snapshot pins. They are released at the next preparation boundary or invalidation.
		PreparedMeshResourceMap m_PreparedMeshResources;
		struct PreparedSkeletalMeshResource;
		std::unordered_map<UUID, std::unique_ptr<PreparedSkeletalMeshResource>, UUIDHash> m_SkeletalMeshResources;
		std::unordered_map<std::string,
			std::pair<std::shared_ptr<const ImportedGltfSkeletalMesh>, size_t>> m_SkeletalProducts;
		size_t m_SkeletalProductBytes = 0;
		PreparedMaterialBindingMap m_PreparedMaterialBindings;
		std::unordered_map<UUID, std::shared_ptr<GraphMaterialRuntime>, UUIDHash> m_PreparedGraphMaterials;
		// Presence distinguishes a frozen fallback (null) from an unresolved material identity.
		std::unordered_map<AssetID, std::shared_ptr<GraphMaterialRuntime>, UUIDHash> m_PreparedGraphMaterialResolutions;
		std::unordered_map<AssetID, std::shared_ptr<GraphMaterialRuntime>, UUIDHash> m_GraphMaterialResources;
		BindingLayoutHandle m_GraphMaterialLayout;
		std::unordered_map<std::string, std::weak_ptr<GraphMaterialShaderRuntime>> m_GraphMaterialShaderResources;
#if !defined(PF_COOKED_RUNTIME_ONLY)
		std::unordered_map<AssetID, std::unique_ptr<GraphMaterialCompileState>, UUIDHash> m_GraphMaterialCompileStates;
#endif
		uint64_t m_GraphMaterialShaderCreations = 0;
		uint64_t m_GraphMaterialBindingLayoutCreations = 0;
		uint64_t m_GraphMaterialCompileRequests = 0;
		uint64_t m_GraphMaterialAdmissionAttempts = 0;
		uint64_t m_GraphMaterialAdmissionDeferrals = 0;
		uint64_t m_GraphMaterialCompileFailures = 0;
		uint64_t m_GraphMaterialParameterBufferCreations = 0;
		uint64_t m_GraphMaterialBindingSetCreations = 0;
		uint64_t m_GraphMaterialParameterUploads = 0;
		uint64_t m_PreparationFrame = 0;
		std::vector<const SceneMeshInstance*> m_TransparentDrawOrder;
		std::optional<DirectionalShadowCascadeSet> m_PreparedCascades;
		const EnvironmentLightingTextures* m_PreparedEnvironmentTextures = nullptr;
		const BindingSet* m_PreparedEnvironmentBinding = nullptr;
		uint64_t m_PreparedEnvironmentRevision = 0;
		std::unique_ptr<AmbientOcclusionPass> m_AmbientOcclusionPass;
		bool m_EnvironmentLightingPending = false;
		bool m_AssetPreparationPending = false;
		bool m_PreparedEnvironmentReady = false;
		bool m_LoggedFirstSnapshotPreparation = false;
		bool m_LoggedCookedGraphMaterialDraw = false;
#if defined(PF_G11_GPU_VALIDATION_TESTS)
		uint64_t m_ValidationPreparationRequest = 0;
		std::function<void(std::stop_token)> m_GraphMaterialCompileGateForValidation;
		std::function<void(const AssetID&, UUID)> m_GraphMaterialResolutionInterleaveForValidation;
		std::filesystem::path m_GraphMaterialCompilerExecutableForValidation;
#endif
		std::unique_ptr<SceneRendererMaterialBindingCache> m_MaterialBindingCache;
		std::unique_ptr<TransientMaterialOverride> m_TransientMaterialOverride;
		std::optional<AssetID> m_TransientPreviewMeshIdentity;
		const Mesh* m_TransientPreviewMesh = nullptr;
		std::unique_ptr<ShadowPass> m_ShadowPass;
		std::unique_ptr<RuntimeUIRenderPass> m_RuntimeUIRenderPass;
		TextureHandle m_TransparentRuntimeUITexture;
		RenderTargetHandle m_RuntimeUIOverlayTarget;
		uint32_t m_RuntimeUIOverlayWidth = 0;
		uint32_t m_RuntimeUIOverlayHeight = 0;
		uint64_t m_RuntimeUIOverlayTargetCreationCount = 0;
		uint64_t m_RuntimeUIOverlayClearCount = 0;
		std::vector<RuntimeUIDrawCommand> m_RuntimeUIDrawCommands;
		std::vector<const Texture*> m_PreparedRuntimeUITextures;
		RuntimeUIViewport m_RuntimeUIView{};
		bool m_RuntimeUICanvasPresent = false;
	};
}
