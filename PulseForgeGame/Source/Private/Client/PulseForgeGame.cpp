#include "Client/PulseForgeGame.h"
#if !defined(PF_COOKED_RUNTIME_ONLY)
#include "Assets/Project.h"
#include "Assets/SceneAssetService.h"
#endif
#include "Assets/AudioAssetCache.h"
#include "Audio/AudioSession.h"
#include "Core/Application.h"
#include "Core/EntryPoint.h"
#include "Core/Log.h"
#include "Core/PlatformServices.h"
#include "Input/GameplayInputStore.h"
#include "Renderer/SceneRenderer.h"
#include "Runtime/CookedContentProvider.h"
#include "Runtime/PlayerSession.h"
#include "Scene/Scene.h"
#if defined(PF_COOKED_RUNTIME_ONLY)
#include "Network/SignalRelayNetwork.h"
#endif

#include <cstdlib>
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#if defined(PF_COOKED_RUNTIME_ONLY)
#include <unordered_map>
#endif
#include <vector>
#if defined(PF_PLATFORM_WINDOWS)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace
{
	class EditorShutdownChannel final
	{
	public:
		explicit EditorShutdownChannel(bool Enabled) noexcept : m_Enabled(Enabled)
		{
#if !defined(PF_PLATFORM_WINDOWS)
			if (m_Enabled)
			{
				const int Flags = ::fcntl(STDIN_FILENO, F_GETFL);
				if (Flags >= 0) (void)::fcntl(STDIN_FILENO, F_SETFL, Flags | O_NONBLOCK);
			}
#endif
		}

		bool ConsumeRequest() noexcept
		{
			if (!m_Enabled || m_Consumed) return false;
#if defined(PF_PLATFORM_WINDOWS)
			HANDLE Input = GetStdHandle(STD_INPUT_HANDLE);
			if (!Input || Input == INVALID_HANDLE_VALUE) return false;
			DWORD Available = 0;
			if (!PeekNamedPipe(Input, nullptr, 0, nullptr, &Available, nullptr))
			{
				if (GetLastError() == ERROR_BROKEN_PIPE) m_Consumed = true;
				return m_Consumed;
			}
			if (Available == 0) return false;
			char Request = 0;
			DWORD Read = 0;
			if (!ReadFile(Input, &Request, 1, &Read, nullptr) || Read == 0 || Request == 'S') m_Consumed = true;
			return m_Consumed;
#else
			char Request = 0;
			const ssize_t Read = ::read(STDIN_FILENO, &Request, 1);
			if (Read == 1 || Read == 0) m_Consumed = true;
			else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) m_Consumed = true;
			return m_Consumed;
#endif
		}

	private:
		bool m_Enabled = false;
		bool m_Consumed = false;
	};

	std::string PathToUtf8(const std::filesystem::path& Path)
	{
		const std::u8string Encoded = Path.u8string();
		return { reinterpret_cast<const char*>(Encoded.data()), Encoded.size() };
	}

	std::filesystem::path ResolveCompiledShaderDirectory()
	{
		auto ResourceDirectory = PulseForge::Platform::GetResourceDirectory();
		if (!ResourceDirectory)
			throw std::runtime_error("Could not locate the player resource directory: " + ResourceDirectory.error().Message);
		if (ResourceDirectory->empty() || !ResourceDirectory->is_absolute())
			throw std::runtime_error("Could not resolve an absolute player resource directory from the executable path");
		return *ResourceDirectory / PF_SAMPLE_SHADER_DIRECTORY;
	}

#if !defined(PF_COOKED_RUNTIME_ONLY)
	void ValidateLaunchProject(const PulseForgeGame::PlayerLaunchConfiguration& Configuration)
	{
		auto ProjectResult = PulseForge::Project::Open(Configuration.ProjectFile);
		if (!ProjectResult) throw std::runtime_error("Could not open player project: " + ProjectResult.error().Message);

		const auto StartupScene = Configuration.StartupScene ? Configuration.StartupScene : ProjectResult->GetDescription().StartScene;
		if (!StartupScene) throw std::runtime_error("The player project has no startup scene; specify --start-scene <uuid>.");

		PulseForge::Scene Scene;
		if (auto Loaded =
				PulseForge::SceneAssetService::Load(*StartupScene, ProjectResult->GetRootPath(), ProjectResult->GetAssetRegistry(), Scene);
			!Loaded)
			throw std::runtime_error("Could not load player startup scene: " + Loaded.error().Message);
	}
#endif

	std::string CurrentTargetPlatform()
	{
#if defined(PF_PLATFORM_WINDOWS)
		return "Windows";
#elif defined(PF_PLATFORM_MACOS)
		return "macOS";
#elif defined(PF_PLATFORM_LINUX)
		return "Linux";
#else
		return "Unsupported";
#endif
	}

	PulseForge::CookedBuildConfiguration CurrentBuildConfiguration()
	{
#if defined(PF_BUILD_CONFIGURATION)
		const auto Parsed = PulseForge::ParseCookedBuildConfiguration(PF_BUILD_CONFIGURATION);
		if (Parsed) return *Parsed;
		throw std::runtime_error("Player binary has an unsupported build configuration identity: " + Parsed.error());
#else
		throw std::runtime_error("Player binary is missing its build configuration identity");
#endif
	}

	PulseForge::RendererAPI ResolveRendererAPI(const PulseForgeGame::PlayerLaunchConfiguration& Configuration)
	{
		if (Configuration.Renderer) return *Configuration.Renderer;
#if defined(PF_SAMPLE_RENDERER_OPENGL)
		return PulseForge::RendererAPI::OpenGL;
#else
		return PulseForge::RendererAPI::Vulkan;
#endif
	}

	struct ParsedPlayerLaunch final
	{
		PulseForgeGame::PlayerLaunchConfiguration Configuration;
		bool EditorControlEnabled = false;
	};

	ParsedPlayerLaunch ParseArguments(int ArgumentCount, char** Arguments)
	{
		std::vector<std::string> DefaultArguments;
		std::vector<std::string_view> ParsedArguments;
		bool EditorControlEnabled = false;
		if (ArgumentCount <= 1)
		{
#if defined(PF_COOKED_RUNTIME_ONLY)
			auto ResourceDirectory = PulseForge::Platform::GetResourceDirectory();
			if (!ResourceDirectory)
				throw std::runtime_error("Could not locate cooked Player resources: " + ResourceDirectory.error().Message);
			DefaultArguments = { "--cooked-content", PathToUtf8(*ResourceDirectory / "Content") };
			const std::filesystem::path RuntimeConfiguration = *ResourceDirectory / "PulseForgeRuntime.cfg";
			std::error_code ConfigError;
			if (std::filesystem::exists(RuntimeConfiguration, ConfigError))
			{
				if (ConfigError || std::filesystem::file_size(RuntimeConfiguration, ConfigError) > 4096 || ConfigError)
					throw std::runtime_error("Packaged runtime configuration is unreadable or exceeds its limit");
				std::ifstream Config(RuntimeConfiguration, std::ios::binary);
				if (!Config) throw std::runtime_error("Could not read packaged runtime configuration");
				std::string Line;
				while (std::getline(Config, Line))
				{
					if (Line.starts_with("window="))
					{
						DefaultArguments.emplace_back("--window-size");
						DefaultArguments.emplace_back(Line.substr(7));
					}
					else if (!Line.empty() && !Line.starts_with("project="))
						throw std::runtime_error("Packaged runtime configuration contains an unsupported field");
				}
				if (!Config.eof()) throw std::runtime_error("Could not read complete packaged runtime configuration");
			}
			for (const std::string& Argument : DefaultArguments)
				ParsedArguments.push_back(Argument);
#else
			auto ResourceDirectory = PulseForge::Platform::GetResourceDirectory();
			if (!ResourceDirectory)
				throw std::runtime_error(
					"No --project was provided and the bundled sample path is unavailable: " + ResourceDirectory.error().Message);
			DefaultArguments = { "--project", PathToUtf8(*ResourceDirectory / "PulseForgeGame.pfproj") };
			for (const std::string& Argument : DefaultArguments)
				ParsedArguments.push_back(Argument);
#endif
		}
		else
		{
			ParsedArguments.reserve(static_cast<size_t>(ArgumentCount - 1));
			for (int Index = 1; Index < ArgumentCount; ++Index)
			{
				if (std::string_view(Arguments[Index]) == "--editor-control-stdin")
				{
					EditorControlEnabled = true;
					continue;
				}
				ParsedArguments.emplace_back(Arguments[Index]);
			}
		}

		std::error_code Error;
		const std::filesystem::path WorkingDirectory = std::filesystem::current_path(Error);
		if (Error) throw std::runtime_error("Could not resolve the player invocation directory: " + Error.message());
		auto Configuration = PulseForgeGame::ParsePlayerLaunchConfiguration(ParsedArguments, WorkingDirectory);
		if (!Configuration) throw std::runtime_error(Configuration.error().Message);

		if (Configuration->CookedContentRoot.empty())
		{
#if defined(PF_COOKED_RUNTIME_ONLY)
			throw std::runtime_error("Cooked Player requires --cooked-content; authoring project loading is not linked");
#else
			ValidateLaunchProject(*Configuration);
#endif
		}

		return { std::move(*Configuration), EditorControlEnabled };
	}
} // namespace

class ExampleLayer final : public PulseForge::Layer
{
public:
	explicit ExampleLayer(PulseForgeGame::PlayerLaunchConfiguration Configuration, bool EditorControlEnabled)
		: Layer("Player"), m_Configuration(std::move(Configuration)), m_EditorShutdownChannel(EditorControlEnabled)
	{
#if defined(PF_DEBUG)
		if (const char* Smoke = std::getenv("PULSEFORGE_PLAYER_SMOKE_EXIT_AFTER_RENDER"))
			m_PlayerSmokeExitAfterRender = std::string_view(Smoke) == "1";
		if (const char* UISmoke = std::getenv("PULSEFORGE_RUNTIME_UI_PACKAGE_SMOKE"))
			m_RuntimeUIPackageSmoke = std::string_view(UISmoke) == "1";
		if (const char* UIAcceptance = std::getenv("PULSEFORGE_RUNTIME_UI_PACKAGE_ACCEPTANCE"))
			m_RuntimeUIPackageAcceptance = std::string_view(UIAcceptance) == "1";
		if (const char* G29Acceptance = std::getenv("PULSEFORGE_G29_PACKAGE_ACCEPTANCE"))
			m_G29PackageAcceptance = std::string_view(G29Acceptance) == "1";
		if (const char* Acceptance = std::getenv("PULSEFORGE_COOKED_PLAYER_ACCEPTANCE"))
			m_CookedPlayerAcceptance = std::string_view(Acceptance) == "1";
		if (const char* AudioAcceptance = std::getenv("PULSEFORGE_AUDIO_MIXING_PACKAGE_ACCEPTANCE"))
		{
			const std::string_view Value(AudioAcceptance);
			m_AudioMixingPackageAcceptance = Value == "exercise" || Value == "verify";
			m_AudioMixingPackageVerify = Value == "verify";
			if (!m_AudioMixingPackageAcceptance)
				throw std::runtime_error("Audio mixing package acceptance mode must be 'exercise' or 'verify'");
		}
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (const char* RelayOfflineAcceptance = std::getenv("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_ACCEPTANCE"))
		{
			if (std::string_view(RelayOfflineAcceptance) != "1")
				throw std::runtime_error("Signal Relay offline package acceptance must be enabled with value '1'");
			if (m_Configuration.NetworkServer)
				throw std::runtime_error("Signal Relay offline package acceptance cannot use a network server endpoint");
			m_SignalRelayOfflinePackageAcceptance = true;
			PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_INPUT=synthetic-mapped-gameplay");
		}
		if (const char* PatternRelayAcceptance = std::getenv("PULSEFORGE_PATTERN_RELAY_PACKAGE_ACCEPTANCE"))
		{
			if (std::string_view(PatternRelayAcceptance) != "1")
				throw std::runtime_error("Pattern Relay package acceptance must be enabled with value '1'");
			if (m_Configuration.NetworkServer)
				throw std::runtime_error("Pattern Relay package acceptance cannot use a network server endpoint");
			m_PatternRelayPackageAcceptance = true;
			PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_INPUT=synthetic-mapped-gameplay");
		}
		if (const char* RelayAcceptance = std::getenv("PULSEFORGE_SIGNAL_RELAY_PACKAGE_ACCEPTANCE"))
		{
			const std::string_view Role(RelayAcceptance);
			if (Role != "driver" && Role != "observer" && Role != "late-observer" &&
				Role != "disconnect-observer" && Role != "reconnect-observer")
				throw std::runtime_error("Signal Relay package acceptance role is invalid");
			if (!m_Configuration.NetworkServer)
				throw std::runtime_error("Signal Relay package acceptance requires a --connect server endpoint");
			m_SignalRelayPackageAcceptance = true;
			m_SignalRelayPackageDriver = Role == "driver";
			m_SignalRelayPackageLateObserver = Role == "late-observer";
			m_SignalRelayPackageDisconnectObserver = Role == "disconnect-observer";
			m_SignalRelayPackageReconnectObserver = Role == "reconnect-observer";
			PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_ROLE={}; input=synthetic-network-acceptance",
				Role);
		}
#endif
#endif
		PulseForge::SceneRuntimeServices Services{ .InputState = &PulseForge::Application::Get().GetInput(),
			.GameplayInput = &PulseForge::Application::Get().GetGameplayInput(),
			.Diagnostics = PulseForge::Application::Get().GetDiagnosticsRecorder() };
		auto& Application = PulseForge::Application::Get();
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (m_Configuration.NetworkServer)
		{
			// The local cooked session supplies scene presentation only. Player actions go to the authoritative host.
			m_PresentationGameplayInput = std::make_unique<PulseForge::GameplayInputService>();
			Services.GameplayInput = m_PresentationGameplayInput.get();
		}
#endif
		PulseForge::SceneRuntimeDesc RuntimeDescription{};
#if defined(PF_DEBUG)
		const bool PrivatePlayerNullAudio = []
		{
			const char* Setting = std::getenv("PULSEFORGE_PRIVATE_PLAYER_NULL_AUDIO");
			return Setting && std::string_view(Setting) == "1";
		}();
		if (m_CookedPlayerAcceptance || m_RuntimeUIPackageAcceptance || m_G29PackageAcceptance ||
			m_AudioMixingPackageAcceptance || PrivatePlayerNullAudio
#if defined(PF_COOKED_RUNTIME_ONLY)
			|| m_SignalRelayPackageAcceptance || m_SignalRelayOfflinePackageAcceptance || m_PatternRelayPackageAcceptance
#endif
		)
		{
			RuntimeDescription.Audio.OutputBackend = PulseForge::AudioOutputBackend::Null;
			if (PrivatePlayerNullAudio)
				PF_INFO("PULSEFORGE_PRIVATE_PLAYER_AUDIO_BACKEND=NULL; isolated Debug Player output selected");
			if (m_CookedPlayerAcceptance)
				PF_INFO("PULSEFORGE_COOKED_AUDIO_BACKEND=NULL; deterministic output selected for process acceptance");
			if (m_RuntimeUIPackageAcceptance)
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_AUDIO_BACKEND=NULL; deterministic output selected for G18 package acceptance");
			if (m_G29PackageAcceptance)
				PF_INFO("PULSEFORGE_G29_PACKAGE_AUDIO_BACKEND=NULL; deterministic output selected for reference-game acceptance");
			if (m_SignalRelayOfflinePackageAcceptance)
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_AUDIO_BACKEND=NULL; deterministic output selected");
#if defined(PF_COOKED_RUNTIME_ONLY)
			if (m_PatternRelayPackageAcceptance)
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_AUDIO_BACKEND=NULL; deterministic output selected");
#endif
			if (m_AudioMixingPackageAcceptance)
				PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_BACKEND=NULL; explicit silent output selected for package acceptance");
		}
#endif
		if (!m_Configuration.CookedContentRoot.empty())
		{
			const PulseForge::CookedAssetCompatibility Compatibility{
				.TargetPlatform = CurrentTargetPlatform(),
				.RendererBackend = Application.GetRendererAPI() == PulseForge::RendererAPI::Vulkan ? "Vulkan" : "OpenGL",
				.RuntimeABI = std::string(PulseForge::CookedRuntimeABIIdentifier),
				.Configuration = CurrentBuildConfiguration()
			};
			auto Opened = PulseForge::CookedContentProvider::Open(m_Configuration.CookedContentRoot, Compatibility);
			if (!Opened) throw std::runtime_error("Could not open cooked player content: " + Opened.error().Message);
			m_CookedContent = std::move(*Opened);
#if defined(PF_DEBUG)
			if (m_SignalRelayOfflinePackageAcceptance)
			{
				const PulseForge::AssetID ExpectedDynamicRoot(0xa710000000004000ull, 0x8000000000000021ull);
				if (m_CookedContent->GetProjectID().ToString() != "a7100000-0000-4000-8000-000000000001" ||
					m_CookedContent->GetStartupScene().ToString() != "a7100000-0000-4000-8000-000000000010" ||
					std::find(m_CookedContent->GetDynamicRoots().begin(), m_CookedContent->GetDynamicRoots().end(),
						ExpectedDynamicRoot) == m_CookedContent->GetDynamicRoots().end())
					throw std::runtime_error("Signal Relay offline package acceptance opened an unexpected cooked project/profile");
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_CONTENT=PASS; Signal Relay project, Arena startup, "
					"and RelayModule dynamic root");
			}
#if defined(PF_COOKED_RUNTIME_ONLY)
			if (m_PatternRelayPackageAcceptance)
			{
				if (m_CookedContent->GetProjectID().ToString() != "a7200000-0000-4000-8000-000000000001" ||
					m_CookedContent->GetStartupScene().ToString() != "a7200000-0000-4000-8000-000000000010")
					throw std::runtime_error("Pattern Relay package acceptance opened an unexpected cooked project or startup scene");
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_CONTENT=PASS; Pattern Relay project and PatternRoom startup");
			}
#endif
			if (m_CookedPlayerAcceptance)
			{
				if (m_CookedContent->GetDynamicRoots().empty())
					throw std::runtime_error("Cooked Player acceptance requires an explicit dynamic root");
				for (const PulseForge::AssetID& Root : m_CookedContent->GetDynamicRoots())
				{
					if (!m_CookedContent->FindScript(Root))
						throw std::runtime_error("Cooked Player acceptance dynamic root is not a script: " + Root.ToString());
					auto Script = m_CookedContent->ReadScript(Root);
					if (!Script || Script->empty())
						throw std::runtime_error("Cooked Player acceptance could not read dynamic script root " + Root.ToString());
				}
				PF_INFO("PULSEFORGE_COOKED_DYNAMIC_ROOT=PASS; explicit script root read through provider");
			}
#endif
		}
		auto UserDataRoot = PulseForge::Platform::GetUserDataDirectory();
