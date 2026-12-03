#pragma once

#include "Audio/AudioEngine.h"
#include "Core/Core.h"
#include "Core/Timestep.h"
#include "Input/GameplayInput.h"
#include "Physics/PhysicsSceneRuntime.h"
#include "Scripting/ScriptRuntime.h"
#include "Scripting/BlueprintProgram.h"
#include "Scene/Components/RuntimeUICanvasComponent.h"
#include "Scene/Entity.h"
#include "UI/RuntimeUI.h"

#include "Assets/AssetID.h"

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <memory>
#include <string>
#include <string_view>
#include <span>
#include <vector>

namespace PulseForge
{
	class Entity;
	class Input;
	class DiagnosticRecorder;
	class Project;
	class Scene;
	class CookedContentProvider;
	class AudioSession;

	struct SceneRuntimeDesc
	{
		AudioEngineDesc Audio{};
		PhysicsSceneRuntimeDesc Physics{};
		ScriptRuntimeDesc Scripting{};
	};

	struct BlueprintProgramBinding
	{
		AssetID Asset;
		uint64_t Revision = 0;
		std::shared_ptr<const VerifiedBlueprintProgram> Program;
	};

	struct BlueprintRuntimeDiagnostic
	{
		UUID Entity;
		AssetID Asset;
		BlueprintEventKind Event = BlueprintEventKind::OnCreate;
		BlueprintProgramErrorCode Code = BlueprintProgramErrorCode::InvalidControlFlow;
		UUID SourceNode;
		std::string Message;
	};

	// An in-memory debugger token for one entity incarnation and immutable Blueprint revision.
	// The weak Entity handle never keeps the runtime target alive and becomes invalid on destruction.
	struct BlueprintRuntimeTraceHandle
	{
		Entity Target;
		AssetID Asset;
		uint64_t SessionGeneration = 0;
		uint64_t ProgramGeneration = 0;
		uint64_t Revision = 0;
	};

	struct BlueprintRuntimeTrace
	{
		BlueprintRuntimeTraceHandle Handle;
		BlueprintEventKind Event = BlueprintEventKind::OnCreate;
		std::vector<UUID> ExecutedNodes;
		bool ExecutedNodesTruncated = false;
		std::vector<std::string> ScalarPropertyIds;
		std::vector<float> ScalarValues;
	};

	inline constexpr size_t BlueprintMaximumRuntimeTraces = 128;

	// Non-owning host services supplied by the application to the scene runtime.
	struct SceneRuntimeServices
	{
		Input* InputState = nullptr;
		GameplayInputService* GameplayInput = nullptr;
		DiagnosticRecorder* Diagnostics = nullptr;
		// Optional session owner shared across scene replacements. When null, SceneRuntime creates an owned session.
		AudioSession* AudioSessionState = nullptr;
		// Optional host policy check; an error rejects a pause change before audio state is modified.
		std::function<std::optional<std::string>(bool)> AudioPauseGuard;
		ScriptRuntimeObserver ScriptObserver;
		// The host resolves immutable, already-verified event programs for the active scene session.
		std::function<std::optional<BlueprintProgramBinding>(const Entity&, BlueprintEventKind)> ResolveBlueprintProgram;
		// Optional host-owned attachment identity, independent of immutable program revision.
		// Returning nil means the entity currently has no enabled Blueprint binding.
		std::function<AssetID(const Entity&)> GetBlueprintBindingAsset;
		std::function<std::optional<std::string>(const AssetID&)> GetBlueprintProgramLoadFailure;
		// Changes invalidate per-entity Blueprint state and force the resolver to bind the new immutable revision.
		std::function<uint64_t()> GetBlueprintProgramGeneration;
		// Optional per-asset revision. Hosts that provide it can reload one asset without clearing unrelated instances.
		std::function<uint64_t(const AssetID&)> GetBlueprintProgramRevision;
		// Reads authored initial scalar values once when an asset instance is first bound.
		std::function<std::optional<float>(const Entity&, std::string_view)> ReadBlueprintScalarProperty;
		// Accepts/rejects one event's per-instance scalar-state transaction before SceneRuntime commits it.
		std::function<bool(const Entity&, std::span<const BlueprintScalarPropertyWrite>)> ApplyBlueprintPropertyWrites;
		// Accepted requests are committed by the owning host after SceneRuntime::Advance returns.
		std::function<bool(const AssetID&)> QueueSceneTransition;
		std::function<bool()> QueueStop;
		std::function<bool(bool)> QueuePause;
	};

