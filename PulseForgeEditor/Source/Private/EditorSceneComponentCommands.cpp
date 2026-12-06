#include "Editor/EditorSceneComponentCommands.h"

#include "Scene/Components/AudioListenerComponent.h"
#include "Scene/Components/AudioSourceComponent.h"
#include "Scene/Components/BlueprintComponent.h"
#include "Scene/Components/BoxColliderComponent.h"
#include "Scene/Components/CameraComponent.h"
#include "Scene/Components/DirectionalLightComponent.h"
#include "Scene/Components/EnvironmentLightComponent.h"
#include "Scene/Components/MeshRendererComponent.h"
#include "Scene/Components/PointLightComponent.h"
#include "Scene/Components/RigidbodyComponent.h"
#include "Scene/Components/RuntimeUICanvasComponent.h"
#include "Scene/Components/ScriptComponent.h"
#include "Scene/Components/SpotLightComponent.h"

#include <algorithm>
#include <array>
#include <functional>
#include <utility>

namespace PulseForgeEditor
{
	namespace
	{
		using namespace PulseForge;

		constexpr std::array ComponentOptions{
			EditorSceneComponentAddOption{ "camera", "Camera", std::nullopt },
			EditorSceneComponentAddOption{ "directionalLight", "Directional Light", std::nullopt },
			EditorSceneComponentAddOption{ "environmentLight", "Environment Light", AssetFileType::Environment },
			EditorSceneComponentAddOption{ "pointLight", "Point Light", std::nullopt },
			EditorSceneComponentAddOption{ "spotLight", "Spot Light", std::nullopt },
			EditorSceneComponentAddOption{ "meshRenderer", "Mesh Renderer", AssetFileType::Mesh },
			EditorSceneComponentAddOption{ "rigidbody", "Rigidbody", std::nullopt },
			EditorSceneComponentAddOption{ "physics.collider", "Collider", std::nullopt },
			EditorSceneComponentAddOption{ "audioSource", "Audio Source", AssetFileType::Audio },
			EditorSceneComponentAddOption{ "audioListener", "Audio Listener", std::nullopt },
			EditorSceneComponentAddOption{ "script", "Script", AssetFileType::Script },
			EditorSceneComponentAddOption{ "runtimeUI", "Runtime UI Canvas", AssetFileType::RuntimeUI },
			EditorSceneComponentAddOption{ "blueprint", "Blueprint", AssetFileType::Blueprint }
		};

		template <typename T>
		[[nodiscard]] std::expected<bool, std::string> IsPresent(std::expected<std::optional<T>, SceneError> Result)
		{
			if (!Result) return std::unexpected(Result.error().Message);
			return Result->has_value();
		}

		[[nodiscard]] std::expected<bool, std::string> IsPresent(const Entity& EntityValue, std::string_view ComponentID)
		{
			if (ComponentID == "camera") return IsPresent(EntityValue.GetCamera());
			if (ComponentID == "directionalLight") return IsPresent(EntityValue.GetDirectionalLight());
			if (ComponentID == "environmentLight") return IsPresent(EntityValue.GetEnvironmentLight());
			if (ComponentID == "pointLight") return IsPresent(EntityValue.GetPointLight());
			if (ComponentID == "spotLight") return IsPresent(EntityValue.GetSpotLight());
			if (ComponentID == "meshRenderer") return IsPresent(EntityValue.GetMeshRenderer());
			if (ComponentID == "rigidbody") return IsPresent(EntityValue.GetRigidbody());
			if (ComponentID == "physics.collider") return IsPresent(EntityValue.GetCollider());
			if (ComponentID == "audioSource") return IsPresent(EntityValue.GetAudioSource());
			if (ComponentID == "audioListener") return IsPresent(EntityValue.GetAudioListener());
			if (ComponentID == "script") return IsPresent(EntityValue.GetScript());
			if (ComponentID == "runtimeUI") return IsPresent(EntityValue.GetRuntimeUICanvas());
			if (ComponentID == "blueprint") return IsPresent(EntityValue.GetBlueprint());
			return std::unexpected("The requested component kind is not supported by the Editor.");
		}

		template <typename ResultType>
		[[nodiscard]] std::expected<void, std::string> Apply(ResultType Result)
		{
			if (!Result) return std::unexpected(Result.error().Message);
			return {};
		}

		template <typename T, typename Getter, typename Setter>
		[[nodiscard]] std::expected<void, std::string> MakePrimary(
			Scene& SceneValue, const Entity& Target, Getter Get, Setter Set, T Component)
		{
			std::vector<std::pair<Entity, T>> OtherPrimaries;
			for (const Entity& Candidate : SceneValue.GetEntities())
			{
				auto Existing = std::invoke(Get, Candidate);
				if (!Existing) return std::unexpected(Existing.error().Message);
				if (!Existing->has_value() || Candidate.GetUUID() == Target.GetUUID() || !(**Existing).IsPrimary) continue;
				T Updated = **Existing;
				Updated.IsPrimary = false;
				OtherPrimaries.emplace_back(Candidate, std::move(Updated));
			}
			for (const auto& [Candidate, Updated] : OtherPrimaries)
				if (auto Result = std::invoke(Set, Candidate, Updated); !Result)
					return std::unexpected(Result.error().Message);
			return Apply(std::invoke(Set, Target, Component));
		}
	} // namespace