#if defined(PF_DEBUG)
		if (m_CookedPlayerAcceptance || m_RuntimeUIPackageAcceptance || m_G29PackageAcceptance || m_AudioMixingPackageAcceptance
#if defined(PF_COOKED_RUNTIME_ONLY)
			|| m_SignalRelayOfflinePackageAcceptance || m_PatternRelayPackageAcceptance
#endif
		)
		{
			if (!UserDataRoot)
				throw std::runtime_error("Player package acceptance could not resolve its isolated user-data directory");
			if (m_CookedPlayerAcceptance)
				PF_INFO("PULSEFORGE_COOKED_USER_DATA=PASS; root={}", PathToUtf8(*UserDataRoot));
			if (m_RuntimeUIPackageAcceptance)
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_USER_DATA=PASS; root={}", PathToUtf8(*UserDataRoot));
			if (m_G29PackageAcceptance)
				PF_INFO("PULSEFORGE_G29_PACKAGE_USER_DATA=PASS; root={}", PathToUtf8(*UserDataRoot));
			if (m_SignalRelayOfflinePackageAcceptance)
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_USER_DATA=PASS; root={}", PathToUtf8(*UserDataRoot));
#if defined(PF_COOKED_RUNTIME_ONLY)
			if (m_PatternRelayPackageAcceptance)
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_USER_DATA=PASS; root={}", PathToUtf8(*UserDataRoot));
#endif
			if (m_AudioMixingPackageAcceptance)
				PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_USER_DATA=PASS; root={}", PathToUtf8(*UserDataRoot));
		}
#endif
		if (m_CookedContent)
		{
			if (Application.GetRendererAPI() != PulseForge::RendererAPI::Vulkan)
				throw std::runtime_error("Cooked scene rendering currently requires the Vulkan renderer backend");
			PulseForge::GameplayActionMap Defaults;
			if (m_CookedContent->FindGameplayInput(m_CookedContent->GetProjectID()))
			{
				auto Loaded = m_CookedContent->LoadGameplayInput(m_CookedContent->GetProjectID());
				if (!Loaded) throw std::runtime_error("Could not load cooked gameplay input map: " + Loaded.error().Message);
				Defaults = std::move(*Loaded);
			}
			if (UserDataRoot)
			{
				auto Loaded = PulseForge::ApplyGameplayInputOverrides(
					std::move(Defaults), m_CookedContent->GetProjectID(), *UserDataRoot);
				if (!Loaded) throw std::runtime_error("Could not apply cooked player input overrides: " + Loaded.error().Message);
				for (const std::string& Warning : Loaded->Warnings) PF_WARN("Player input map: {}", Warning);
				Defaults = std::move(Loaded->ActionMap);
			}
			else
				PF_WARN("Player input overrides are unavailable: {}; using cooked defaults", UserDataRoot.error().Message);
			if (auto Applied = Application.GetGameplayInput().SetActionMap(std::move(Defaults)); !Applied)
				throw std::runtime_error("Could not apply cooked player input map: " + Applied.error().Message);
#if defined(PF_DEBUG)
			if (m_CookedPlayerAcceptance && !Application.GetGameplayInput().GetActionMap().Actions.empty())
			{
				m_CookedInputMapReady = true;
				PF_INFO("PULSEFORGE_COOKED_INPUT_MAP=PASS; authored actions loaded through cooked provider");
			}
#endif
		}
		else
		{
#if !defined(PF_COOKED_RUNTIME_ONLY)
			auto ActionProject = PulseForge::Project::Open(m_Configuration.ProjectFile);
			if (!ActionProject) throw std::runtime_error("Could not load player input project settings: " + ActionProject.error().Message);
			if (UserDataRoot)
			{
				auto Loaded = PulseForge::LoadGameplayInputMap(
					ActionProject->GetRootPath(), ActionProject->GetDescription().ID, *UserDataRoot);
				if (!Loaded) throw std::runtime_error("Could not load player input map: " + Loaded.error().Message);
				for (const std::string& Warning : Loaded->Warnings) PF_WARN("Player input map: {}", Warning);
				if (auto Applied = Application.GetGameplayInput().SetActionMap(std::move(Loaded->ActionMap)); !Applied)
					throw std::runtime_error("Could not apply player input map: " + Applied.error().Message);
			}
			else
			{
				PF_WARN("Player input overrides are unavailable: {}; using project-authored defaults", UserDataRoot.error().Message);
				auto Defaults = PulseForge::LoadProjectGameplayActionMap(ActionProject->GetRootPath());
				if (!Defaults) throw std::runtime_error("Could not load player input defaults: " + Defaults.error().Message);
				if (auto Applied = Application.GetGameplayInput().SetActionMap(std::move(*Defaults)); !Applied)
					throw std::runtime_error("Could not apply player input defaults: " + Applied.error().Message);
			}
#else
			throw std::runtime_error("Cooked Player cannot load source-project input settings");
#endif
		}
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (m_Configuration.NetworkServer)
		{
			auto Connected = PulseForgeGame::SignalRelayNetworkClient::Connect(
				m_Configuration.NetworkServer->Host, m_Configuration.NetworkServer->Port, m_CookedContent);
			if (!Connected) throw std::runtime_error("Could not start Signal Relay network client: " + Connected.error().Message);
			m_NetworkClient = std::move(*Connected);
		}
#endif
#if defined(PF_COOKED_RUNTIME_ONLY)
		m_Session = std::make_unique<PulseForge::PlayerSession>(m_CookedContent, RuntimeDescription, Services);
#else
		m_Session = m_CookedContent
			? std::make_unique<PulseForge::PlayerSession>(m_CookedContent, RuntimeDescription, Services)
			: std::make_unique<PulseForge::PlayerSession>(m_Configuration.ProjectFile, RuntimeDescription, Services);
#endif
		if (auto Started = m_Session->Start(m_Configuration.StartupScene); !Started)
			throw std::runtime_error("Could not start player session: " + Started.error().Message);
#if defined(PF_DEBUG)
		if (m_CookedPlayerAcceptance && m_CookedContent)
		{
			const auto ActiveSceneAsset = m_Session->GetActiveSceneAsset();
			if (ActiveSceneAsset && *ActiveSceneAsset == m_CookedContent->GetStartupScene())
			{
				m_CookedStartupSceneReady = true;
				PF_INFO("PULSEFORGE_COOKED_STARTUP_SCENE=PASS; manifest startup scene is active");
			}
		}
