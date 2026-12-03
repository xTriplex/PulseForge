#pragma once

#include "Assets/AssetID.h"
#include "Core/Core.h"
#include "Core/Timestep.h"
#include "Runtime/SceneRuntime.h"

#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace PulseForge
{
	class Project;
	class Scene;
	class CookedContentProvider;
	class AudioSession;

	enum class PlayerSessionErrorCode : uint8_t
	{
		AlreadyStarted,
		NotStarted,
		MissingStartupScene,
		InvalidSceneAsset,
		InvalidDeltaTime,
		InvalidTimeScale,
		ProjectOpenFailed,
		SceneLoadFailed,
		RuntimeStartFailed,
		RuntimeOperationFailed
	};

	struct PlayerSessionError
	{
		PlayerSessionErrorCode Code;
		std::string Message;
	};

	// Owns one project and a stable active scene/runtime pair. Non-owning services must outlive the session.
	// Stop ends runtime state without saving mutations made during play.
	class PULSEFORGE_API PlayerSession final
	{
	public:
#if !defined(PF_COOKED_RUNTIME_ONLY)
		explicit PlayerSession(
			std::filesystem::path ProjectFile, SceneRuntimeDesc RuntimeDescription = {}, SceneRuntimeServices RuntimeServices = {});
#endif
		explicit PlayerSession(
			std::shared_ptr<const CookedContentProvider> CookedAssets,
			SceneRuntimeDesc RuntimeDescription = {}, SceneRuntimeServices RuntimeServices = {});
		~PlayerSession();
		PlayerSession(const PlayerSession&) = delete;
		PlayerSession& operator=(const PlayerSession&) = delete;

		[[nodiscard]] std::expected<void, PlayerSessionError> Start(std::optional<AssetID> StartupSceneOverride = std::nullopt);
		[[nodiscard]] std::expected<void, PlayerSessionError> RequestSceneTransition(const AssetID& SceneAsset);
		// Commits a prepared transition at the beginning of this frame, then advances the active scene unless paused.
		[[nodiscard]] std::expected<SceneRuntimeFrameResult, PlayerSessionError> Advance(Timestep FrameDelta);
		[[nodiscard]] std::expected<void, PlayerSessionError> Pause();
		[[nodiscard]] std::expected<void, PlayerSessionError> Resume();
		[[nodiscard]] std::expected<void, PlayerSessionError> PlaySkeletalAnimation(
			const Entity& Target, std::string_view ClipKey, bool Looping = true);
		[[nodiscard]] std::expected<void, PlayerSessionError> SetSkeletalAnimationPaused(const Entity& Target, bool Paused);
		[[nodiscard]] std::expected<void, PlayerSessionError> SeekSkeletalAnimation(const Entity& Target, float TimeSeconds);
		[[nodiscard]] std::expected<void, PlayerSessionError> TransitionSkeletalAnimation(
			const Entity& Target, std::string_view ClipKey, float DurationSeconds, bool Looping = true);
		[[nodiscard]] std::optional<SkeletalAnimationPlaybackInfo> GetSkeletalAnimationPlayback(const Entity& Target) const
		{
			return m_Runtime ? m_Runtime->GetSkeletalAnimationPlayback(Target) : std::nullopt;
		}
		[[nodiscard]] std::vector<SkeletalAnimationEvent> TakeSkeletalAnimationEvents()
		{
			return m_Runtime ? m_Runtime->TakeSkeletalAnimationEvents() : std::vector<SkeletalAnimationEvent>{};
		}
		// Positive finite scales affect script/physics frame time; audio playback follows real time. Use Pause for full pause.
		[[nodiscard]] std::expected<void, PlayerSessionError> SetTimeScale(double Scale);
		[[nodiscard]] double GetTimeScale() const noexcept { return m_TimeScale; }
		[[nodiscard]] bool IsPaused() const noexcept { return m_Paused; }
		[[nodiscard]] bool IsRunning() const noexcept { return m_Runtime != nullptr; }
		[[nodiscard]] AudioSession* GetAudioSession() noexcept { return m_AudioSession.get(); }
		[[nodiscard]] const AudioSession* GetAudioSession() const noexcept { return m_AudioSession.get(); }
		[[nodiscard]] bool HasRuntimeUI() const noexcept { return m_Runtime && m_Runtime->HasRuntimeUI(); }
		[[nodiscard]] RuntimeUIInputPolicy GetRuntimeUIInputPolicy() const noexcept
		{
			return m_Runtime ? m_Runtime->GetRuntimeUIInputPolicy() : RuntimeUIInputPolicy::Passive;
		}
		[[nodiscard]] uint64_t GetRuntimeUIInputGeneration() const noexcept
		{
			return m_Runtime ? m_Runtime->GetRuntimeUIInputGeneration() : 0;
		}
		[[nodiscard]] uint64_t GetRuntimeUISessionGeneration() const noexcept { return m_RuntimeUISessionGeneration; }
		[[nodiscard]] bool SubmitRuntimeUIFrame(RuntimeUIViewport Viewport, std::span<const RuntimeUIInputEvent> Events)
		{
			return m_Runtime && m_Runtime->SubmitRuntimeUIFrame(Viewport, Events);
		}
		[[nodiscard]] std::expected<void, PlayerSessionError> RefreshRuntimeUIPresentation(RuntimeUIViewport Viewport);
		[[nodiscard]] std::span<const RuntimeUIDrawCommand> GetRuntimeUIDrawCommands() const noexcept
		{
			return m_Runtime ? m_Runtime->GetRuntimeUIDrawCommands() : std::span<const RuntimeUIDrawCommand>{};
		}
		[[nodiscard]] RuntimeUIViewport GetRuntimeUIViewport() const noexcept
		{
			return m_Runtime ? m_Runtime->GetRuntimeUIViewport() : RuntimeUIViewport{};
		}
		void Stop() noexcept;

		[[nodiscard]] const Project* GetProject() const noexcept
		{
#if defined(PF_COOKED_RUNTIME_ONLY)
			return nullptr;
#else
			return m_Project.get();
#endif
		}
		[[nodiscard]] bool IsCookedSession() const noexcept { return m_CookedAssets != nullptr; }
		[[nodiscard]] Scene* GetActiveScene() noexcept { return m_Scene.get(); }
		[[nodiscard]] const Scene* GetActiveScene() const noexcept { return m_Scene.get(); }
		[[nodiscard]] const std::optional<AssetID>& GetActiveSceneAsset() const noexcept { return m_SceneAsset; }
		[[nodiscard]] std::span<const BlueprintRuntimeDiagnostic> GetBlueprintDiagnostics() const noexcept
		{
			return m_Runtime ? m_Runtime->GetBlueprintDiagnostics() : std::span<const BlueprintRuntimeDiagnostic>{};
		}
		[[nodiscard]] std::span<const BlueprintRuntimeTrace> GetBlueprintTraces() const noexcept
		{
			return m_Runtime ? m_Runtime->GetBlueprintTraces() : std::span<const BlueprintRuntimeTrace>{};
		}
		[[nodiscard]] std::optional<BlueprintRuntimeTrace> ReadBlueprintTrace(
			const BlueprintRuntimeTraceHandle& Handle) const
		{
			return m_Runtime ? m_Runtime->ReadBlueprintTrace(Handle) : std::nullopt;
		}

	private:
		struct PendingScene;

#if !defined(PF_COOKED_RUNTIME_ONLY)
		std::filesystem::path m_ProjectFile;
#endif
		std::shared_ptr<const CookedContentProvider> m_CookedAssets;
		SceneRuntimeDesc m_RuntimeDescription;
		SceneRuntimeServices m_RuntimeServices;
		// Declaration order ensures runtime teardown precedes scene and project teardown.
#if !defined(PF_COOKED_RUNTIME_ONLY)
		std::unique_ptr<Project> m_Project;
#endif
		std::unique_ptr<AudioSession> m_AudioSession;
		std::unique_ptr<Scene> m_Scene;
		std::unique_ptr<SceneRuntime> m_Runtime;
		std::unique_ptr<PendingScene> m_PendingScene;
		std::optional<AssetID> m_SceneAsset;
		bool m_Paused = false;
		bool m_StopRequested = false;
		uint64_t m_RuntimeUISessionGeneration = 0;
		std::optional<AssetID> m_RequestedSceneTransition;
		double m_TimeScale = 1.0;
	};
} // namespace PulseForge
