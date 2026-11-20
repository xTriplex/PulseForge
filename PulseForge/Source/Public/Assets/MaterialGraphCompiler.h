#pragma once

#include "Assets/MaterialGraphArtifact.h"
#include "Assets/MaterialGraphSource.h"
#include "Core/Core.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace PulseForge
{
	class DerivedDataArtifactStore;
	class AssetPreparationService;

	struct MaterialGraphCompilerToolchainConfiguration final
	{
		std::filesystem::path CompilerExecutable;
		std::string CompilerVersion;
		std::string TargetABI = "vulkan1.3/spirv";

		[[nodiscard]] std::string GetRequestKey() const;
		friend bool operator==(const MaterialGraphCompilerToolchainConfiguration&, const MaterialGraphCompilerToolchainConfiguration&) = default;
	};

	struct MaterialGraphCompilerToolchainIdentity final
	{
		MaterialGraphCompilerToolchainConfiguration Configuration;
		std::string Fingerprint;
		uint64_t Generation = 0;
		size_t FilesHashed = 0;
		size_t BytesHashed = 0;
	};

	enum class MaterialGraphToolchainIdentityStatus : uint8_t
	{
		Unrequested,
		Pending,
		Ready,
		Failed
	};

	struct MaterialGraphToolchainIdentitySnapshot final
	{
		MaterialGraphToolchainIdentityStatus Status = MaterialGraphToolchainIdentityStatus::Unrequested;
		std::shared_ptr<const MaterialGraphCompilerToolchainIdentity> Identity;
		std::string Error;
		uint64_t Generation = 0;
	};

	struct MaterialGraphToolchainIdentityStats final
	{
		uint64_t Generation = 0;
		size_t Requests = 0;
		size_t FingerprintJobs = 0;
		size_t FilesHashed = 0;
		size_t BytesHashed = 0;
	};

	// Host-side, bounded asynchronous compiler identity owner. Its completed subscription intentionally retains
	// the tiny immutable identity (or failure) until an explicit refresh/configuration change.
	class PULSEFORGE_API MaterialGraphCompilerToolchainService final
	{
	public:
		explicit MaterialGraphCompilerToolchainService(AssetPreparationService& Preparation);
		MaterialGraphCompilerToolchainService(AssetPreparationService& Preparation,
			MaterialGraphCompilerToolchainConfiguration Configuration);
		MaterialGraphCompilerToolchainService(const MaterialGraphCompilerToolchainService&) = delete;
		MaterialGraphCompilerToolchainService& operator=(const MaterialGraphCompilerToolchainService&) = delete;
		~MaterialGraphCompilerToolchainService();

		[[nodiscard]] MaterialGraphToolchainIdentitySnapshot Request();
		void SetConfiguration(MaterialGraphCompilerToolchainConfiguration Configuration);
		// The configured toolchain files must remain immutable from fingerprint acquisition through process launch.
		// Atomically replace installed toolchain files, then call Refresh; this content identity is not a file lease.
		void Refresh();
		[[nodiscard]] MaterialGraphToolchainIdentityStats GetStats() const noexcept;
		// Deterministic barrier for production-path validation; called by the bounded worker before file reads.
		void SetFingerprintGateForValidation(std::function<void(std::stop_token)> Gate);

	private:
		struct Impl;
		std::unique_ptr<Impl> m_Impl;
	};

	enum class MaterialGraphCompileTarget : uint8_t
	{
		VulkanSpirV,
		Direct3DDXIL,
		OpenGLSpirV
	};

	struct MaterialGraphCompileRequest final
	{
		MaterialGraphSource Source;
		std::filesystem::path CompilerExecutable;
		std::string ToolchainFingerprint;
		std::chrono::milliseconds Timeout{ 30'000 };
		size_t MaximumOutputBytes = 16 * 1024 * 1024;
		uint64_t Generation = 0;
		std::function<bool(uint64_t)> IsGenerationCurrent;
		DerivedDataArtifactStore* ArtifactStore = nullptr;
		std::stop_token CancellationToken;
		// Empty uses the platform temporary directory. Hosts and tests may supply an isolated parent.
		std::filesystem::path TemporaryDirectoryRoot;
		// Invoked only after the host process was successfully created; cache hits do not invoke it.
		std::function<void()> OnDxcProcessLaunched;
		// Invoked after the owned workspace and generated include are ready, before process launch.
		std::function<void(const std::filesystem::path&)> OnWorkspacePrepared;
		MaterialGraphCompileTarget Target = MaterialGraphCompileTarget::VulkanSpirV;
	};

	enum class MaterialGraphCompileErrorCode : uint8_t
	{
		InvalidGraph,
		InvalidRequest,
		CompilerUnavailable,
		CompilerFailed,
		UnsupportedTarget,
		TimedOut,
		Cancelled,
		StaleGeneration,
		OutputInvalid
	};

	struct MaterialGraphCompileError final
	{
		MaterialGraphCompileErrorCode Code = MaterialGraphCompileErrorCode::InvalidRequest;
		std::vector<MaterialGraphDiagnostic> Diagnostics;
		std::string Message;
	};

	class PULSEFORGE_API MaterialGraphCompiler final
	{
	public:
		[[nodiscard]] static std::expected<MaterialGraphCompileIdentity, MaterialGraphCompileError> Describe(
			const MaterialGraphSource& Source, std::string_view ToolchainFingerprint);
		[[nodiscard]] static std::expected<MaterialGraphCompiledArtifact, MaterialGraphCompileError> Compile(
			const MaterialGraphCompileRequest& Request);
	};

	[[nodiscard]] PULSEFORGE_API std::string GetMaterialGraphCompilerToolchainFingerprint();
	[[nodiscard]] PULSEFORGE_API MaterialGraphCompilerToolchainConfiguration GetMaterialGraphCompilerToolchainConfiguration(
		std::filesystem::path CompilerOverride = {});
}