#endif

		if (m_CookedContent && PulseForge::Application::Get().GetRendererAPI() == PulseForge::RendererAPI::Vulkan)
		{
			auto CreatedRenderer = PulseForge::SceneRenderer::Create(
				PulseForge::Application::Get(), m_CookedContent, ResolveCompiledShaderDirectory());
			if (!CreatedRenderer) throw std::runtime_error(CreatedRenderer.error().Message);
			m_SceneRenderer = std::move(*CreatedRenderer);
		}
		else if (!m_CookedContent && PulseForge::Application::Get().GetRendererAPI() == PulseForge::RendererAPI::Vulkan)
		{
#if !defined(PF_COOKED_RUNTIME_ONLY)
			auto CreatedRenderer = PulseForge::SceneRenderer::Create(
				PulseForge::Application::Get(), *m_Session->GetProject(), ResolveCompiledShaderDirectory());
			if (!CreatedRenderer) throw std::runtime_error(CreatedRenderer.error().Message);
			m_SceneRenderer = std::move(*CreatedRenderer);
#else
			throw std::runtime_error("Cooked Player cannot construct a source-project renderer");
#endif
		}
	}

	void OnUpdate(PulseForge::Timestep DeltaTime) override
	{
		auto& Application = PulseForge::Application::Get();
#if defined(PF_COOKED_RUNTIME_ONLY)
		const bool NetworkPresentationOnly = m_Configuration.NetworkServer.has_value();
#else
		constexpr bool NetworkPresentationOnly = false;
#endif
#if defined(PF_DEBUG)
		if (m_CookedReadbackPending && !m_CookedReadbackPassed)
			ValidateCookedFrameReadback();
#endif
		PulseForge::InputRoutingState Routing;
		Routing.FocusedWindow = Application.IsMainWindowFocused() ? Application.GetInputWindowID() : 0;
#if defined(PF_DEBUG)
		if (m_RuntimeUIPackageAcceptance && Application.GetInputWindowID() != 0)
			Routing.FocusedWindow = Application.GetInputWindowID();
		AdvanceRuntimeUIPackageAcceptanceInput(Application, DeltaTime, Routing.FocusedWindow);
		if (m_G29PackageAcceptance && Application.GetInputWindowID() != 0)
			Routing.FocusedWindow = Application.GetInputWindowID();
		AdvanceG29PackageAcceptanceInput(Application, DeltaTime, Routing.FocusedWindow);
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (m_SignalRelayOfflinePackageAcceptance && Application.GetInputWindowID() != 0)
			Routing.FocusedWindow = Application.GetInputWindowID();
		AdvanceSignalRelayOfflinePackageInput(Application, DeltaTime, Routing.FocusedWindow);
		if (m_PatternRelayPackageAcceptance && Application.GetInputWindowID() != 0)
			Routing.FocusedWindow = Application.GetInputWindowID();
		AdvancePatternRelayPackageInput(Application, DeltaTime, Routing.FocusedWindow);
#endif
		if (m_AudioMixingPackageAcceptance && Application.GetInputWindowID() != 0)
			Routing.FocusedWindow = Application.GetInputWindowID();
		AdvanceAudioMixingPackageInput(Application, DeltaTime, Routing.FocusedWindow);
#endif
		if (m_Session && Routing.FocusedWindow != 0)
		{
			if (m_Session->HasRuntimeUI())
				(void)PulseForge::AppendRuntimeUIInputContext(
					Routing, m_Session->GetRuntimeUIInputPolicy(), Routing.FocusedWindow);
			Routing.Contexts[Routing.ContextCount++] = { .Context = PulseForge::InputContext::Gameplay,
				.Consumes = PulseForge::InputDeviceMask::None, .OwnerWindow = Routing.FocusedWindow, .Active = true };
		}
		Application.GetGameplayInput().PublishFrame(Routing);
		if (m_Session && m_Session->HasRuntimeUI() && !NetworkPresentationOnly)
		{
			const PulseForge::RuntimeUIInputPolicy Policy = m_Session->GetRuntimeUIInputPolicy();
			const auto [FramebufferWidth, FramebufferHeight] = Application.GetWindow().GetFramebufferSize();
			const PulseForge::RuntimeUIViewport Viewport{
				.LogicalSize = { static_cast<float>(Application.GetWindow().GetWidth()),
					static_cast<float>(Application.GetWindow().GetHeight()) },
				.FramebufferWidth = FramebufferWidth, .FramebufferHeight = FramebufferHeight };
			PulseForge::RuntimeUIHostInputSample Sample{
				.SessionGeneration = m_Session->GetRuntimeUISessionGeneration(),
				.TreeGeneration = m_Session->GetRuntimeUIInputGeneration(), .InputOwner = Routing.FocusedWindow,
				.Viewport = Viewport, .DeltaSeconds = DeltaTime.GetSeconds(), .Focused = Routing.FocusedWindow != 0 };
			if (Policy != PulseForge::RuntimeUIInputPolicy::Passive)
			{
				const auto PointerPosition = Routing.FocusedWindow != 0
					? Application.GetGameplayInput().GetPointerPosition(Routing.FocusedWindow) : std::nullopt;
				const auto* Navigate = Application.GetGameplayInput().FindAction("ui.navigate");
				const auto* Activate = Application.GetGameplayInput().FindAction("ui.activate");
				const auto* Cancel = Application.GetGameplayInput().FindAction("ui.cancel");
				const auto* Pointer = Application.GetGameplayInput().FindAction("ui.pointer");
				Sample.PointerPosition = PointerPosition
					? std::optional<glm::vec2>{{ PointerPosition->X, PointerPosition->Y }} : std::nullopt;
				Sample.PointerPressed = Pointer && Pointer->Pressed;
				Sample.PointerHeld = Pointer && Pointer->Held;
				Sample.PointerReleased = Pointer && Pointer->Released;
				Sample.Navigation = Navigate ? glm::vec2{ Navigate->X, Navigate->Y } : glm::vec2{};
				Sample.ActivatePressed = Activate && Activate->Pressed;
				Sample.ActivateHeld = Activate && Activate->Held;
				Sample.CancelPressed = Cancel && Cancel->Pressed;
				Sample.CancelHeld = Cancel && Cancel->Held;
			}
			const PulseForge::RuntimeUIHostFrame Frame = PulseForge::BuildRuntimeUIHostFrame(
				m_RuntimeUIInputAdapter, std::move(Sample), Policy);
			(void)m_Session->SubmitRuntimeUIFrame(Frame.Viewport, Frame.Events);
		}
#if defined(PF_COOKED_RUNTIME_ONLY)
		AdvanceNetworkClient(Application, DeltaTime);
#endif

		if (m_EditorShutdownChannel.ConsumeRequest())
		{
			m_EditorShutdownRequested = true;
			PF_INFO("PULSEFORGE_EDITOR_CONTROL_ACCEPTED");
			PulseForge::Application::Get().RequestClose();
			return;
		}
		// In network mode this PlayerSession only supplies the cooked scene to the renderer. The dedicated
		// server is the sole owner that advances gameplay state; clients render its snapshots without simulating
		// a second copy of the world locally.
		if (m_Session && !NetworkPresentationOnly)
		{
			const auto Advanced = m_Session->Advance(DeltaTime);
			if (!Advanced)
			{
				if (!m_LoggedRuntimeFailure)
				{
					PF_ERROR("Could not advance player session: {0}", Advanced.error().Message);
					m_LoggedRuntimeFailure = true;
				}
			}
			else
				m_LoggedRuntimeFailure = false;
			if (Advanced && m_Session->HasRuntimeUI() && !NetworkPresentationOnly)
			{
				const auto [FramebufferWidth, FramebufferHeight] = Application.GetWindow().GetFramebufferSize();
				if (FramebufferWidth > 0 && FramebufferHeight > 0)
				{
					const PulseForge::RuntimeUIViewport Viewport{
						.LogicalSize = { static_cast<float>(Application.GetWindow().GetWidth()),
							static_cast<float>(Application.GetWindow().GetHeight()) },
						.FramebufferWidth = FramebufferWidth, .FramebufferHeight = FramebufferHeight };
					const auto Refreshed = m_Session->RefreshRuntimeUIPresentation(Viewport);
					if (!Refreshed)
					{
						if (!m_LoggedRuntimeUIRefreshFailure)
						{
							PF_ERROR("Could not refresh Player Runtime UI: {}", Refreshed.error().Message);
							m_LoggedRuntimeUIRefreshFailure = true;
						}
					}
					else
						m_LoggedRuntimeUIRefreshFailure = false;
				}
			}
#if defined(PF_DEBUG)
			if (m_CookedPlayerAcceptance && Advanced && Advanced->PhysicsSteps > 0 && !m_CookedRuntimeReady)
			{
				m_CookedRuntimeReady = true;
				PF_INFO("PULSEFORGE_COOKED_RUNTIME=PASS; physics steps {}; runtime audio update completed", Advanced->PhysicsSteps);
			}
			if (m_CookedPlayerAcceptance && m_Session->GetActiveScene() && !m_CookedScriptReady)
			{
				for (const PulseForge::Entity& Entity : m_Session->GetActiveScene()->GetEntities())
				{
					const auto Script = Entity.GetScript();
					const auto Transform = Entity.GetTransform();
					if (Entity.GetUUID().ToString() == "bfc10000-0000-4000-8000-000000000005" &&
						Script && *Script && Transform && Transform->Translation.x > 12.0f)
					{
						m_CookedScriptReady = true;
						PF_INFO("PULSEFORGE_COOKED_SCRIPT=PASS; cooked Lua changed the active scene through entity APIs");
						break;
					}
				}
			}
			if (m_CookedPlayerAcceptance && m_Session->GetActiveScene() && !m_CookedAudioReady)
			{
				for (const PulseForge::Entity& Entity : m_Session->GetActiveScene()->GetEntities())
				{
					const auto Audio = Entity.GetAudioSource();
					if (Entity.GetUUID().ToString() == "bfc10000-0000-4000-8000-000000000004" &&
						Audio && *Audio && (*Audio)->PlayOnStart)
					{
						m_CookedAudioReady = true;
						PF_INFO("PULSEFORGE_COOKED_AUDIO=PASS; cooked audio source started on Null output");
						break;
					}
				}
			}
			if (m_RuntimeUIPackageAcceptance)
				AdvanceRuntimeUIPackageAcceptanceChecks(Application);
			if (m_AudioMixingPackageAcceptance)
				AdvanceAudioMixingPackageAcceptanceChecks(Application);
#endif
			if (Advanced && m_PlayerSmokeExitAfterRender && !m_PlayerRuntimeSmokeLogged && Advanced->PhysicsSteps > 0)
			{
				m_PlayerRuntimeSmokeLogged = true;
				PF_INFO(
					"PULSEFORGE_PLAYER_RUNTIME_SMOKE=PASS; scripting advanced; physics_steps={}; audio advanced", Advanced->PhysicsSteps);
			}
		}
		if (!m_SceneRenderer || !m_Session || !m_Session->GetActiveScene()) return;
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (m_NetworkClient)
		{
			const auto [FramebufferWidth, FramebufferHeight] = Application.GetWindow().GetFramebufferSize();
			if (FramebufferWidth > 0 && FramebufferHeight > 0)
			{
				const PulseForge::RuntimeUIViewport Viewport{
					.LogicalSize = { static_cast<float>(Application.GetWindow().GetWidth()),
						static_cast<float>(Application.GetWindow().GetHeight()) },
					.FramebufferWidth = FramebufferWidth, .FramebufferHeight = FramebufferHeight };
				const auto Refreshed = m_Session->RefreshRuntimeUIPresentation(Viewport);
				if (!Refreshed && !m_LoggedPrepareFailure)
				{
					PF_ERROR("Could not refresh networked Player Runtime UI: {}", Refreshed.error().Message);
					m_LoggedPrepareFailure = true;
				}
			}
			ApplyNetworkPresentation();
			m_SceneRenderer->SetRuntimeUIFrame(
				m_NetworkRuntimeUICommands, m_Session->GetRuntimeUIViewport(), m_Session->HasRuntimeUI());
		}
		else
#endif
		if (m_Session->HasRuntimeUI())
			m_SceneRenderer->SetRuntimeUIFrame(
				m_Session->GetRuntimeUIDrawCommands(), m_Session->GetRuntimeUIViewport(), true);
		else
			m_SceneRenderer->SetRuntimeUIFrame({}, {}, false);

		const auto [FramebufferWidth, FramebufferHeight] = PulseForge::Application::Get().GetWindow().GetFramebufferSize();
		if (FramebufferWidth == 0 || FramebufferHeight == 0) return;
		const auto Prepared = m_SceneRenderer->PrepareScene(
			*m_Session->GetActiveScene(), static_cast<float>(FramebufferWidth) / static_cast<float>(FramebufferHeight));
		if (!Prepared)
		{
			if (!m_LoggedPrepareFailure)
			{
				PF_ERROR("Could not prepare the player scene renderer: {0}", Prepared.error().Message);
				m_LoggedPrepareFailure = true;
			}
			return;
		}
		m_LoggedPrepareFailure = false;
#if defined(PF_DEBUG)
		if (m_CookedPlayerAcceptance && m_SceneRenderer->HasPreparedEnvironmentLighting() && !m_CookedEnvironmentReady)
		{
			m_CookedEnvironmentReady = true;
			PF_INFO("PULSEFORGE_COOKED_ENVIRONMENT=PASS; cooked environment product prepared for rendering");
		}
		if (m_CookedPlayerAcceptance && m_CookedReadbackPassed && m_CookedRuntimeReady && m_CookedScriptReady &&
			m_CookedStartupSceneReady && m_CookedInputMapReady && m_CookedEnvironmentReady && m_CookedAudioReady &&
			!m_CookedAcceptanceShutdownRequested)
		{
			m_CookedAcceptanceShutdownRequested = true;
			PF_INFO("PULSEFORGE_COOKED_PLAYER_ACCEPTANCE=PASS; requesting orderly shutdown");
			Application.RequestClose();
		}
			AdvanceG29PackageAcceptanceChecks(Application);
#if defined(PF_COOKED_RUNTIME_ONLY)
			AdvanceSignalRelayOfflinePackageChecks(Application);
			AdvancePatternRelayPackageChecks(Application);
#endif
#endif
	}

	void OnRender() override
	{
		if (!m_SceneRenderer) return;
		const auto Rendered = m_SceneRenderer->RenderPreparedSceneToOutput();
		if (!Rendered)
		{
			if (!m_LoggedRenderFailure)
			{
				PF_ERROR("Could not render the prepared player scene: {0}", Rendered.error().Message);
				m_LoggedRenderFailure = true;
			}
			return;
		}
		m_LoggedRenderFailure = false;
#if defined(PF_DEBUG)
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (m_SignalRelayOfflinePackageAcceptance && !m_SignalRelayOfflinePackageRendered && m_Session &&
			m_Session->HasRuntimeUI() && Rendered->GeometryDrawCount > 0)
		{
			m_SignalRelayOfflinePackageRendered = true;
			PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_RENDERED=PASS; cooked scene geometry and authored HUD submitted");
		}
		if (m_PatternRelayPackageAcceptance && !m_PatternRelayPackageRendered && m_Session &&
			m_Session->HasRuntimeUI() && Rendered->GeometryDrawCount > 0 && Rendered->RuntimeUIQuadCount > 0)
		{
			m_PatternRelayPackageRendered = true;
			PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_RENDERED=PASS; cooked board geometry and authored HUD submitted");
		}
#endif
		if (m_RuntimeUIPackageAcceptance && !m_RuntimeUIPackageMenuRendered && m_Session && m_Session->HasRuntimeUI())
		{
			const auto Commands = m_Session->GetRuntimeUIDrawCommands();
			const bool HasTitle = std::any_of(Commands.begin(), Commands.end(),
				[](const PulseForge::RuntimeUIDrawCommand& Command) { return Command.Text.find("Café PulseForge") != std::string::npos; });
			const bool HasStartButton = std::any_of(Commands.begin(), Commands.end(),
				[](const PulseForge::RuntimeUIDrawCommand& Command)
				{ return Command.Kind == PulseForge::RuntimeUIElementKind::Button && Command.Text == "Start"; });
			const bool HasImage = std::any_of(Commands.begin(), Commands.end(),
				[](const PulseForge::RuntimeUIDrawCommand& Command)
				{ return Command.Kind == PulseForge::RuntimeUIElementKind::Image && !Command.Image.IsNil(); });
			if (HasTitle && HasStartButton && HasImage && Rendered->RuntimeUIQuadCount > 0 &&
				Rendered->RuntimeUITextureCount >= 2 && Rendered->RuntimeUIFontAtlasCount > 0)
			{
				m_RuntimeUIPackageMenuRendered = true;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_MENU=PASS; rendered sampled image and Café PulseForge/Start glyphs; "
					"quads={}; batches={}; textures={}; font_atlases={}; input=synthetic-mapped",
					Rendered->RuntimeUIQuadCount, Rendered->RuntimeUIBatchCount, Rendered->RuntimeUITextureCount,
					Rendered->RuntimeUIFontAtlasCount);
			}
		}
		if (m_RuntimeUIPackageAcceptance && m_RuntimeUIPackageAcceptanceComplete && !m_RuntimeUIPackageAcceptanceShutdownRequested)
		{
			m_RuntimeUIPackageAcceptanceShutdownRequested = true;
			PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_ACCEPTANCE=PASS; normal shutdown requested");
			PulseForge::Application::Get().RequestClose();
		}
		if (m_AudioMixingPackageAcceptance && !m_AudioMixingPackageInitialFrameRendered && m_Session &&
			m_Session->HasRuntimeUI() && m_Session->GetAudioSession())
		{
			const auto Commands = m_Session->GetRuntimeUIDrawCommands();
			const auto HasText = [&Commands](std::string_view Text)
			{
				return std::any_of(Commands.begin(), Commands.end(), [Text](const PulseForge::RuntimeUIDrawCommand& Command)
					{ return Command.Text.find(Text) != std::string::npos; });
			};
			const PulseForge::AudioMixState Mix = m_Session->GetAudioSession()->GetMixState();
			const bool InitialValuesVisible = m_AudioMixingPackageVerify
				? HasText("Music: 90%") && HasText("Effects: 85%") && HasText("UI: 90%")
				: HasText("Music: 80%") && HasText("Effects: 75%") && HasText("UI: 90%");
			const bool InitialMixValid = m_AudioMixingPackageVerify
				? std::abs(Mix.Gains.Music - 0.9f) < 0.001f && std::abs(Mix.Gains.Effects - 0.85f) < 0.001f &&
					std::abs(Mix.Gains.UI - 0.9f) < 0.001f && Mix.MusicMuted
				: std::abs(Mix.Gains.Music - 0.8f) < 0.001f && std::abs(Mix.Gains.Effects - 0.75f) < 0.001f &&
					std::abs(Mix.Gains.UI - 0.9f) < 0.001f;
			const size_t LoadedCookedClips = m_Session->GetAudioSession()->GetAssets().GetLoadedCount();
			if (HasText("Audio authoring and mixing") && InitialValuesVisible && InitialMixValid &&
				Rendered->RuntimeUIQuadCount > 0 && Rendered->RuntimeUIFontAtlasCount > 0 && LoadedCookedClips > 0)
			{
				m_AudioMixingPackageInitialFrameRendered = true;
				PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_UI=PASS; rendered the cooked sample labels/font; quads={}; batches={}; "
					"font_atlases={}; cooked_audio_clips={}; output=null",
					Rendered->RuntimeUIQuadCount, Rendered->RuntimeUIBatchCount, Rendered->RuntimeUIFontAtlasCount, LoadedCookedClips);
			}
		}
		if (m_AudioMixingPackageAcceptance && m_AudioMixingPackageComplete && !m_AudioMixingPackageShutdownRequested)
		{
			m_AudioMixingPackageShutdownRequested = true;
			PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_ACCEPTANCE=PASS; normal shutdown requested; synthetic mapped input");
			PulseForge::Application::Get().RequestClose();
		}
		if (m_RuntimeUIPackageSmoke && !m_RuntimeUIPackageSmokeShutdownRequested && Rendered->RuntimeUIQuadCount > 0)
		{
			m_RuntimeUIPackageSmokeShutdownRequested = true;
			PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE=PASS; quads={}; batches={}; textures={}; font_atlases={}; requesting orderly shutdown",
				Rendered->RuntimeUIQuadCount, Rendered->RuntimeUIBatchCount, Rendered->RuntimeUITextureCount,
				Rendered->RuntimeUIFontAtlasCount);
			PulseForge::Application::Get().RequestClose();
		}
#endif
		if (Rendered->GeometryDrawCount > 0)
		{
			if (!m_LoggedSceneDraw)
			{
				m_LoggedSceneDraw = true;
				PF_INFO("Submitted {0} indexed mesh instance(s) from the player scene", Rendered->GeometryDrawCount);
			}
			if (m_PlayerSmokeExitAfterRender && m_PlayerRuntimeSmokeLogged && !m_PlayerSmokeShutdownRequested)
			{
				m_PlayerSmokeShutdownRequested = true;
				PF_INFO("PULSEFORGE_PLAYER_RELOCATION_SMOKE=PASS; rendered scene geometry after runtime advancement and requesting orderly "
						"shutdown");
				PulseForge::Application::Get().RequestClose();
			}
#if defined(PF_DEBUG)
			if (m_CookedPlayerAcceptance && !m_CookedReadbackPassed)
				m_CookedReadbackPending = true;
#endif
		}
	}

	~ExampleLayer() override
	{
#if defined(PF_COOKED_RUNTIME_ONLY)
		m_NetworkClient.reset();
#endif
		m_SceneRenderer.reset();
		m_Session.reset();
		if (m_PlayerSmokeShutdownRequested) PF_INFO("PULSEFORGE_PLAYER_RELOCATION_SMOKE_SHUTDOWN=PASS");
#if defined(PF_DEBUG)
		if (m_CookedAcceptanceShutdownRequested) PF_INFO("PULSEFORGE_COOKED_PLAYER_SHUTDOWN=PASS");
#if defined(PF_COOKED_RUNTIME_ONLY)
		if (m_SignalRelayPackageComplete && !m_SignalRelayPackageAcceptanceFailed)
			PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_SHUTDOWN=PASS; orderly Player shutdown");
		if (m_SignalRelayOfflinePackageComplete && !m_SignalRelayOfflinePackageFailed)
			PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_SHUTDOWN=PASS; Player exited normally after gameplay and retry");
		if (m_PatternRelayPackageComplete && !m_PatternRelayPackageFailed)
			PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_SHUTDOWN=PASS; Player exited normally after three rounds and retry");
#endif
		if (m_RuntimeUIPackageSmokeShutdownRequested) PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_SHUTDOWN=PASS");
		if (m_RuntimeUIPackageAcceptanceComplete && !m_RuntimeUIPackageAcceptanceFailed)
			PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_SHUTDOWN=PASS; Player exited normally after menu/gameplay/pause/resume interaction");
		if (m_G29PackageAcceptanceComplete && !m_G29PackageAcceptanceFailed)
			PF_INFO("PULSEFORGE_G29_PACKAGE_SHUTDOWN=PASS; Player exited normally after reference-game gameplay and mapped Space input");
		if (m_AudioMixingPackageComplete && !m_AudioMixingPackageFailed)
			PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_SHUTDOWN=PASS; Player exited normally after settings restore or mixing/pause interaction");
#endif
		if (m_EditorShutdownRequested) PF_INFO("PULSEFORGE_PLAYER_ORDERLY_STOP=PASS");
	}