	enum class SceneRuntimeBoundaryRequestKind : uint8_t
	{
		SceneTransition,
		Stop
	};

	struct SceneRuntimeBoundaryRequest
	{
		uint64_t SessionGeneration = 0;
		uint64_t RequestGeneration = 0;
		SceneRuntimeBoundaryRequestKind Kind = SceneRuntimeBoundaryRequestKind::SceneTransition;
		std::optional<AssetID> Scene;
	};

	enum class SceneRuntimeBoundaryResolution : uint8_t
	{
		Committed,
		Rejected,
		Cancelled
	};

	enum class SceneRuntimeErrorCode : uint8_t
	{
		AlreadyRunning,
		NotRunning,
		DifferentScene,
		InvalidAnimationTarget,
		InvalidDeltaTime,
		InitializationFailed,
		UpdateFailed
	};

	enum class SceneRuntimeSubsystem : uint8_t
	{
		None,
		AudioDevice,
		Scripting,
		Physics,
		Animation,
		Audio
	};

	struct SceneRuntimeError
	{
		SceneRuntimeErrorCode Code;
		SceneRuntimeSubsystem Subsystem;
		std::string Message;
	};

	struct SceneRuntimeFrameResult
	{
		uint32_t PhysicsSteps = 0;
		PhysicsSceneRuntimeStats PhysicsStats{};
		uint32_t BlueprintInstructionsExecuted = 0;
	};

	struct SkeletalAnimationEvent final
	{
		Entity Target;
		AssetID SourceAsset;
		std::string ProductKey;
		std::string ClipKey;
		std::string MarkerKey;
		std::string Name;
		float TimeSeconds = 0.0f;
		uint64_t SessionGeneration = 0;
	};

	struct SkeletalAnimationClipInfo final
	{
		std::string StableKey;
		std::string Name;
		float DurationSeconds = 0.0f;
	};

	struct SkeletalAnimationPlaybackInfo final
	{
		AssetID SourceAsset;
		std::string ProductKey;
		std::string CurrentClipKey;
		std::string TargetClipKey;
		float TimeSeconds = 0.0f;
		float DurationSeconds = 0.0f;
		float CrossfadeProgress = 0.0f;
		bool Looping = true;
		bool Paused = false;
		bool Crossfading = false;
		std::vector<SkeletalAnimationClipInfo> Clips;
	};

	// Project, optional host services, and started Scene must outlive this coordinator; keep the scene at the same address while running.
	class PULSEFORGE_API SceneRuntime final
	{
	public:
#if !defined(PF_COOKED_RUNTIME_ONLY)
		explicit SceneRuntime(
			const Project& SourceProject,
			SceneRuntimeDesc Description = {},
			SceneRuntimeServices Services = {});
#endif
		explicit SceneRuntime(
			std::shared_ptr<const CookedContentProvider> CookedAssets,
			SceneRuntimeDesc Description = {},
			SceneRuntimeServices Services = {});
		~SceneRuntime();
		SceneRuntime(const SceneRuntime&) = delete;
		SceneRuntime& operator=(const SceneRuntime&) = delete;