	std::span<const EditorSceneComponentAddOption> EditorSceneComponentCommands::GetOptions() noexcept
	{
		return ComponentOptions;
	}

	const EditorSceneComponentAddOption* EditorSceneComponentCommands::FindOption(std::string_view ID) noexcept
	{
		const auto Found = std::find_if(ComponentOptions.begin(), ComponentOptions.end(),
			[&](const EditorSceneComponentAddOption& Option) { return Option.ID == ID; });
		return Found == ComponentOptions.end() ? nullptr : &*Found;
	}

	std::expected<void, std::string> EditorSceneComponentCommands::Validate(
		std::string_view ComponentID, const PulseForge::AssetRecord* Asset)
	{
		const EditorSceneComponentAddOption* Option = FindOption(ComponentID);
		if (!Option) return std::unexpected("The requested component kind is not supported by the Editor.");
		if (Option->RequiredAssetType)
		{
			if (!Asset) return std::unexpected(std::string(Option->Label) + " requires a registered project asset.");
			if (!PulseForge::HasAssetTypeExtension(Asset->ProjectRelativePath, *Option->RequiredAssetType))
				return std::unexpected("The selected asset has the wrong type for " + std::string(Option->Label) + ".");
		}
		else if (Asset)
			return std::unexpected(std::string(Option->Label) + " does not accept an asset reference.");
		return {};
	}

	std::expected<std::vector<const EditorSceneComponentAddOption*>, std::string>
		EditorSceneComponentCommands::GetAvailableOptions(const PulseForge::Entity& Entity)
	{
		if (!Entity.IsValid()) return std::unexpected("The target entity is no longer available.");
		std::vector<const EditorSceneComponentAddOption*> Result;
		for (const EditorSceneComponentAddOption& Option : ComponentOptions)
		{
			auto Present = IsPresent(Entity, Option.ID);
			if (!Present) return std::unexpected("Could not inspect " + std::string(Option.Label) + ": " + Present.error());
			if (!*Present) Result.push_back(&Option);
		}
		return Result;
	}

	std::expected<void, std::string> EditorSceneComponentCommands::Add(
		PulseForge::Scene& Scene, const PulseForge::Entity& Entity, std::string_view ComponentID,
		const PulseForge::AssetRecord* Asset)
	{
		using namespace PulseForge;
		const EditorSceneComponentAddOption* Option = FindOption(ComponentID);
		if (!Option) return std::unexpected("The requested component kind is not supported by the Editor.");
		if (auto Validated = Validate(ComponentID, Asset); !Validated) return Validated;
		const auto SceneEntity = Scene.FindEntity(Entity.GetUUID());
		if (!Entity.IsValid() || !SceneEntity || *SceneEntity != Entity)
			return std::unexpected("The target entity is no longer part of the active scene.");
		auto Present = IsPresent(Entity, ComponentID);
		if (!Present) return std::unexpected(Present.error());
		if (*Present) return std::unexpected(std::string(Option->Label) + " is already attached to this entity.");
		if (ComponentID == "camera")
		{
			CameraComponent Component;
			Component.IsPrimary = true;
			return MakePrimary(Scene, Entity, &Entity::GetCamera, &Entity::SetCamera, Component);
		}
		if (ComponentID == "directionalLight") return Apply(Entity.SetDirectionalLight(DirectionalLightComponent{}));
		if (ComponentID == "environmentLight")
		{
			EnvironmentLightComponent Component;
			Component.HdrImage = Asset->ID;
			return Apply(Entity.SetEnvironmentLight(Component));
		}
		if (ComponentID == "pointLight") return Apply(Entity.SetPointLight(PointLightComponent{}));
		if (ComponentID == "spotLight") return Apply(Entity.SetSpotLight(SpotLightComponent{}));
		if (ComponentID == "meshRenderer")
		{
			MeshRendererComponent Component;
			Component.MeshAsset = Asset->ID;
			return Apply(Entity.SetMeshRenderer(Component));
		}
		if (ComponentID == "rigidbody") return Apply(Entity.SetRigidbody(RigidbodyComponent{}));
		if (ComponentID == "physics.collider") return Apply(Entity.SetCollider(BoxColliderComponent{}));
		if (ComponentID == "audioSource")
		{
			AudioSourceComponent Component;
			Component.AudioAsset = Asset->ID;
			return Apply(Entity.SetAudioSource(Component));
		}
		if (ComponentID == "audioListener")
			return MakePrimary(Scene, Entity, &Entity::GetAudioListener, &Entity::SetAudioListener, AudioListenerComponent{});
		if (ComponentID == "script")
		{
			ScriptComponent Component;
			Component.ScriptAsset = Asset->ID;
			return Apply(Entity.SetScript(Component));
		}
		if (ComponentID == "runtimeUI") return Apply(Entity.SetRuntimeUICanvas(RuntimeUICanvasComponent{ Asset->ID, true }));
		if (ComponentID == "blueprint")
		{
			BlueprintComponent Component;
			Component.BlueprintAsset = Asset->ID;
			return Apply(Entity.SetBlueprint(Component));
		}
		return std::unexpected("The requested component kind is not supported by the Editor.");
	}
} // namespace PulseForgeEditor