private:
#if defined(PF_COOKED_RUNTIME_ONLY)
	void AdvanceNetworkClient(PulseForge::Application& Application, PulseForge::Timestep DeltaTime)
	{
		if (!m_NetworkClient) return;
		m_NetworkClient->Poll();
		if (!m_NetworkClient->GetRejection().empty())
		{
			if (!m_LoggedNetworkFailure)
			{
				PF_ERROR("Signal Relay network session ended: {}", m_NetworkClient->GetRejection());
				m_LoggedNetworkFailure = true;
			}
			Application.RequestClose();
			return;
		}
		if (!m_NetworkClient->IsReady())
		{
			m_NetworkConnectElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
			if (m_NetworkConnectElapsed > 15.0)
			{
				PF_ERROR("Signal Relay server handshake did not complete within 15 seconds");
				Application.RequestClose();
			}
			return;
		}
#if defined(PF_DEBUG)
		if (m_SignalRelayPackageAcceptance)
		{
			const SignalRelayPackageInput Input = AdvanceSignalRelayPackageAcceptance(*m_NetworkClient, DeltaTime);
			const auto Sent = m_NetworkClient->SendInput(Input.Input);
			if (!Sent)
			{
				m_SignalRelayPackageAcceptanceFailed = true;
				PF_ERROR("PULSEFORGE_SIGNAL_RELAY_PACKAGE=FAIL; could not submit acceptance input: {}", Sent.error().Message);
				Application.RequestClose();
			}
			if (Input.Complete && !m_SignalRelayPackageShutdownRequested)
			{
				m_SignalRelayPackageShutdownRequested = true;
				Application.RequestClose();
			}
			return;
		}
#endif
		const auto* Movement = Application.GetGameplayInput().FindAction("relay.move");
		const auto* Interaction = Application.GetGameplayInput().FindAction("relay.interact");
		const auto* Retry = Application.GetGameplayInput().FindAction("relay.retry");
		const auto Sent = m_NetworkClient->SendInput({ .MoveX = Movement ? Movement->X : 0.0f,
			.MoveY = Movement ? Movement->Y : 0.0f, .Interact = Interaction && Interaction->Held, .Retry = Retry && Retry->Held });
		if (!Sent && !m_LoggedNetworkFailure)
		{
			PF_ERROR("Could not submit Signal Relay gameplay input: {}", Sent.error().Message);
			m_LoggedNetworkFailure = true;
		}
	}

#if defined(PF_DEBUG)
	struct SignalRelayPackageInput final
	{
		PulseForgeGame::SignalRelayInputState Input;
		bool Complete = false;
	};

	SignalRelayPackageInput AdvanceSignalRelayPackageAcceptance(
		PulseForgeGame::SignalRelayNetworkClient& Client, PulseForge::Timestep DeltaTime)
	{
		using namespace PulseForgeGame;
		const SignalRelayNetworkSnapshot& Snapshot = Client.GetSnapshot();
		m_SignalRelayPackageElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
		if (m_SignalRelayPackageElapsed > 120.0)
		{
			m_SignalRelayPackageAcceptanceFailed = true;
			PF_ERROR("PULSEFORGE_SIGNAL_RELAY_PACKAGE=FAIL; network gameplay exceeded 120 seconds");
			return { .Complete = true };
		}
		if (Snapshot.ConnectedPlayers < 2) return {};
		if ((m_SignalRelayPackageLateObserver || m_SignalRelayPackageReconnectObserver) &&
			Snapshot.ConnectedPlayers < 3)
			return {};
		if (!m_SignalRelayPackageConnected)
		{
			m_SignalRelayPackageConnected = true;
			PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_CONNECTED=PASS; players={}; player_number={}",
				Snapshot.ConnectedPlayers, Client.GetPlayerNumber());
		}

		const auto HasText = [&Snapshot](std::string_view Expected)
		{
			return std::any_of(Snapshot.Text.begin(), Snapshot.Text.end(), [Expected](const SignalRelayNetworkText& Entry)
				{ return Entry.Text.find(Expected) != std::string::npos; });
		};
		if (!m_SignalRelayPackageDriver)
		{
			if (HasText("SCORE 050")) m_SignalRelayPackageObserverSaw050 = true;
			if (HasText("SCORE 100"))
			{
				if (!m_SignalRelayPackageReconnectObserver && m_SignalRelayPackageObserverSaw050)
					m_SignalRelayPackageObserverSaw100 = true;
			}
			if (m_SignalRelayPackageDisconnectObserver && m_SignalRelayPackageObserverSaw100)
			{
				m_SignalRelayPackageComplete = true;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_DISCONNECT=PASS; score=100; player_number={}",
					Client.GetPlayerNumber());
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE=PASS; role=disconnect-observer; players={}; tick={}",
					Snapshot.ConnectedPlayers, Snapshot.Tick);
				return { .Complete = true };
			}
			if (m_SignalRelayPackageReconnectObserver && !m_SignalRelayPackageReconnectSaw100 &&
				HasText("SCORE 100"))
			{
				m_SignalRelayPackageReconnectSaw100 = true;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_RECONNECTED=PASS; players={}; player_number={}; score=100; round={}",
					Snapshot.ConnectedPlayers, Client.GetPlayerNumber(), m_SignalRelayPackageObservedRounds + 1);
			}
			if (m_SignalRelayPackageObserverSaw100 && HasText("FINAL SCORE 200") &&
				!m_SignalRelayPackageObserverSawFinal)
			{
				m_SignalRelayPackageObserverSawFinal = true;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_SEQUENCE=PASS; round={}; observer saw 050, 100, 200",
					m_SignalRelayPackageObservedRounds + 1);
			}
			if (m_SignalRelayPackageReconnectSaw100 && HasText("FINAL SCORE 200") &&
				!m_SignalRelayPackageObserverSawFinal)
			{
				m_SignalRelayPackageObserverSawFinal = true;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_RECONNECT_SCORE=PASS; round={}; reconnected observer saw 100, 200",
					m_SignalRelayPackageObservedRounds + 1);
			}
			if (m_SignalRelayPackageObserverSawFinal && HasText("SCORE 000") && HasText("Restore both modules"))
			{
				++m_SignalRelayPackageObservedRounds;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_RESET=PASS; observer round={}; server-authoritative reset",
					m_SignalRelayPackageObservedRounds);
				if (m_SignalRelayPackageObservedRounds >= 3)
				{
					m_SignalRelayPackageComplete = true;
					PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_THREE_ROUNDS=PASS; rounds={}",
						m_SignalRelayPackageObservedRounds);
					PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE=PASS; role={}; players={}; reset=000; tick={}",
						m_SignalRelayPackageLateObserver ? "late-observer" :
							(m_SignalRelayPackageReconnectObserver ? "reconnect-observer" : "observer"),
						Snapshot.ConnectedPlayers, Snapshot.Tick);
					return { .Complete = true };
				}
				m_SignalRelayPackageObserverSaw050 = false;
				m_SignalRelayPackageObserverSaw100 = false;
				m_SignalRelayPackageReconnectSaw100 = false;
				m_SignalRelayPackageObserverSawFinal = false;
			}
			return {};
		}

		SignalRelayPackageInput Result;
		switch (m_SignalRelayPackageStage)
		{
		case SignalRelayPackageStage::InteractFirst:
			Result.Input.Interact = true;
			m_SignalRelayPackageStage = SignalRelayPackageStage::AwaitFirst;
			break;
		case SignalRelayPackageStage::AwaitFirst:
			if (HasText("SCORE 050"))
			{
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_050=PASS; round={}; server-authoritative module interaction",
					m_SignalRelayPackageCompletedRounds + 1);
				m_SignalRelayPackageStage = m_SignalRelayPackageCompletedRounds == 0
					? SignalRelayPackageStage::AwaitLateJoin : SignalRelayPackageStage::MoveToSecond;
				if (m_SignalRelayPackageCompletedRounds != 0)
					m_SignalRelayPackageTargetTick = Snapshot.Tick + 75;
			}
			else Result.Input.Interact = true;
			break;
		case SignalRelayPackageStage::AwaitLateJoin:
			if (Snapshot.ConnectedPlayers >= 3 && HasText("SCORE 050"))
			{
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_LATE_JOIN=PASS; players={}; active_score=050",
					Snapshot.ConnectedPlayers);
				m_SignalRelayPackageTargetTick = Snapshot.Tick + 75;
				m_SignalRelayPackageStage = SignalRelayPackageStage::MoveToSecond;
			}
			break;
		case SignalRelayPackageStage::MoveToSecond:
			if (Snapshot.Tick < m_SignalRelayPackageTargetTick) Result.Input.MoveX = 1.0f;
			else
			{
				m_SignalRelayPackageTargetTick = Snapshot.Tick + 1;
				m_SignalRelayPackageStage = SignalRelayPackageStage::ReleaseFirstMove;
			}
			break;
		case SignalRelayPackageStage::ReleaseFirstMove:
			if (Snapshot.Tick >= m_SignalRelayPackageTargetTick)
				m_SignalRelayPackageStage = SignalRelayPackageStage::InteractSecond;
			break;
		case SignalRelayPackageStage::InteractSecond:
			Result.Input.Interact = true;
			m_SignalRelayPackageStage = SignalRelayPackageStage::AwaitSecond;
			break;
		case SignalRelayPackageStage::AwaitSecond:
			if (HasText("SCORE 100"))
			{
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_100=PASS; round={}; server-authoritative module interaction",
					m_SignalRelayPackageCompletedRounds + 1);
				if (m_SignalRelayPackageCompletedRounds == 0)
					m_SignalRelayPackageStage = SignalRelayPackageStage::AwaitDisconnect;
				else
				{
					m_SignalRelayPackageTargetTick = Snapshot.Tick + 30;
					m_SignalRelayPackageStage = SignalRelayPackageStage::MoveToRelay;
				}
			}
			else Result.Input.Interact = true;
			break;
		case SignalRelayPackageStage::AwaitDisconnect:
			if (Snapshot.ConnectedPlayers == 2 && HasText("SCORE 100"))
			{
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_DISCONNECT=PASS; players=2; active_score=100");
				m_SignalRelayPackageStage = SignalRelayPackageStage::AwaitReconnect;
			}
			break;
		case SignalRelayPackageStage::AwaitReconnect:
			if (Snapshot.ConnectedPlayers >= 3 && HasText("SCORE 100"))
			{
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_RECONNECT=PASS; players=3; active_score=100");
				m_SignalRelayPackageTargetTick = Snapshot.Tick + 30;
				m_SignalRelayPackageStage = SignalRelayPackageStage::MoveToRelay;
			}
			break;
		case SignalRelayPackageStage::MoveToRelay:
			if (Snapshot.Tick < m_SignalRelayPackageTargetTick) Result.Input.MoveY = -1.0f;
			else
			{
				m_SignalRelayPackageTargetTick = Snapshot.Tick + 1;
				m_SignalRelayPackageStage = SignalRelayPackageStage::ReleaseRelayMove;
			}
			break;
		case SignalRelayPackageStage::ReleaseRelayMove:
			if (Snapshot.Tick >= m_SignalRelayPackageTargetTick)
				m_SignalRelayPackageStage = SignalRelayPackageStage::InteractRelay;
			break;
		case SignalRelayPackageStage::InteractRelay:
			Result.Input.Interact = true;
			m_SignalRelayPackageStage = SignalRelayPackageStage::AwaitRelay;
			break;
		case SignalRelayPackageStage::AwaitRelay:
			if (HasText("FINAL SCORE 200"))
			{
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_SCORE_200=PASS; round={}; server-authoritative relay interaction",
					m_SignalRelayPackageCompletedRounds + 1);
				m_SignalRelayPackageStage = SignalRelayPackageStage::ResetRound;
			}
			else Result.Input.Interact = true;
			break;
		case SignalRelayPackageStage::ResetRound:
			if (HasText("SCORE 000") && HasText("Restore both modules"))
			{
				++m_SignalRelayPackageCompletedRounds;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_RESET=PASS; driver round={}; server-authoritative reset",
					m_SignalRelayPackageCompletedRounds);
				if (m_SignalRelayPackageCompletedRounds >= 3)
				{
					m_SignalRelayPackageComplete = true;
					m_SignalRelayPackageStage = SignalRelayPackageStage::Complete;
					PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE_THREE_ROUNDS=PASS; rounds={}",
						m_SignalRelayPackageCompletedRounds);
					PF_INFO("PULSEFORGE_SIGNAL_RELAY_PACKAGE=PASS; role=driver; players={}; reset=000; tick={}",
						Snapshot.ConnectedPlayers, Snapshot.Tick);
					Result.Complete = true;
				}
				else
					m_SignalRelayPackageStage = SignalRelayPackageStage::InteractFirst;
			}
			else Result.Input.Retry = true;
			break;
		case SignalRelayPackageStage::Complete:
			Result.Complete = true;
			break;
		}
		return Result;
	}
#endif

	void ApplyNetworkPresentation()
	{
		if (!m_NetworkClient || !m_NetworkClient->IsReady() || !m_Session) return;
		const auto& Snapshot = m_NetworkClient->GetSnapshot();
		const auto& ActiveSceneAsset = m_Session->GetActiveSceneAsset();
		if (ActiveSceneAsset != m_NetworkPresentedScene)
		{
			m_NetworkPresentedScene = ActiveSceneAsset;
			m_NetworkEntityBindings.clear();
			m_LastNetworkSnapshotTick = 0;
		}
		if (Snapshot.Tick > m_LastNetworkSnapshotTick)
		{
			PulseForge::Scene* ActiveScene = m_Session->GetActiveScene();
			if (ActiveScene)
			{
				const std::vector<PulseForge::Entity> LocalEntities = ActiveScene->GetEntities();
				std::vector<PulseForge::UUID> ClaimedEntities;
				ClaimedEntities.reserve(Snapshot.Entities.size());
				for (const PulseForgeGame::SignalRelayNetworkEntity& NetworkEntity : Snapshot.Entities)
				{
					std::optional<PulseForge::Entity> LocalEntity;
					if (const auto Binding = m_NetworkEntityBindings.find(NetworkEntity.Id);
						Binding != m_NetworkEntityBindings.end())
						LocalEntity = ActiveScene->FindEntity(Binding->second);
					if (!LocalEntity)
					{
						const auto NetworkUUID = PulseForge::UUID::Parse(NetworkEntity.Id);
						if (NetworkUUID) LocalEntity = ActiveScene->FindEntity(*NetworkUUID);
					}
					if (!LocalEntity)
					{
						double NearestDistance = (std::numeric_limits<double>::max)();
						for (const PulseForge::Entity& Candidate : LocalEntities)
						{
							if (std::find(ClaimedEntities.begin(), ClaimedEntities.end(), Candidate.GetUUID()) != ClaimedEntities.end())
								continue;
							const auto Tag = Candidate.GetTag();
							const auto Transform = Candidate.GetTransform();
							if (!Tag || !Transform || Tag->Name != NetworkEntity.Name) continue;
							const double Dx = static_cast<double>(Transform->Translation.x) - NetworkEntity.Translation[0];
							const double Dy = static_cast<double>(Transform->Translation.y) - NetworkEntity.Translation[1];
							const double Dz = static_cast<double>(Transform->Translation.z) - NetworkEntity.Translation[2];
							const double Distance = Dx * Dx + Dy * Dy + Dz * Dz;
							if (Distance < NearestDistance)
							{
								NearestDistance = Distance;
								LocalEntity = Candidate;
							}
						}
					}
					if (!LocalEntity || !*LocalEntity ||
						std::find(ClaimedEntities.begin(), ClaimedEntities.end(), LocalEntity->GetUUID()) != ClaimedEntities.end())
						continue;
					ClaimedEntities.push_back(LocalEntity->GetUUID());
					m_NetworkEntityBindings.insert_or_assign(NetworkEntity.Id, LocalEntity->GetUUID());
					if (auto Transform = LocalEntity->GetTransform(); Transform)
					{
						Transform->Translation = { NetworkEntity.Translation[0], NetworkEntity.Translation[1], NetworkEntity.Translation[2] };
						(void)LocalEntity->SetTransform(*Transform);
					}
				}
			}
			m_LastNetworkSnapshotTick = Snapshot.Tick;
		}

		const std::span<const PulseForge::RuntimeUIDrawCommand> LocalCommands = m_Session->GetRuntimeUIDrawCommands();
		m_NetworkRuntimeUICommands.assign(LocalCommands.begin(), LocalCommands.end());
		for (PulseForge::RuntimeUIDrawCommand& Command : m_NetworkRuntimeUICommands)
			for (const PulseForgeGame::SignalRelayNetworkText& Text : Snapshot.Text)
				if (Command.Element.ToString() == Text.Element)
				{
					Command.Text = Text.Text;
					break;
				}
		const std::string Status = Snapshot.Tick == 0
			? "   CONNECTING"
			: "   ONLINE " + std::to_string(m_NetworkClient->GetPlayerNumber()) + " | " +
				std::to_string(Snapshot.ConnectedPlayers) + "/" +
				std::to_string(PulseForgeGame::SignalRelayDedicatedServer::MaximumPlayers);
		for (PulseForge::RuntimeUIDrawCommand& Command : m_NetworkRuntimeUICommands)
			if (Command.Text.find("POWER MODULES") != std::string::npos)
			{
				Command.Text += Status;
				break;
			}
	}