		[[nodiscard]] std::expected<void, SceneRuntimeError> Start(Scene& Source, bool DeferAudioActivation = false);
		// Starts candidate PlayOnStart voices after the host commits a prepared scene transition.
		[[nodiscard]] std::expected<void, SceneRuntimeError> ActivateAudio();
		// Temporarily silence all started scene voices while testing candidate activation; resume on rejection.
		[[nodiscard]] std::expected<void, SceneRuntimeError> SuspendAudioForTransition();
		[[nodiscard]] std::expected<void, SceneRuntimeError> ResumeAudioAfterTransition();
		void Stop() noexcept;
		[[nodiscard]] bool IsRunning() const noexcept;
		[[nodiscard]] std::expected<void, SceneRuntimeError> SetPaused(bool Paused);
		[[nodiscard]] bool IsPaused() const noexcept;
		// Animation controls are keyed by the live entity incarnation and apply to the active runtime scene.
		[[nodiscard]] std::expected<void, SceneRuntimeError> PlaySkeletalAnimation(
			const Entity& Target, std::string_view ClipKey, bool Looping = true);
		[[nodiscard]] std::expected<void, SceneRuntimeError> SetSkeletalAnimationPaused(const Entity& Target, bool Paused);
		[[nodiscard]] std::expected<void, SceneRuntimeError> SeekSkeletalAnimation(const Entity& Target, float TimeSeconds);
		[[nodiscard]] std::expected<void, SceneRuntimeError> TransitionSkeletalAnimation(
			const Entity& Target, std::string_view ClipKey, float DurationSeconds, bool Looping = true);
		[[nodiscard]] std::optional<SkeletalAnimationPlaybackInfo> GetSkeletalAnimationPlayback(const Entity& Target) const;
		// Drains bounded marker events from the active session, discarding stale entity/session references.
		[[nodiscard]] std::vector<SkeletalAnimationEvent> TakeSkeletalAnimationEvents();
		[[nodiscard]] bool HasRuntimeUI() const noexcept;
		[[nodiscard]] RuntimeUIInputPolicy GetRuntimeUIInputPolicy() const noexcept;
		[[nodiscard]] uint64_t GetRuntimeUIInputGeneration() const noexcept;
		// Owner/window code supplies viewport geometry and a bounded logical input batch before Advance.
		// Submit once per host frame while a canvas exists, including passive frames with no input events.
		[[nodiscard]] bool SubmitRuntimeUIFrame(RuntimeUIViewport Viewport, std::span<const RuntimeUIInputEvent> Events);
		// Refreshes cached layout and draw commands without consuming input or advancing gameplay.
		[[nodiscard]] std::expected<void, SceneRuntimeError> RefreshRuntimeUIPresentation(RuntimeUIViewport Viewport);
		[[nodiscard]] std::span<const RuntimeUIDrawCommand> GetRuntimeUIDrawCommands() const noexcept;
		[[nodiscard]] RuntimeUIViewport GetRuntimeUIViewport() const noexcept;
		// Queues an explicit state-reset reload for one attachment in the active Play/Player scene.
		[[nodiscard]] std::expected<uint64_t, SceneRuntimeError> RequestScriptReload(const Entity& Target);
		[[nodiscard]] std::span<const ScriptDiagnostic> GetScriptDiagnostics() const noexcept;
		[[nodiscard]] std::span<const BlueprintRuntimeDiagnostic> GetBlueprintDiagnostics() const noexcept;
		// Returns bounded recent traces. Copy a trace handle and use ReadBlueprintTrace before acting on it;
		// the read rejects stopped sessions, changed program generations, and destroyed/replaced entities.
		[[nodiscard]] std::span<const BlueprintRuntimeTrace> GetBlueprintTraces() const noexcept;
		[[nodiscard]] std::optional<BlueprintRuntimeTrace> ReadBlueprintTrace(
			const BlueprintRuntimeTraceHandle& Handle) const;
		// Owners inspect requests only after Advance returns, then acknowledge the matching session/request token.
		[[nodiscard]] std::optional<SceneRuntimeBoundaryRequest> GetPendingBoundaryRequest() const noexcept;
		[[nodiscard]] bool ResolveBoundaryRequest(
			const SceneRuntimeBoundaryRequest& Request,
			SceneRuntimeBoundaryResolution Resolution) noexcept;
		// Updates scripts, advances fixed-step physics, then synchronizes spatial audio before rendering.
		[[nodiscard]] std::expected<SceneRuntimeFrameResult, SceneRuntimeError> Advance(
			Scene& Source,
			Timestep FrameDelta);

	private:
		friend struct SceneRuntimeTimerTestAccess;
		friend struct SceneRuntimeSkeletalTestAccess;
		void SetNextBlueprintDispatchBudgetForTesting(uint32_t Budget) noexcept;
		[[nodiscard]] size_t GetPendingBlueprintTimerCountForTesting() const noexcept;
		void SetSkeletalProductByteLimitForTesting(size_t Limit) noexcept;
		[[nodiscard]] size_t GetSkeletalProductByteCountForTesting() const noexcept;
		[[nodiscard]] size_t GetSkeletalProductCountForTesting() const noexcept;
		[[nodiscard]] size_t GetSkeletalProductLoadCountForTesting() const noexcept;
		[[nodiscard]] size_t GetSkeletalInstanceCountForTesting() const noexcept;

		struct Impl;
#if !defined(PF_COOKED_RUNTIME_ONLY)
		const Project* m_Project = nullptr;
#endif
		std::shared_ptr<const CookedContentProvider> m_CookedAssets;
		SceneRuntimeDesc m_Description;
		SceneRuntimeServices m_Services;
		std::unique_ptr<Impl> m_Impl;
	};
}
