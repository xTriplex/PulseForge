#pragma once

#include "Assets/AssetPreparationService.h"
#include "Assets/MaterialAsset.h"
#include "Assets/MaterialGraphCompiler.h"
#include "Assets/MaterialGraphCompiledCodeCache.h"
#include "Scene/UUID.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace PulseForge
{
	class DerivedDataArtifactStore;
	class Project;
	class RenderDevice;
	class Texture;
}

namespace PulseForgeEditor
{
	class EditorTextureRegistry;
	class EditorMaterialPreviewCompileState;

	// Preview graph jobs share immutable compiler work within the active project asset generation.
	// The recipe is a semantic compiler identity; document-specific values remain in each preview entry.
	[[nodiscard]] PulseForge::AssetPreparationRequestIdentity MakeEditorMaterialPreviewCompileRequestIdentity(
		const PulseForge::UUID& Project, uint64_t ProjectAssetGeneration, std::string_view RecipeFingerprint);

	// Consume a terminal job on the editor thread. Its subscription charge ends at adoption;
	// successful code stays capacity-accounted by the cache for the lifetime of its leases.
	void PollEditorMaterialPreviewCompile(PulseForge::AssetPreparationService::Subscription& Subscription,
		EditorMaterialPreviewCompileState& State, uint64_t Fingerprint, std::string_view Recipe,
		PulseForge::MaterialGraphCompiledCodeCache& Cache,
		std::shared_ptr<const PulseForge::MaterialGraphCompiledCode>& Code, std::string& Error);

	class EditorMaterialPreviewService final
	{
	public:
		struct ValidationStats final
		{
			uint64_t CompileAdmissionAttempts = 0;
			uint64_t AcceptedCompileRequests = 0;
			uint64_t TemporaryAdmissionDeferrals = 0;
			uint64_t RequestedFingerprint = 0;
			uint64_t PublishedFingerprint = 0;
			bool HasPublishedFrame = false;
		};

		EditorMaterialPreviewService();
		EditorMaterialPreviewService(const EditorMaterialPreviewService&) = delete;
		EditorMaterialPreviewService& operator=(const EditorMaterialPreviewService&) = delete;
		~EditorMaterialPreviewService();

		void BeginFrame();
		void Clear() noexcept;
		void RefreshProjectAssets() noexcept;
		void RefreshCompilerToolchain() noexcept;
		void RetainSessions(std::span<const uint64_t> SessionGenerations) noexcept;
		void Prepare(PulseForge::RenderDevice& Runtime, EditorTextureRegistry& Textures, PulseForge::Project& Project,
			const PulseForge::UUID& Material, uint64_t SessionGeneration, uint64_t DraftRevision, uint64_t DraftContentRevision,
			const PulseForge::MaterialAssetDesc& Draft, const std::filesystem::path& CompiledShaderDirectory);
		[[nodiscard]] bool Draw(uint64_t SessionGeneration, uint64_t CurrentDraftContentRevision, float Width, float Height);
		[[nodiscard]] bool RequestRetry(uint64_t SessionGeneration, uint64_t CurrentDraftContentRevision) noexcept;
		[[nodiscard]] const std::string& GetError(uint64_t SessionGeneration) const noexcept;
#if defined(PF_G11_GPU_VALIDATION_TESTS)
		[[nodiscard]] std::expected<PulseForge::AssetPreparationService::Subscription,
			PulseForge::AssetPreparationError> EnqueuePreparationForValidation(PulseForge::AssetPreparationService::Processor Processor);
		[[nodiscard]] PulseForge::AssetPreparationServiceStats GetPreparationStatsForValidation() const noexcept;
		[[nodiscard]] ValidationStats GetValidationStats(uint64_t SessionGeneration) const noexcept;
		[[nodiscard]] const PulseForge::Texture* GetPublishedTextureForValidation(uint64_t SessionGeneration) const noexcept;
#endif

	private:
		struct Entry;
		[[nodiscard]] Entry* FindOrCreate(PulseForge::RenderDevice& Runtime, EditorTextureRegistry& Textures,
			PulseForge::Project& Project, const PulseForge::UUID& Material, uint64_t SessionGeneration,
			const std::filesystem::path& CompiledShaderDirectory);

		PulseForge::MaterialGraphCompiledCodeCache m_GraphCodeCache;
		std::unordered_map<uint64_t, std::unique_ptr<Entry>> m_Entries;
		std::shared_ptr<PulseForge::DerivedDataArtifactStore> m_GraphArtifacts;
		PulseForge::AssetPreparationService m_ToolchainPreparation;
		PulseForge::MaterialGraphCompilerToolchainService m_ToolchainIdentity;
		uint64_t m_Frame = 0;
		uint64_t m_AssetRevision = 1;
		PulseForge::UUID m_ProjectID;
#if defined(PF_G11_GPU_VALIDATION_TESTS)
		uint64_t m_ValidationPreparationRequest = 0;
#endif
	};
}