#endif
#if defined(PF_DEBUG)
	enum class RuntimeUIPackageAcceptanceStage : uint8_t
	{
		ObserveMenu,
		StartPressed,
		StartReleased,
		AwaitGameplay,
		GameplayActionPressed,
		GameplayActionReleased,
		AwaitGameplayAction,
		MovePausePointer,
		PausePressed,
		PauseReleased,
		AwaitPaused,
		BlockedActionPressed,
		BlockedActionReleased,
		AwaitBlockedAction,
		MoveResumePointer,
		ResumePressed,
		ResumeReleased,
		AwaitResumed,
		ResumedActionPressed,
		ResumedActionReleased,
		AwaitResumedAction,
		Complete,
		Failed
	};

	enum class G29PackageAcceptanceStage : uint8_t
	{
		ObserveMenu,
		StartPressed,
		StartReleased,
		AwaitGameplay,
		GameplayActionPressed,
		GameplayActionReleasePending,
		AwaitScore,
		Complete,
		Failed
	};

	enum class AudioMixingPackageAcceptanceStage : uint8_t
	{
		WaitForRenderedUI,
		MovePointer,
		PressPointer,
		ReleasePointer,
		WaitForAction,
		Complete,
		Failed
	};

#if defined(PF_COOKED_RUNTIME_ONLY)
	enum class SignalRelayOfflinePackageStage : uint8_t
	{
		ObserveArena,
		PressFirst,
		ReleaseFirst,
		AwaitFirst,
		PressMoveRight,
		HoldMoveRight,
		PressSecond,
		ReleaseSecond,
		AwaitSecond,
		PressMoveUp,
		HoldMoveUp,
		PressRelay,
		ReleaseRelay,
		AwaitWin,
		PressRetry,
		ReleaseRetry,
		AwaitReset,
		Complete,
		Failed
	};

	enum class PatternRelayPackageStage : uint8_t
	{
		ObserveScene,
		WaitForInput,
		ReleaseWrongAnswer,
		AwaitWrongAnswer,
		PressRetry,
		ReleaseRetry,
		AwaitRetry,
		ReleasePad,
		AwaitPad,
		PressFinalRetry,
		ReleaseFinalRetry,
		AwaitFinalReset,
		Complete,
		Failed
	};

	enum class SignalRelayPackageStage : uint8_t
	{
		InteractFirst,
		AwaitFirst,
		AwaitLateJoin,
		AwaitDisconnect,
		AwaitReconnect,
		MoveToSecond,
		ReleaseFirstMove,
		InteractSecond,
		AwaitSecond,
		MoveToRelay,
		ReleaseRelayMove,
		InteractRelay,
		AwaitRelay,
		ResetRound,
		Complete
	};
#endif

	struct AudioMixingPackageButton final
	{
		float X;
		float Y;
		std::string_view Name;
	};

	static constexpr std::array<AudioMixingPackageButton, 9> AudioMixingPackageButtons = {{
		{ 387.5f, 118.5f, "Music +" },
		{ 387.5f, 198.5f, "Effects +" },
		{ 387.5f, 278.5f, "UI +" },
		{ 510.0f, 118.5f, "Mute music" },
		{ 527.5f, 198.5f, "Play effect" },
		{ 185.0f, 430.0f, "Pause gameplay" },
		{ 302.5f, 278.5f, "UI -" },
		{ 440.0f, 430.0f, "Resume" },
		{ 707.5f, 430.0f, "Save settings" }
	}};

	void AdvanceAudioMixingPackageInput(
		PulseForge::Application& Application, PulseForge::Timestep DeltaTime, PulseForge::InputWindowID Window)
	{
		if (!m_AudioMixingPackageAcceptance || m_AudioMixingPackageVerify || m_AudioMixingPackageComplete ||
			m_AudioMixingPackageFailed)
			return;
		m_AudioMixingPackageElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
		if (m_AudioMixingPackageElapsed > 45.0)
		{
			FailAudioMixingPackageAcceptance(Application, "the bounded mapped-input sequence exceeded 45 seconds");
			return;
		}
		if (Window == 0 || !m_Session || !m_AudioMixingPackageInitialFrameRendered)
			return;
		if (m_AudioMixingPackageActionIndex >= AudioMixingPackageButtons.size())
			return;
		const AudioMixingPackageButton& Button = AudioMixingPackageButtons[m_AudioMixingPackageActionIndex];
		switch (m_AudioMixingPackageStage)
		{
			case AudioMixingPackageAcceptanceStage::WaitForRenderedUI:
			case AudioMixingPackageAcceptanceStage::MovePointer:
				if (QueueAudioMixingPointer(Application, Window, PulseForge::InputEventKind::PointerMoved, Button.X, Button.Y))
					m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::PressPointer;
				break;
			case AudioMixingPackageAcceptanceStage::PressPointer:
				if (QueueAudioMixingPointer(Application, Window, PulseForge::InputEventKind::Pressed, Button.X, Button.Y))
					m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::ReleasePointer;
				break;
			case AudioMixingPackageAcceptanceStage::ReleasePointer:
				if (QueueAudioMixingPointer(Application, Window, PulseForge::InputEventKind::Released, Button.X, Button.Y))
					m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::WaitForAction;
				break;
			case AudioMixingPackageAcceptanceStage::WaitForAction:
			case AudioMixingPackageAcceptanceStage::Complete:
			case AudioMixingPackageAcceptanceStage::Failed:
				break;
		}
	}

	bool QueueAudioMixingPointer(
		PulseForge::Application& Application,
		PulseForge::InputWindowID Window,
		PulseForge::InputEventKind Kind,
		float X,
		float Y)
	{
		PulseForge::InputEvent Event;
		Event.Kind = Kind;
		Event.Window = Window;
		if (Kind == PulseForge::InputEventKind::PointerMoved)
		{
			Event.Control = { .Device = PulseForge::InputDevice::MouseMotion,
				.Code = static_cast<uint16_t>(PulseForge::MouseControl::MotionX) };
			Event.X = X;
			Event.Y = Y;
		}
		else
			Event.Control = { .Device = PulseForge::InputDevice::MouseButton,
				.Code = static_cast<uint16_t>(PulseForge::MouseControl::Left) };
		if (Application.GetGameplayInput().QueueEvent(Event))
			return true;
		FailAudioMixingPackageAcceptance(Application, "the mapped Player input queue rejected a synthetic pointer event");
		return false;
	}

	bool HasAudioMixingPackageText(std::string_view Text)
	{
		if (!m_Session) return false;
		const auto Commands = m_Session->GetRuntimeUIDrawCommands();
		return std::any_of(Commands.begin(), Commands.end(), [Text](const PulseForge::RuntimeUIDrawCommand& Command)
			{ return Command.Text.find(Text) != std::string::npos; });
	}

	void AdvanceAudioMixingPackageAcceptanceChecks(PulseForge::Application& Application)
	{
		if (!m_AudioMixingPackageAcceptance || m_AudioMixingPackageComplete || m_AudioMixingPackageFailed || !m_Session)
			return;
		if (m_AudioMixingPackageElapsed > 45.0)
		{
			FailAudioMixingPackageAcceptance(Application, "the bounded package interaction exceeded 45 seconds");
			return;
		}
		if (!m_AudioMixingPackageInitialFrameRendered)
			return;
		auto* Audio = m_Session->GetAudioSession();
		if (!Audio)
		{
			FailAudioMixingPackageAcceptance(Application, "PlayerSession did not retain its cooked AudioSession");
			return;
		}
		const PulseForge::AudioMixState Mix = Audio->GetMixState();
		if (m_AudioMixingPackageVerify)
		{
			if (!Audio->GetSettingsDiagnostic().empty() || std::abs(Mix.Gains.Music - 0.9f) >= 0.001f ||
				std::abs(Mix.Gains.Effects - 0.85f) >= 0.001f || std::abs(Mix.Gains.UI - 0.9f) >= 0.001f ||
				!Mix.MusicMuted)
			{
				FailAudioMixingPackageAcceptance(Application, "a new Player process did not restore the saved project-scoped mix");
				return;
			}
			m_AudioMixingPackageComplete = true;
			PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_SETTINGS_RESTORED=PASS; second Player process restored gains and music mute");
			return;
		}

		switch (m_AudioMixingPackageStage)
		{
			case AudioMixingPackageAcceptanceStage::WaitForRenderedUI:
			case AudioMixingPackageAcceptanceStage::MovePointer:
			case AudioMixingPackageAcceptanceStage::PressPointer:
			case AudioMixingPackageAcceptanceStage::ReleasePointer:
			case AudioMixingPackageAcceptanceStage::Complete:
			case AudioMixingPackageAcceptanceStage::Failed:
				break;
			case AudioMixingPackageAcceptanceStage::WaitForAction:
			{
				bool ActionObserved = false;
				switch (m_AudioMixingPackageActionIndex)
				{
					case 0: ActionObserved = std::abs(Mix.Gains.Music - 0.9f) < 0.001f && HasAudioMixingPackageText("Music: 90%"); break;
					case 1: ActionObserved = std::abs(Mix.Gains.Effects - 0.85f) < 0.001f && HasAudioMixingPackageText("Effects: 85%"); break;
					case 2: ActionObserved = std::abs(Mix.Gains.UI - 1.0f) < 0.001f && HasAudioMixingPackageText("UI: 100%"); break;
					case 3: ActionObserved = Mix.MusicMuted && HasAudioMixingPackageText("Music: 90% (muted)"); break;
					case 4: ActionObserved = Audio->GetAssets().GetLoadedCount() >= 3; break;
					case 5: ActionObserved = m_Session->IsPaused(); break;
					case 6: ActionObserved = m_Session->IsPaused() && std::abs(Mix.Gains.UI - 0.9f) < 0.001f &&
						HasAudioMixingPackageText("UI: 90%"); break;
					case 7: ActionObserved = !m_Session->IsPaused(); break;
					case 8: ActionObserved = !Audio->HasUnsavedUserSettings() && !Audio->GetSettingsPath().empty() &&
						std::filesystem::exists(Audio->GetSettingsPath()); break;
				}
				if (ActionObserved)
				{
					PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_ACTION=PASS; {}", AudioMixingPackageButtons[m_AudioMixingPackageActionIndex].Name);
					++m_AudioMixingPackageActionIndex;
					if (m_AudioMixingPackageActionIndex == AudioMixingPackageButtons.size())
					{
						m_AudioMixingPackageComplete = true;
						m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::Complete;
						PF_INFO("PULSEFORGE_AUDIO_MIXING_PACKAGE_SETTINGS_SAVED=PASS; dirty state cleared after atomic publication");
					}
					else
						m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::MovePointer;
				}
				break;
			}
		}
	}

	void FailAudioMixingPackageAcceptance(PulseForge::Application& Application, std::string_view Reason)
	{
		if (m_AudioMixingPackageFailed) return;
		m_AudioMixingPackageFailed = true;
		m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::Failed;
		PF_ERROR("PULSEFORGE_AUDIO_MIXING_PACKAGE_ACCEPTANCE=FAIL; {}", Reason);
		Application.RequestClose();
	}

	void AdvanceRuntimeUIPackageAcceptanceInput(
		PulseForge::Application& Application, PulseForge::Timestep DeltaTime, PulseForge::InputWindowID Window)
	{
		if (!m_RuntimeUIPackageAcceptance || m_RuntimeUIPackageAcceptanceComplete || m_RuntimeUIPackageAcceptanceFailed) return;
		m_RuntimeUIPackageAcceptanceElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
		if (m_RuntimeUIPackageAcceptanceElapsed > 30.0)
		{
			FailRuntimeUIPackageAcceptance(Application, "the bounded interaction sequence exceeded 30 seconds");
			return;
		}
		if (Window == 0) return;
		switch (m_RuntimeUIPackageAcceptanceStage)
		{
		case RuntimeUIPackageAcceptanceStage::ObserveMenu:
			if (m_RuntimeUIPackageMenuRendered) m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::StartPressed;
			break;
		case RuntimeUIPackageAcceptanceStage::StartPressed:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Enter, PulseForge::InputEventKind::Pressed))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::StartReleased;
			break;
		case RuntimeUIPackageAcceptanceStage::StartReleased:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Enter, PulseForge::InputEventKind::Released))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::AwaitGameplay;
			break;
		case RuntimeUIPackageAcceptanceStage::GameplayActionPressed:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Pressed))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::GameplayActionReleased;
			break;
		case RuntimeUIPackageAcceptanceStage::GameplayActionReleased:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Released))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::AwaitGameplayAction;
			break;
		case RuntimeUIPackageAcceptanceStage::MovePausePointer:
			if (QueueRuntimeUIPackagePointer(Application, Window, 840.0f, 58.0f))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::PausePressed;
			break;
		case RuntimeUIPackageAcceptanceStage::PausePressed:
			if (QueueRuntimeUIPackagePointerButton(Application, Window, PulseForge::InputEventKind::Pressed))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::PauseReleased;
			break;
		case RuntimeUIPackageAcceptanceStage::PauseReleased:
			if (QueueRuntimeUIPackagePointerButton(Application, Window, PulseForge::InputEventKind::Released))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::AwaitPaused;
			break;
		case RuntimeUIPackageAcceptanceStage::BlockedActionPressed:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Pressed))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::BlockedActionReleased;
			break;
		case RuntimeUIPackageAcceptanceStage::BlockedActionReleased:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Released))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::AwaitBlockedAction;
			break;
		case RuntimeUIPackageAcceptanceStage::MoveResumePointer:
			if (QueueRuntimeUIPackagePointer(Application, Window, 480.0f, 251.0f))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::ResumePressed;
			break;
		case RuntimeUIPackageAcceptanceStage::ResumePressed:
			if (QueueRuntimeUIPackagePointerButton(Application, Window, PulseForge::InputEventKind::Pressed))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::ResumeReleased;
			break;
		case RuntimeUIPackageAcceptanceStage::ResumeReleased:
			if (QueueRuntimeUIPackagePointerButton(Application, Window, PulseForge::InputEventKind::Released))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::AwaitResumed;
			break;
		case RuntimeUIPackageAcceptanceStage::ResumedActionPressed:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Pressed))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::ResumedActionReleased;
			break;
		case RuntimeUIPackageAcceptanceStage::ResumedActionReleased:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Released))
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::AwaitResumedAction;
			break;
		case RuntimeUIPackageAcceptanceStage::AwaitGameplay:
		case RuntimeUIPackageAcceptanceStage::AwaitGameplayAction:
		case RuntimeUIPackageAcceptanceStage::AwaitPaused:
		case RuntimeUIPackageAcceptanceStage::AwaitBlockedAction:
		case RuntimeUIPackageAcceptanceStage::AwaitResumed:
		case RuntimeUIPackageAcceptanceStage::AwaitResumedAction:
		case RuntimeUIPackageAcceptanceStage::Complete:
		case RuntimeUIPackageAcceptanceStage::Failed:
			break;
		}
	}

	void AdvanceG29PackageAcceptanceInput(
		PulseForge::Application& Application, PulseForge::Timestep DeltaTime, PulseForge::InputWindowID Window)
	{
		if (!m_G29PackageAcceptance || m_G29PackageAcceptanceComplete || m_G29PackageAcceptanceFailed) return;
		m_G29PackageAcceptanceElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
		if (m_G29PackageAcceptanceElapsed > 30.0)
		{
			FailG29PackageAcceptance(Application, "the bounded reference-game interaction exceeded 30 seconds");
			return;
		}
		if (Window == 0 || !m_Session) return;
		switch (m_G29PackageAcceptanceStage)
		{
		case G29PackageAcceptanceStage::ObserveMenu:
			if (m_Session->GetActiveSceneAsset() && m_Session->GetActiveSceneAsset()->ToString() ==
				"b0180000-0000-4000-8000-000000000010" && m_Session->HasRuntimeUI())
			{
				m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::StartPressed;
				PF_INFO("PULSEFORGE_G29_PACKAGE_MENU=PASS; exported menu scene and RuntimeUI are active");
			}
			break;
		case G29PackageAcceptanceStage::StartPressed:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Enter, PulseForge::InputEventKind::Pressed))
				m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::StartReleased;
			break;
		case G29PackageAcceptanceStage::StartReleased:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Enter, PulseForge::InputEventKind::Released))
				m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::AwaitGameplay;
			break;
		case G29PackageAcceptanceStage::GameplayActionPressed:
			if (const auto ScoreBeforePress = ReadRuntimeUIPackageScore(); ScoreBeforePress &&
				QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Pressed))
			{
				// Sample in the same update immediately before input enters the authored action map.
				// Timer ticks before this boundary are excluded; one tick delivered with Space may add one.
				m_G29PackageScoreBeforeAction = *ScoreBeforePress;
				m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::GameplayActionReleasePending;
			}
			break;
		case G29PackageAcceptanceStage::GameplayActionReleasePending:
			if (QueueRuntimeUIPackageKey(Application, Window, PulseForge::InputKey::Space, PulseForge::InputEventKind::Released))
			{
				m_G29PackageScoreObservationFrames = 0;
				m_G29PackageScoreVerified = false;
				m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::AwaitScore;
			}
			break;
		case G29PackageAcceptanceStage::AwaitGameplay:
		case G29PackageAcceptanceStage::AwaitScore:
		case G29PackageAcceptanceStage::Complete:
		case G29PackageAcceptanceStage::Failed:
			break;
		}
	}

	void AdvanceG29PackageAcceptanceChecks(PulseForge::Application& Application)
	{
		if (!m_G29PackageAcceptance || m_G29PackageAcceptanceComplete || m_G29PackageAcceptanceFailed || !m_Session)
			return;
		constexpr std::string_view GameplayScene = "b0180000-0000-4000-8000-000000000011";
		static const auto RigIdentifier = PulseForge::UUID::Parse("b0290000-0000-4000-8000-000000000005");
		if (!RigIdentifier)
		{
			FailG29PackageAcceptance(Application, "the fixed reference rig UUID is invalid");
			return;
		}
		if (m_G29PackageAcceptanceStage == G29PackageAcceptanceStage::AwaitGameplay &&
			m_Session->GetActiveSceneAsset() && m_Session->GetActiveSceneAsset()->ToString() == GameplayScene)
		{
			const auto Score = ReadRuntimeUIPackageScore();
			const auto Rig = m_Session->GetActiveScene() ? m_Session->GetActiveScene()->FindEntity(*RigIdentifier) :
				std::nullopt;
			const auto Pose = Rig && m_Session->GetActiveScene()
				? m_Session->GetActiveScene()->GetRuntimeSkeletalPose(Rig->GetUUID()) : std::nullopt;
			if (!Score || !Pose || Pose->empty()) return;
			m_G29PackageInitialPose = *Pose;
			m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::GameplayActionPressed;
			PF_INFO("PULSEFORGE_G29_PACKAGE_GAMEPLAY=PASS; Menu → Start activated the exported gameplay scene");
		}
		else if (m_G29PackageAcceptanceStage == G29PackageAcceptanceStage::AwaitScore)
		{
			const auto Score = ReadRuntimeUIPackageScore();
			const auto Rig = m_Session->GetActiveScene() ? m_Session->GetActiveScene()->FindEntity(*RigIdentifier) :
				std::nullopt;
			const auto Pose = Rig && m_Session->GetActiveScene()
				? m_Session->GetActiveScene()->GetRuntimeSkeletalPose(Rig->GetUUID()) : std::nullopt;
			if (Pose && *Pose != m_G29PackageInitialPose)
				m_G29PackageRigAdvanced = true;
			if (!m_G29PackageScoreVerified)
			{
				++m_G29PackageScoreObservationFrames;
				if (Score)
				{
					const int ScoreDelta = *Score - m_G29PackageScoreBeforeAction;
					// The UI draw list is refreshed before Lua updates it. Allow two app frames for the
					// post-action value to become observable; only one timer tick can coincide with Space.
					if (ScoreDelta >= 10 && ScoreDelta <= 11)
					{
						m_G29PackageScoreAfterAction = *Score;
						m_G29PackageCoincidentTimerTick = ScoreDelta == 11;
						m_G29PackageScoreVerified = true;
					}
					else if (ScoreDelta > 11 || m_G29PackageScoreObservationFrames >= 2)
					{
						FailG29PackageAcceptance(Application, "Space score was not observed in the bounded post-update window: baseline=" +
							std::to_string(m_G29PackageScoreBeforeAction) + ", observed=" + std::to_string(*Score) +
							", delta=" + std::to_string(ScoreDelta));
						return;
					}
				}
				else if (m_G29PackageScoreObservationFrames >= 2)
				{
					FailG29PackageAcceptance(Application, "Runtime UI did not publish the post-Space score within two app frames");
					return;
				}
			}
			if (m_G29PackageRigAdvanced && Score && *Score >= m_G29PackageScoreAfterAction)
			{
				m_G29PackageAcceptanceComplete = true;
				m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::Complete;
				PF_INFO("PULSEFORGE_G29_PACKAGE_RIG_ANIMATED=PASS; runtime skeletal pose advanced");
				PF_INFO("PULSEFORGE_G29_PACKAGE_SPACE_SCORE=PASS; Space contributed 10 points in one update; coincident timer tick={}",
					m_G29PackageCoincidentTimerTick ? "yes" : "no");
				PF_INFO("PULSEFORGE_G29_PACKAGE_ACCEPTANCE=PASS; normal shutdown requested");
				Application.RequestClose();
			}
		}
	}

	void FailG29PackageAcceptance(PulseForge::Application& Application, std::string_view Reason)
	{
		if (m_G29PackageAcceptanceFailed) return;
		m_G29PackageAcceptanceFailed = true;
		m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::Failed;
		PF_ERROR("PULSEFORGE_G29_PACKAGE_ACCEPTANCE=FAIL; {}", Reason);
		Application.RequestClose();
	}

#if defined(PF_COOKED_RUNTIME_ONLY)
	bool QueueSignalRelayOfflinePackageKey(PulseForge::Application& Application,
		PulseForge::InputWindowID Window, PulseForge::InputKey Key, PulseForge::InputEventKind Kind)
	{
		if (!Application.GetGameplayInput().QueueEvent({ .Kind = Kind,
			.Control = { .Device = PulseForge::InputDevice::Keyboard, .Code = static_cast<uint16_t>(Key) }, .Window = Window }))
		{
			FailSignalRelayOfflinePackageAcceptance(Application, "could not queue a synthetic mapped gameplay key");
			return false;
		}
		return true;
	}

	bool TryReadSignalRelayPlayerPosition(float& X, float& Z) const
	{
		static const auto PlayerID = PulseForge::UUID::Parse("a7110000-0000-4000-8000-000000000013");
		if (!PlayerID || !m_Session || !m_Session->GetActiveScene()) return false;
		const auto Player = m_Session->GetActiveScene()->FindEntity(*PlayerID);
		if (!Player) return false;
		const auto Transform = Player->GetTransform();
		if (!Transform || !std::isfinite(Transform->Translation.x) || !std::isfinite(Transform->Translation.z)) return false;
		X = Transform->Translation.x;
		Z = Transform->Translation.z;
		return true;
	}

	std::string ReadSignalRelayOfflineHud(std::string_view ElementName) const
	{
		static const auto ScoreElement = PulseForge::UUID::Parse("a7120000-0000-4000-8000-000000000042");
		static const auto StateElement = PulseForge::UUID::Parse("a7120000-0000-4000-8000-000000000043");
		const auto& Element = ElementName == "score" ? ScoreElement : StateElement;
		if (!Element || !m_Session) return {};
		for (const PulseForge::RuntimeUIDrawCommand& Command : m_Session->GetRuntimeUIDrawCommands())
			if (Command.Element == *Element) return Command.Text;
		return {};
	}

	void AdvanceSignalRelayOfflinePackageInput(
		PulseForge::Application& Application, PulseForge::Timestep DeltaTime, PulseForge::InputWindowID Window)
	{
		if (!m_SignalRelayOfflinePackageAcceptance || m_SignalRelayOfflinePackageComplete ||
			m_SignalRelayOfflinePackageFailed)
			return;
		m_SignalRelayOfflinePackageElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
		if (m_SignalRelayOfflinePackageElapsed > 45.0)
		{
			FailSignalRelayOfflinePackageAcceptance(Application, "the bounded offline gameplay sequence exceeded 45 seconds");
			return;
		}
		if (Window == 0 || !m_Session) return;

		switch (m_SignalRelayOfflinePackageStage)
		{
		case SignalRelayOfflinePackageStage::PressFirst:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::Space,
				PulseForge::InputEventKind::Pressed))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::ReleaseFirst;
			break;
		case SignalRelayOfflinePackageStage::ReleaseFirst:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::Space,
				PulseForge::InputEventKind::Released))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::AwaitFirst;
			break;
		case SignalRelayOfflinePackageStage::PressMoveRight:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::D,
				PulseForge::InputEventKind::Pressed))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::HoldMoveRight;
			break;
		case SignalRelayOfflinePackageStage::HoldMoveRight:
		{
			float X = 0.0f;
			float Z = 0.0f;
			if (TryReadSignalRelayPlayerPosition(X, Z) && X >= 1.90f &&
				QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::D,
					PulseForge::InputEventKind::Released))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::PressSecond;
			break;
		}
		case SignalRelayOfflinePackageStage::PressSecond:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::Space,
				PulseForge::InputEventKind::Pressed))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::ReleaseSecond;
			break;
		case SignalRelayOfflinePackageStage::ReleaseSecond:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::Space,
				PulseForge::InputEventKind::Released))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::AwaitSecond;
			break;
		case SignalRelayOfflinePackageStage::PressMoveUp:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::W,
				PulseForge::InputEventKind::Pressed))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::HoldMoveUp;
			break;
		case SignalRelayOfflinePackageStage::HoldMoveUp:
		{
			float X = 0.0f;
			float Z = 0.0f;
			if (TryReadSignalRelayPlayerPosition(X, Z) && Z <= -1.90f &&
				QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::W,
					PulseForge::InputEventKind::Released))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::PressRelay;
			break;
		}
		case SignalRelayOfflinePackageStage::PressRelay:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::Space,
				PulseForge::InputEventKind::Pressed))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::ReleaseRelay;
			break;
		case SignalRelayOfflinePackageStage::ReleaseRelay:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::Space,
				PulseForge::InputEventKind::Released))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::AwaitWin;
			break;
		case SignalRelayOfflinePackageStage::PressRetry:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::R,
				PulseForge::InputEventKind::Pressed))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::ReleaseRetry;
			break;
		case SignalRelayOfflinePackageStage::ReleaseRetry:
			if (QueueSignalRelayOfflinePackageKey(Application, Window, PulseForge::InputKey::R,
				PulseForge::InputEventKind::Released))
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::AwaitReset;
			break;
		case SignalRelayOfflinePackageStage::ObserveArena:
		case SignalRelayOfflinePackageStage::AwaitFirst:
		case SignalRelayOfflinePackageStage::AwaitSecond:
		case SignalRelayOfflinePackageStage::AwaitWin:
		case SignalRelayOfflinePackageStage::AwaitReset:
		case SignalRelayOfflinePackageStage::Complete:
		case SignalRelayOfflinePackageStage::Failed:
			break;
		}
	}

	void AdvanceSignalRelayOfflinePackageChecks(PulseForge::Application& Application)
	{
		if (!m_SignalRelayOfflinePackageAcceptance || m_SignalRelayOfflinePackageComplete ||
			m_SignalRelayOfflinePackageFailed || !m_Session)
			return;
		const std::string Score = ReadSignalRelayOfflineHud("score");
		const std::string State = ReadSignalRelayOfflineHud("state");
		switch (m_SignalRelayOfflinePackageStage)
		{
		case SignalRelayOfflinePackageStage::ObserveArena:
			if (m_Session->GetActiveSceneAsset() &&
				m_Session->GetActiveSceneAsset()->ToString() == "a7100000-0000-4000-8000-000000000010" &&
				m_Session->HasRuntimeUI() && Score == "POWER MODULES  0 / 2    SCORE 000")
			{
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::PressFirst;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_GAMEPLAY=PASS; cooked Arena and authored HUD are active");
			}
			break;
		case SignalRelayOfflinePackageStage::AwaitFirst:
			if (Score == "POWER MODULES  1 / 2    SCORE 050")
			{
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::PressMoveRight;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_SCORE_050=PASS; Space activated the first module");
			}
			break;
		case SignalRelayOfflinePackageStage::AwaitSecond:
			if (Score == "POWER MODULES  2 / 2    SCORE 100")
			{
				float X = 0.0f;
				float Z = 0.0f;
				if (!TryReadSignalRelayPlayerPosition(X, Z) || X < 1.80f || X > 2.90f || std::abs(Z) > 0.20f)
				{
					FailSignalRelayOfflinePackageAcceptance(Application,
						"D movement did not place the Player at the second module before interaction");
					return;
				}
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::PressMoveUp;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_MOVE=PASS; mapped D moved the Player to the second module");
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_SCORE_100=PASS; Space activated the second module");
			}
			break;
		case SignalRelayOfflinePackageStage::HoldMoveRight:
		case SignalRelayOfflinePackageStage::HoldMoveUp:
			break;
		case SignalRelayOfflinePackageStage::AwaitWin:
			if (Score == "POWER MODULES  2 / 2    SCORE 200" &&
				State == "SIGNAL RESTORED  -  FINAL SCORE 200  -  PRESS R")
			{
				float X = 0.0f;
				float Z = 0.0f;
				const bool HasPosition = TryReadSignalRelayPlayerPosition(X, Z);
				const float RelayDeltaX = X - 3.0f;
				const float RelayDeltaZ = Z + 3.0f;
				if (!HasPosition || RelayDeltaX * RelayDeltaX + RelayDeltaZ * RelayDeltaZ > 6.25f)
				{
					FailSignalRelayOfflinePackageAcceptance(Application,
						"W movement did not place the Player at the relay before interaction");
					return;
				}
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::PressRetry;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_WIN=PASS; authored round ended at score 200");
			}
			break;
		case SignalRelayOfflinePackageStage::AwaitReset:
			if (Score == "POWER MODULES  0 / 2    SCORE 000" &&
				State == "Restore both modules, then reach the red relay.")
			{
				float X = 0.0f;
				float Z = 0.0f;
				if (!TryReadSignalRelayPlayerPosition(X, Z) || std::abs(X + 3.0f) > 0.01f || std::abs(Z) > 0.01f)
				{
					FailSignalRelayOfflinePackageAcceptance(Application,
						"retry reset the HUD but did not restore the Player spawn position");
					return;
				}
				m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::Complete;
				m_SignalRelayOfflinePackageComplete = true;
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE_RETRY=PASS; HUD and Player returned to round start");
				PF_INFO("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE=PASS; one offline round and retry completed");
				Application.RequestClose();
			}
			break;
		case SignalRelayOfflinePackageStage::PressFirst:
		case SignalRelayOfflinePackageStage::ReleaseFirst:
		case SignalRelayOfflinePackageStage::PressMoveRight:
		case SignalRelayOfflinePackageStage::PressSecond:
		case SignalRelayOfflinePackageStage::ReleaseSecond:
		case SignalRelayOfflinePackageStage::PressMoveUp:
		case SignalRelayOfflinePackageStage::PressRelay:
		case SignalRelayOfflinePackageStage::ReleaseRelay:
		case SignalRelayOfflinePackageStage::PressRetry:
		case SignalRelayOfflinePackageStage::ReleaseRetry:
		case SignalRelayOfflinePackageStage::Complete:
		case SignalRelayOfflinePackageStage::Failed:
			break;
		}
	}

	void FailSignalRelayOfflinePackageAcceptance(PulseForge::Application& Application, std::string_view Reason)
	{
		if (m_SignalRelayOfflinePackageFailed) return;
		m_SignalRelayOfflinePackageFailed = true;
		m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::Failed;
		PF_ERROR("PULSEFORGE_SIGNAL_RELAY_OFFLINE_PACKAGE=FAIL; {}", Reason);
		Application.RequestClose();
	}

	bool QueuePatternRelayPackageKey(PulseForge::Application& Application, PulseForge::InputWindowID Window,
		PulseForge::InputKey Key, PulseForge::InputEventKind Kind)
	{
		if (!Application.GetGameplayInput().QueueEvent({ .Kind = Kind,
			.Control = { .Device = PulseForge::InputDevice::Keyboard, .Code = static_cast<uint16_t>(Key) }, .Window = Window }))
		{
			FailPatternRelayPackageAcceptance(Application, "could not queue a synthetic mapped gameplay key");
			return false;
		}
		PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_KEY; code={} kind={} window={}",
			static_cast<uint16_t>(Key), static_cast<unsigned int>(Kind), Window);
		return true;
	}

	std::string ReadPatternRelayPackageHud(std::string_view ElementName) const
	{
		static const auto PromptID = PulseForge::UUID::Parse("a7220000-0000-4000-8000-000000000041");
		static const auto DetailID = PulseForge::UUID::Parse("a7220000-0000-4000-8000-000000000042");
		static const auto InputID = PulseForge::UUID::Parse("a7220000-0000-4000-8000-000000000043");
		static const auto ScoreID = PulseForge::UUID::Parse("a7220000-0000-4000-8000-000000000044");
		const auto& Element = ElementName == "prompt" ? PromptID :
			(ElementName == "detail" ? DetailID : (ElementName == "input" ? InputID : ScoreID));
		if (!Element || !m_Session) return {};
		for (const PulseForge::RuntimeUIDrawCommand& Command : m_Session->GetRuntimeUIDrawCommands())
			if (Command.Element == *Element) return Command.Text;
		return {};
	}

	void AdvancePatternRelayPackageInput(
		PulseForge::Application& Application, PulseForge::Timestep DeltaTime, PulseForge::InputWindowID Window)
	{
		if (!m_PatternRelayPackageAcceptance || m_PatternRelayPackageComplete || m_PatternRelayPackageFailed) return;
		m_PatternRelayPackageElapsed += std::clamp(DeltaTime.GetSeconds(), 0.0, 0.25);
		const uint32_t ProgressBucket = static_cast<uint32_t>(m_PatternRelayPackageElapsed / 5.0);
		if (ProgressBucket > m_PatternRelayPackageLastProgressBucket)
		{
			m_PatternRelayPackageLastProgressBucket = ProgressBucket;
			PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_PROGRESS; elapsed={:.1f} round={} pad={} stage={} "
				"prompt='{}' detail='{}' input='{}' score='{}'",
				m_PatternRelayPackageElapsed, m_PatternRelayPackageRound + 1, m_PatternRelayPackagePad + 1,
				static_cast<unsigned int>(m_PatternRelayPackageStage), ReadPatternRelayPackageHud("prompt"),
				ReadPatternRelayPackageHud("detail"), ReadPatternRelayPackageHud("input"),
				ReadPatternRelayPackageHud("score"));
		}
		if (m_PatternRelayPackageElapsed > 60.0)
		{
			FailPatternRelayPackageAcceptance(Application, "the bounded three-round interaction exceeded 60 seconds");
			return;
		}
		if (!m_Session)
		{
			FailPatternRelayPackageAcceptance(Application, "the Player session disappeared during the interaction");
			return;
		}
		if (Window == 0)
		{
			FailPatternRelayPackageAcceptance(Application, "the package Player has no input window for the next mapped action");
			return;
		}

		static constexpr std::array<std::array<PulseForge::InputKey, 5>, 3> Sequences{{
			{ PulseForge::InputKey::Digit1, PulseForge::InputKey::Digit3, PulseForge::InputKey::Digit2,
				PulseForge::InputKey::Space, PulseForge::InputKey::Space },
			{ PulseForge::InputKey::Digit4, PulseForge::InputKey::Digit2, PulseForge::InputKey::Digit1,
				PulseForge::InputKey::Digit3, PulseForge::InputKey::Space },
			{ PulseForge::InputKey::Digit2, PulseForge::InputKey::Digit4, PulseForge::InputKey::Digit1,
				PulseForge::InputKey::Digit3, PulseForge::InputKey::Digit2 }
		}};
		static constexpr std::array<uint32_t, 3> SequenceLengths{ 3, 4, 5 };

		switch (m_PatternRelayPackageStage)
		{
		case PatternRelayPackageStage::WaitForInput:
		{
			const std::string Prompt = ReadPatternRelayPackageHud("prompt");
			if (Prompt == "SIGNAL LOST")
			{
				FailPatternRelayPackageAcceptance(Application,
					"the authored round timer expired before the next acceptance input");
				break;
			}
			if (Prompt != "REPEAT IT") break;
			if (m_PatternRelayPackageWrongAnswer)
			{
				if (QueuePatternRelayPackageKey(Application, Window, PulseForge::InputKey::Digit2,
					PulseForge::InputEventKind::Pressed))
					m_PatternRelayPackageStage = PatternRelayPackageStage::ReleaseWrongAnswer;
				break;
			}
			if (m_PatternRelayPackageRound >= Sequences.size() ||
				m_PatternRelayPackagePad >= SequenceLengths[m_PatternRelayPackageRound])
			{
				FailPatternRelayPackageAcceptance(Application, "the acceptance sequence exceeded the authored pattern bounds");
				break;
			}
			if (QueuePatternRelayPackageKey(Application, Window,
				Sequences[m_PatternRelayPackageRound][m_PatternRelayPackagePad], PulseForge::InputEventKind::Pressed))
				m_PatternRelayPackageStage = PatternRelayPackageStage::ReleasePad;
			break;
		}
		case PatternRelayPackageStage::ReleaseWrongAnswer:
			if (QueuePatternRelayPackageKey(Application, Window, PulseForge::InputKey::Digit2,
				PulseForge::InputEventKind::Released))
				m_PatternRelayPackageStage = PatternRelayPackageStage::AwaitWrongAnswer;
			break;
		case PatternRelayPackageStage::PressRetry:
			if (QueuePatternRelayPackageKey(Application, Window, PulseForge::InputKey::R,
				PulseForge::InputEventKind::Pressed))
				m_PatternRelayPackageStage = PatternRelayPackageStage::ReleaseRetry;
			break;
		case PatternRelayPackageStage::ReleaseRetry:
			if (QueuePatternRelayPackageKey(Application, Window, PulseForge::InputKey::R,
				PulseForge::InputEventKind::Released))
				m_PatternRelayPackageStage = PatternRelayPackageStage::AwaitRetry;
			break;
		case PatternRelayPackageStage::ReleasePad:
			if (QueuePatternRelayPackageKey(Application, Window,
				Sequences[m_PatternRelayPackageRound][m_PatternRelayPackagePad], PulseForge::InputEventKind::Released))
				m_PatternRelayPackageStage = PatternRelayPackageStage::AwaitPad;
			break;
		case PatternRelayPackageStage::PressFinalRetry:
			if (QueuePatternRelayPackageKey(Application, Window, PulseForge::InputKey::R,
				PulseForge::InputEventKind::Pressed))
				m_PatternRelayPackageStage = PatternRelayPackageStage::ReleaseFinalRetry;
			break;
		case PatternRelayPackageStage::ReleaseFinalRetry:
			if (QueuePatternRelayPackageKey(Application, Window, PulseForge::InputKey::R,
				PulseForge::InputEventKind::Released))
				m_PatternRelayPackageStage = PatternRelayPackageStage::AwaitFinalReset;
			break;
		case PatternRelayPackageStage::ObserveScene:
		case PatternRelayPackageStage::AwaitWrongAnswer:
		case PatternRelayPackageStage::AwaitRetry:
		case PatternRelayPackageStage::AwaitPad:
		case PatternRelayPackageStage::AwaitFinalReset:
		case PatternRelayPackageStage::Complete:
		case PatternRelayPackageStage::Failed:
			break;
		}
	}

	void AdvancePatternRelayPackageChecks(PulseForge::Application& Application)
	{
		if (!m_PatternRelayPackageAcceptance || m_PatternRelayPackageComplete || m_PatternRelayPackageFailed || !m_Session)
			return;

		const std::string Prompt = ReadPatternRelayPackageHud("prompt");
		const std::string Detail = ReadPatternRelayPackageHud("detail");
		const std::string Score = ReadPatternRelayPackageHud("score");
		switch (m_PatternRelayPackageStage)
		{
		case PatternRelayPackageStage::ObserveScene:
			if (m_Session->GetActiveSceneAsset() &&
				m_Session->GetActiveSceneAsset()->ToString() == "a7200000-0000-4000-8000-000000000010" &&
				m_Session->HasRuntimeUI() && Prompt == "WATCH THE SEQUENCE" &&
				Score.find("ROUND 1 / 3") == 0 && Score.find("SCORE 000") != std::string::npos)
			{
				m_PatternRelayPackageStage = PatternRelayPackageStage::WaitForInput;
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_GAMEPLAY=PASS; cooked PatternRoom and authored Runtime UI are active");
			}
			break;
		case PatternRelayPackageStage::AwaitWrongAnswer:
			if (Prompt == "SIGNAL LOST" && Detail == "PRESS R TO TRY AGAIN" &&
				Score.find("SCORE 000     STREAK 0") != std::string::npos)
			{
				m_PatternRelayPackageStage = PatternRelayPackageStage::PressRetry;
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_WRONG_ANSWER=PASS; an incorrect mapped pad ended the round");
			}
			break;
		case PatternRelayPackageStage::AwaitRetry:
			if (Prompt == "WATCH THE SEQUENCE" && Detail == "1   -   3   -   2" &&
				Score.find("ROUND 1 / 3") == 0 && Score.find("SCORE 000     STREAK 0") != std::string::npos)
			{
				m_PatternRelayPackageWrongAnswer = false;
				m_PatternRelayPackageStage = PatternRelayPackageStage::WaitForInput;
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_RETRY=PASS; wrong-answer retry restored round one and cleared the score");
			}
			break;
		case PatternRelayPackageStage::AwaitPad:
		{
			if (Prompt == "SIGNAL LOST")
			{
				FailPatternRelayPackageAcceptance(Application,
					"the authored round timer expired while waiting for the accepted pad result");
				break;
			}
			static constexpr std::array<std::array<int, 5>, 3> Scores{{
				{ 10, 20, 130, 0, 0 }, { 140, 150, 160, 270, 0 }, { 280, 290, 300, 310, 420 } }};
			static constexpr std::array<int, 3> StreaksAfterRound{ 1, 2, 3 };
			std::string ScoreDigits = std::to_string(Scores[m_PatternRelayPackageRound][m_PatternRelayPackagePad]);
			ScoreDigits.insert(ScoreDigits.begin(), 3 - ScoreDigits.size(), '0');
			const bool CompletesRound = m_PatternRelayPackagePad + 1 ==
				(m_PatternRelayPackageRound == 0 ? 3u : (m_PatternRelayPackageRound == 1 ? 4u : 5u));
			const int ExpectedStreak = CompletesRound ? StreaksAfterRound[m_PatternRelayPackageRound] :
				static_cast<int>(m_PatternRelayPackageRound);
			const std::string ExpectedScore = "SCORE " + ScoreDigits + "     STREAK " + std::to_string(ExpectedStreak);
			if (Score.find(ExpectedScore) == std::string::npos) break;

			if (CompletesRound)
			{
				if (m_PatternRelayPackageRound == 0)
					PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_SCORE_130=PASS; round one score and streak matched");
				else if (m_PatternRelayPackageRound == 1)
					PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_SCORE_270=PASS; round two score and streak matched");
				else
				{
					if (Prompt != "PATTERN MASTER" || Detail != "THREE ROUNDS COMPLETE")
						break;
					PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_SCORE_420=PASS; three rounds won with streak three");
					PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_WIN=PASS; final result displayed in the authored HUD");
					m_PatternRelayPackageStage = PatternRelayPackageStage::PressFinalRetry;
					break;
				}
				++m_PatternRelayPackageRound;
				m_PatternRelayPackagePad = 0;
				m_PatternRelayPackageStage = PatternRelayPackageStage::WaitForInput;
			}
			else
			{
				++m_PatternRelayPackagePad;
				m_PatternRelayPackageStage = PatternRelayPackageStage::WaitForInput;
			}
			break;
		}
		case PatternRelayPackageStage::AwaitFinalReset:
			if (Prompt == "WATCH THE SEQUENCE" && Detail == "1   -   3   -   2" &&
				Score.find("ROUND 1 / 3") == 0 && Score.find("SCORE 000     STREAK 0") != std::string::npos)
			{
				m_PatternRelayPackageStage = PatternRelayPackageStage::Complete;
				m_PatternRelayPackageComplete = true;
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE_RETRY_RESET=PASS; final retry restored the initial state");
				PF_INFO("PULSEFORGE_PATTERN_RELAY_PACKAGE=PASS; wrong-answer recovery, three rounds, and final reset completed");
				Application.RequestClose();
			}
			break;
		case PatternRelayPackageStage::WaitForInput:
		case PatternRelayPackageStage::ReleaseWrongAnswer:
		case PatternRelayPackageStage::PressRetry:
		case PatternRelayPackageStage::ReleaseRetry:
		case PatternRelayPackageStage::ReleasePad:
		case PatternRelayPackageStage::PressFinalRetry:
		case PatternRelayPackageStage::ReleaseFinalRetry:
		case PatternRelayPackageStage::Complete:
		case PatternRelayPackageStage::Failed:
			break;
		}
	}

	void FailPatternRelayPackageAcceptance(PulseForge::Application& Application, std::string_view Reason)
	{
		if (m_PatternRelayPackageFailed) return;
		const PatternRelayPackageStage FailedStage = m_PatternRelayPackageStage;
		m_PatternRelayPackageFailed = true;
		m_PatternRelayPackageStage = PatternRelayPackageStage::Failed;
		PF_ERROR("PULSEFORGE_PATTERN_RELAY_PACKAGE=FAIL; round={} pad={} stage={} prompt='{}' detail='{}' score='{}'; {}",
			m_PatternRelayPackageRound + 1, m_PatternRelayPackagePad + 1,
			static_cast<unsigned int>(FailedStage), ReadPatternRelayPackageHud("prompt"),
			ReadPatternRelayPackageHud("detail"), ReadPatternRelayPackageHud("score"), Reason);
		Application.RequestClose();
	}
#endif

	void AdvanceRuntimeUIPackageAcceptanceChecks(PulseForge::Application& Application)
	{
		if (!m_RuntimeUIPackageAcceptance || m_RuntimeUIPackageAcceptanceComplete || m_RuntimeUIPackageAcceptanceFailed || !m_Session)
			return;
		const auto Score = ReadRuntimeUIPackageScore();
		switch (m_RuntimeUIPackageAcceptanceStage)
		{
		case RuntimeUIPackageAcceptanceStage::AwaitGameplay:
			if (Score && HasRuntimeUIPackageText("Pause"))
			{
				m_RuntimeUIPackageScoreBeforeAction = *Score;
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::GameplayActionPressed;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_GAMEPLAY=PASS; menu activation loaded the cooked gameplay UI and image");
			}
			break;
		case RuntimeUIPackageAcceptanceStage::AwaitGameplayAction:
			if (Score && *Score >= m_RuntimeUIPackageScoreBeforeAction + 10)
			{
				m_RuntimeUIPackageScoreBeforeAction = *Score;
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::MovePausePointer;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_HUD=PASS; mapped gameplay action changed the visible HUD score from {0} to {1}",
					m_RuntimeUIPackageScoreBeforeAction - 10, *Score);
			}
			break;
		case RuntimeUIPackageAcceptanceStage::AwaitPaused:
			if (m_Session->IsPaused() && Score)
			{
				m_RuntimeUIPackagePausedScore = *Score;
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::BlockedActionPressed;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_PAUSE=PASS; pause action left the runtime UI live and modal");
			}
			break;
		case RuntimeUIPackageAcceptanceStage::AwaitBlockedAction:
			if (m_Session->IsPaused() && Score && *Score == m_RuntimeUIPackagePausedScore)
			{
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::MoveResumePointer;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_MODAL_INPUT=PASS; Space did not advance gameplay while paused");
			}
			break;
		case RuntimeUIPackageAcceptanceStage::AwaitResumed:
			if (!m_Session->IsPaused() && Score)
			{
				m_RuntimeUIPackageScoreBeforeAction = *Score;
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::ResumedActionPressed;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_RESUME=PASS; pointer activation resumed gameplay");
			}
			break;
		case RuntimeUIPackageAcceptanceStage::AwaitResumedAction:
			if (Score && *Score >= m_RuntimeUIPackageScoreBeforeAction + 10)
			{
				m_RuntimeUIPackageAcceptanceComplete = true;
				m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::Complete;
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_RESUMED_GAMEPLAY=PASS; mapped gameplay input advanced after resume");
				PF_INFO("PULSEFORGE_RUNTIME_UI_PACKAGE_ACCEPTANCE=PASS; normal shutdown requested");
				m_RuntimeUIPackageAcceptanceShutdownRequested = true;
				Application.RequestClose();
			}
			break;
		default:
			break;
		}
		if (m_RuntimeUIPackageAcceptanceFailed) return;
		if (m_RuntimeUIPackageAcceptanceComplete) Application.RequestClose();
	}

	bool QueueRuntimeUIPackageKey(PulseForge::Application& Application, PulseForge::InputWindowID Window,
		PulseForge::InputKey Key, PulseForge::InputEventKind Kind)
	{
		if (!Application.GetGameplayInput().QueueEvent({ .Kind = Kind,
			.Control = { .Device = PulseForge::InputDevice::Keyboard, .Code = static_cast<uint16_t>(Key) }, .Window = Window }))
		{
			FailRuntimeUIPackageAcceptance(Application, "could not queue a synthetic mapped keyboard event");
			return false;
		}
		return true;
	}

	bool QueueRuntimeUIPackagePointer(PulseForge::Application& Application, PulseForge::InputWindowID Window, float X, float Y)
	{
		if (!Application.GetGameplayInput().QueueEvent({ .Kind = PulseForge::InputEventKind::PointerMoved,
			.Control = { .Device = PulseForge::InputDevice::MouseMotion,
				.Code = static_cast<uint16_t>(PulseForge::MouseControl::MotionX) }, .Window = Window, .X = X, .Y = Y }))
		{
			FailRuntimeUIPackageAcceptance(Application, "could not queue a synthetic mapped pointer position");
			return false;
		}
		return true;
	}

	bool QueueRuntimeUIPackagePointerButton(PulseForge::Application& Application, PulseForge::InputWindowID Window,
		PulseForge::InputEventKind Kind)
	{
		if (!Application.GetGameplayInput().QueueEvent({ .Kind = Kind,
			.Control = { .Device = PulseForge::InputDevice::MouseButton,
				.Code = static_cast<uint16_t>(PulseForge::MouseControl::Left) }, .Window = Window }))
		{
			FailRuntimeUIPackageAcceptance(Application, "could not queue a synthetic mapped pointer-button event");
			return false;
		}
		return true;
	}

	void FailRuntimeUIPackageAcceptance(PulseForge::Application& Application, std::string_view Reason)
	{
		if (m_RuntimeUIPackageAcceptanceFailed) return;
		m_RuntimeUIPackageAcceptanceFailed = true;
		PF_ERROR("PULSEFORGE_RUNTIME_UI_PACKAGE_ACCEPTANCE=FAIL; {0}", Reason);
		Application.RequestClose();
	}

	bool HasRuntimeUIPackageText(std::string_view Text)
	{
		if (!m_Session) return false;
		const auto Commands = m_Session->GetRuntimeUIDrawCommands();
		return std::any_of(Commands.begin(), Commands.end(), [Text](const PulseForge::RuntimeUIDrawCommand& Command)
			{ return Command.Text.find(Text) != std::string::npos; });
	}

	std::optional<int> ReadRuntimeUIPackageScore()
	{
		if (!m_Session) return std::nullopt;
		const auto Commands = m_Session->GetRuntimeUIDrawCommands();
		for (const PulseForge::RuntimeUIDrawCommand& Command : Commands)
		{
			constexpr std::string_view Prefix = "Score: ";
			if (!Command.Text.starts_with(Prefix)) continue;
			int Value = 0;
			const char* Begin = Command.Text.data() + Prefix.size();
			const char* End = Command.Text.data() + Command.Text.size();
			const auto Parsed = std::from_chars(Begin, End, Value);
			if (Parsed.ec == std::errc{} && Parsed.ptr == End) return Value;
		}
		return std::nullopt;
	}

	void ValidateCookedFrameReadback()
	{
		m_CookedReadbackPending = false;
		const PulseForge::Texture* Color = m_SceneRenderer->GetHdrColorTextureForValidation();
		const PulseForge::Texture* Depth = m_SceneRenderer->GetHdrDepthTextureForValidation();
		if (!Color || !Depth)
		{
			PF_ERROR("Cooked Player acceptance could not retain HDR attachments for readback");
			return;
		}
		auto& Application = PulseForge::Application::Get();
		const auto ColorReadback = Application.ReadTextureForValidation(*Color);
		const auto DepthReadback = Application.ReadTextureForValidation(*Depth);
		if (!ColorReadback || !DepthReadback || ColorReadback->Format != PulseForge::TextureFormat::RGBA16_Float ||
			DepthReadback->Format != PulseForge::TextureFormat::Depth32Float || ColorReadback->Width == 0 ||
			ColorReadback->Height == 0 || ColorReadback->Width != DepthReadback->Width ||
			ColorReadback->Height != DepthReadback->Height ||
			ColorReadback->Pixels.size() != static_cast<size_t>(ColorReadback->Width) * ColorReadback->Height * 8 ||
			DepthReadback->Pixels.size() != static_cast<size_t>(DepthReadback->Width) * DepthReadback->Height * sizeof(float))
		{
			PF_ERROR("Cooked Player acceptance HDR/depth readback failed or returned invalid dimensions");
			return;
		}
		size_t WrittenDepthPixels = 0;
		for (size_t Offset = 0; Offset < DepthReadback->Pixels.size(); Offset += sizeof(float))
		{
			float Value = 1.0f;
			std::memcpy(&Value, DepthReadback->Pixels.data() + Offset, sizeof(Value));
			if (std::isfinite(Value) && Value >= 0.0f && Value < 0.99999f) ++WrittenDepthPixels;
		}
		std::set<std::array<uint16_t, 3>> DistinctColorSamples;
		for (size_t Offset = 0; Offset < ColorReadback->Pixels.size() && DistinctColorSamples.size() < 3; Offset += 8)
		{
			std::array<uint16_t, 4> Pixel{};
			std::memcpy(Pixel.data(), ColorReadback->Pixels.data() + Offset, 8);
			if (((Pixel[0] & 0x7c00) != 0x7c00) && ((Pixel[1] & 0x7c00) != 0x7c00) &&
				((Pixel[2] & 0x7c00) != 0x7c00))
				DistinctColorSamples.insert({ Pixel[0], Pixel[1], Pixel[2] });
		}
		if (WrittenDepthPixels < 16 || DistinctColorSamples.size() < 2)
		{
			PF_ERROR("Cooked Player acceptance readback lacked rendered geometry or varied finite HDR color samples");
			return;
		}
		m_CookedReadbackPassed = true;
		PF_INFO("PULSEFORGE_COOKED_RENDER_READBACK=PASS; written_depth_pixels={}; distinct_hdr_samples={}",
			WrittenDepthPixels, DistinctColorSamples.size());
	}
#endif
	PulseForgeGame::PlayerLaunchConfiguration m_Configuration;
	std::shared_ptr<const PulseForge::CookedContentProvider> m_CookedContent;
#if defined(PF_COOKED_RUNTIME_ONLY)
	std::unique_ptr<PulseForge::GameplayInputService> m_PresentationGameplayInput;
	std::unique_ptr<PulseForgeGame::SignalRelayNetworkClient> m_NetworkClient;
	std::unordered_map<std::string, PulseForge::UUID> m_NetworkEntityBindings;
	std::vector<PulseForge::RuntimeUIDrawCommand> m_NetworkRuntimeUICommands;
	std::optional<PulseForge::AssetID> m_NetworkPresentedScene;
	uint64_t m_LastNetworkSnapshotTick = 0;
	double m_NetworkConnectElapsed = 0.0;
	bool m_LoggedNetworkFailure = false;
#endif
	std::unique_ptr<PulseForge::PlayerSession> m_Session;
	PulseForge::RuntimeUIInputAdapter m_RuntimeUIInputAdapter;
	std::unique_ptr<PulseForge::SceneRenderer> m_SceneRenderer;
	bool m_LoggedPrepareFailure = false;
	bool m_LoggedRenderFailure = false;
	bool m_LoggedRuntimeFailure = false;
	bool m_LoggedRuntimeUIRefreshFailure = false;
	bool m_LoggedSceneDraw = false;
	bool m_PlayerSmokeExitAfterRender = false;
	bool m_PlayerSmokeShutdownRequested = false;
	bool m_PlayerRuntimeSmokeLogged = false;
#if defined(PF_DEBUG)
	bool m_RuntimeUIPackageSmoke = false;
	bool m_RuntimeUIPackageSmokeShutdownRequested = false;
	bool m_CookedPlayerAcceptance = false;
	bool m_CookedStartupSceneReady = false;
	bool m_CookedInputMapReady = false;
	bool m_CookedAudioReady = false;
	bool m_CookedRuntimeReady = false;
	bool m_CookedScriptReady = false;
	bool m_CookedEnvironmentReady = false;
	bool m_CookedReadbackPending = false;
	bool m_CookedReadbackPassed = false;
	bool m_CookedAcceptanceShutdownRequested = false;
	bool m_RuntimeUIPackageAcceptance = false;
	bool m_G29PackageAcceptance = false;
	bool m_SignalRelayOfflinePackageAcceptance = false;
	bool m_RuntimeUIPackageMenuRendered = false;
	bool m_RuntimeUIPackageAcceptanceComplete = false;
	bool m_RuntimeUIPackageAcceptanceFailed = false;
	bool m_RuntimeUIPackageAcceptanceShutdownRequested = false;
	RuntimeUIPackageAcceptanceStage m_RuntimeUIPackageAcceptanceStage = RuntimeUIPackageAcceptanceStage::ObserveMenu;
	double m_RuntimeUIPackageAcceptanceElapsed = 0.0;
	int m_RuntimeUIPackageScoreBeforeAction = 0;
	int m_RuntimeUIPackagePausedScore = 0;
	bool m_G29PackageAcceptanceComplete = false;
	bool m_G29PackageAcceptanceFailed = false;
	bool m_G29PackageRigAdvanced = false;
	G29PackageAcceptanceStage m_G29PackageAcceptanceStage = G29PackageAcceptanceStage::ObserveMenu;
	double m_G29PackageAcceptanceElapsed = 0.0;
	int m_G29PackageScoreBeforeAction = 0;
	int m_G29PackageScoreAfterAction = 0;
	uint32_t m_G29PackageScoreObservationFrames = 0;
	bool m_G29PackageScoreVerified = false;
	bool m_G29PackageCoincidentTimerTick = false;
	std::vector<PulseForge::RuntimeSkeletalLocalTransform> m_G29PackageInitialPose;
	bool m_AudioMixingPackageAcceptance = false;
	bool m_AudioMixingPackageVerify = false;
	bool m_AudioMixingPackageInitialFrameRendered = false;
	bool m_AudioMixingPackageComplete = false;
	bool m_AudioMixingPackageFailed = false;
	bool m_AudioMixingPackageShutdownRequested = false;
	AudioMixingPackageAcceptanceStage m_AudioMixingPackageStage = AudioMixingPackageAcceptanceStage::WaitForRenderedUI;
	double m_AudioMixingPackageElapsed = 0.0;
	size_t m_AudioMixingPackageActionIndex = 0;
#if defined(PF_COOKED_RUNTIME_ONLY)
	bool m_SignalRelayOfflinePackageComplete = false;
	bool m_SignalRelayOfflinePackageFailed = false;
	bool m_SignalRelayOfflinePackageRendered = false;
	SignalRelayOfflinePackageStage m_SignalRelayOfflinePackageStage = SignalRelayOfflinePackageStage::ObserveArena;
	double m_SignalRelayOfflinePackageElapsed = 0.0;
	bool m_PatternRelayPackageAcceptance = false;
	bool m_PatternRelayPackageComplete = false;
	bool m_PatternRelayPackageFailed = false;
	bool m_PatternRelayPackageRendered = false;
	bool m_PatternRelayPackageWrongAnswer = true;
	uint32_t m_PatternRelayPackageRound = 0;
	uint32_t m_PatternRelayPackagePad = 0;
	uint32_t m_PatternRelayPackageLastProgressBucket = 0;
	int m_PatternRelayPackageExpectedScore = 0;
	PatternRelayPackageStage m_PatternRelayPackageStage = PatternRelayPackageStage::ObserveScene;
	double m_PatternRelayPackageElapsed = 0.0;
	bool m_SignalRelayPackageAcceptance = false;
	bool m_SignalRelayPackageDriver = false;
	bool m_SignalRelayPackageLateObserver = false;
	bool m_SignalRelayPackageDisconnectObserver = false;
	bool m_SignalRelayPackageReconnectObserver = false;
	bool m_SignalRelayPackageConnected = false;
	bool m_SignalRelayPackageObserverSaw050 = false;
	bool m_SignalRelayPackageObserverSaw100 = false;
	bool m_SignalRelayPackageReconnectSaw100 = false;
	bool m_SignalRelayPackageObserverSawFinal = false;
	uint32_t m_SignalRelayPackageCompletedRounds = 0;
	uint32_t m_SignalRelayPackageObservedRounds = 0;
	bool m_SignalRelayPackageComplete = false;
	bool m_SignalRelayPackageAcceptanceFailed = false;
	bool m_SignalRelayPackageShutdownRequested = false;
	SignalRelayPackageStage m_SignalRelayPackageStage = SignalRelayPackageStage::InteractFirst;
	double m_SignalRelayPackageElapsed = 0.0;
	uint64_t m_SignalRelayPackageTargetTick = 0;
#endif
#endif
	EditorShutdownChannel m_EditorShutdownChannel;
	bool m_EditorShutdownRequested = false;
};

PulseForgeGameApp::PulseForgeGameApp(PulseForgeGame::PlayerLaunchConfiguration Configuration, bool EditorControlEnabled)
	: Application(ResolveRendererAPI(Configuration),
		  PulseForge::WindowProps("PulseForge Player", Configuration.WindowWidth.value_or(1280), Configuration.WindowHeight.value_or(720)))
{
	if (Configuration.DiagnosticsEnabled && !StartDiagnosticsCapture())
		throw std::runtime_error("Could not start the requested bounded diagnostics capture.");
	PushLayer(std::make_unique<ExampleLayer>(std::move(Configuration), EditorControlEnabled));
}

std::unique_ptr<PulseForge::Application> PulseForge::CreateApplication(int ArgumentCount, char** Arguments)
{
	auto Parsed = ParseArguments(ArgumentCount, Arguments);
	return std::make_unique<PulseForgeGameApp>(std::move(Parsed.Configuration), Parsed.EditorControlEnabled);
}
