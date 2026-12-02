#include "Editor/EditorMcpSceneTools.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace PulseForgeEditor
{
	namespace
	{
		using Json = nlohmann::json;
		constexpr size_t MaximumArgumentBytes = 64u * 1024u;
		constexpr size_t MaximumListedAssets = 256;
		constexpr size_t MaximumListedEntities = 256;
		constexpr size_t MaximumEntityNameBytes = 256;

		[[nodiscard]] std::expected<Json, std::string> ParseArguments(std::string_view Text)
		{
			if (Text.size() > MaximumArgumentBytes) return std::unexpected("MCP tool arguments exceed the 64 KiB limit.");
			try
			{
				Json Value = Json::parse(Text);
				if (!Value.is_object()) return std::unexpected("MCP tool arguments must be a JSON object.");
				return Value;
			}
			catch (const Json::exception& Exception)
			{
				return std::unexpected(std::string("Invalid MCP tool arguments: ") + Exception.what());
			}
		}

		[[nodiscard]] std::expected<uint64_t, std::string> ReadRevision(const Json& Arguments)
		{
			const auto It = Arguments.find("expectedRevision");
			if (It == Arguments.end() || (!It->is_number_unsigned() && !It->is_number_integer()))
				return std::unexpected("expectedRevision must be an unsigned integer from the current scene inspection.");
			if (It->is_number_unsigned()) return It->get<uint64_t>();
			if (It->is_number_integer())
			{
				const int64_t Value = It->get<int64_t>();
				if (Value < 0) return std::unexpected("expectedRevision cannot be negative.");
				return static_cast<uint64_t>(Value);
			}
			return It->get<uint64_t>();
		}

		[[nodiscard]] std::expected<glm::vec3, std::string> ReadVector3(const Json& Value, std::string_view Name)
		{
			if (!Value.is_array() || Value.size() != 3)
				return std::unexpected(std::string(Name) + " must be an array of exactly three finite numbers.");
			glm::vec3 Result{};
			for (size_t Index = 0; Index < 3; ++Index)
			{
				if (!Value[Index].is_number())
					return std::unexpected(std::string(Name) + " must contain only finite numbers.");
				const double Component = Value[Index].get<double>();
				if (!std::isfinite(Component) || std::abs(Component) > std::numeric_limits<float>::max())
					return std::unexpected(std::string(Name) + " contains a non-finite or unrepresentable value.");
				Result[static_cast<glm::length_t>(Index)] = static_cast<float>(Component);
			}
			return Result;
		}

		[[nodiscard]] std::expected<void, std::string> CheckSceneIdentity(
			const EditorMcpSceneToolContext& Context, const Json& Arguments)
		{
			if (!Context.Project || !Context.Scene || !Context.SceneAsset || !Context.History || !Context.Workspace)
				return std::unexpected("The selected project does not have an editable managed scene open.");
			if (!Arguments.contains("projectId") || !Arguments["projectId"].is_string() ||
				Arguments["projectId"].get<std::string>() != Context.Project->GetDescription().ID.ToString())
				return std::unexpected("projectId is missing or does not match the explicitly selected project.");
			if (!Arguments.contains("sceneId") || !Arguments["sceneId"].is_string() ||
				Arguments["sceneId"].get<std::string>() != Context.SceneAsset->ToString())
				return std::unexpected("sceneId is missing or does not match the currently open scene.");
			if (Context.RuntimeActive) return std::unexpected("Scene authoring commands are unavailable while Play mode is active.");
			return {};
		}

		[[nodiscard]] std::expected<void, std::string> CheckRevision(
			const EditorMcpSceneToolContext& Context, const Json& Arguments)
		{
			if (!Context.History) return std::unexpected("There is no active scene history owner.");
			auto Revision = ReadRevision(Arguments);
			if (!Revision) return std::unexpected(Revision.error());
			if (*Revision != Context.History->GetRevision())
				return std::unexpected("The scene revision is stale; inspect the scene again before retrying the edit.");
			return {};
		}

		[[nodiscard]] Json RevisionState(const EditorMcpSceneToolContext& Context)
		{
			return { { "revision", Context.History ? Context.History->GetRevision() : 0 },
				{ "dirty", Context.History && Context.History->IsDirty() },
				{ "canUndo", Context.History && Context.History->CanUndo() },
				{ "canRedo", Context.History && Context.History->CanRedo() } };
		}

		[[nodiscard]] std::expected<void, std::string> RunSceneEdit(
			const EditorMcpSceneToolContext& Context, std::string Description,
			const std::function<std::expected<void, PulseForge::SceneError>()>& Operation)
		{
			if (!Context.Scene || !Context.History || !Context.Workspace)
				return std::unexpected("There is no editable scene history context.");
			return Context.History->Run(Context.Scene, *Context.Workspace, Context.RuntimeActive, 0, [] { return 0u; },
				std::move(Description), Operation, Context.RestoreState);
		}

		[[nodiscard]] std::expected<std::string, std::string> SerializeResult(Json Result)
		{
			try { return Result.dump(); }
			catch (const Json::exception& Exception)
			{
				return std::unexpected(std::string("Could not encode MCP tool result: ") + Exception.what());
			}
		}
	} // namespace

	std::vector<EditorMcpToolDefinition> EditorMcpSceneTools::GetDefinitions()
	{
		return {
			{ "project.inspect", "Inspect project", "Identify the explicitly selected project and its startup scene.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "assets.list", "List assets", "List project-relative asset identities and paths, bounded to 256 records.",
				R"({"type":"object","properties":{"limit":{"type":"integer","minimum":1,"maximum":256}},"additionalProperties":false})" },
			{ "scene.inspect", "Inspect scene", "Inspect entities, transforms, scene revision and supported editable properties.",
				R"({"type":"object","properties":{"limit":{"type":"integer","minimum":1,"maximum":256}},"additionalProperties":false})" },
			{ "scene.create_entity", "Create entity", "Create an entity through the active scene history transaction.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"name":{"type":"string","maxLength":256}},"required":["projectId","sceneId","expectedRevision","name"],"additionalProperties":false})" },
			{ "entity.set_transform", "Set entity transform", "Set local translation, rotation quaternion and scale in one undoable edit.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"entityId":{"type":"string"},"translation":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"rotation":{"type":"array","items":{"type":"number"},"minItems":4,"maxItems":4},"scale":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3}},"required":["projectId","sceneId","expectedRevision","entityId","translation","rotation","scale"],"additionalProperties":false})" },
			{ "entity.set_name", "Rename entity", "Rename an entity through the active scene history transaction.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"entityId":{"type":"string"},"name":{"type":"string","maxLength":256}},"required":["projectId","sceneId","expectedRevision","entityId","name"],"additionalProperties":false})" },
			{ "scene.save", "Save scene", "Save the current managed scene using the normal SceneAssetService and savepoint path.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0}},"required":["projectId","sceneId","expectedRevision"],"additionalProperties":false})" },
			{ "history.undo", "Undo scene edit", "Undo one scene command and update the authoritative savepoint state.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0}},"required":["projectId","sceneId","expectedRevision"],"additionalProperties":false})" },
			{ "history.redo", "Redo scene edit", "Redo one scene command and update the authoritative savepoint state.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0}},"required":["projectId","sceneId","expectedRevision"],"additionalProperties":false})" }
		};
	}

	std::expected<std::string, std::string> EditorMcpSceneTools::Handle(
		const EditorMcpSceneToolContext& Context, std::string_view ToolName, std::string_view ArgumentsJson)
	{
		auto Parsed = ParseArguments(ArgumentsJson);
		if (!Parsed) return std::unexpected(Parsed.error());
		const Json& Arguments = *Parsed;
		if (ToolName == "project.inspect")
		{
			if (!Context.Project) return std::unexpected("No explicitly selected project is open.");
			return SerializeResult({ { "projectId", Context.Project->GetDescription().ID.ToString() },
				{ "name", Context.Project->GetDescription().Name },
				{ "projectFile", Context.Project->GetFilePath().filename().generic_string() },
				{ "startupSceneId", Context.Project->GetDescription().StartScene
					? Json(Context.Project->GetDescription().StartScene->ToString()) : Json(nullptr) },
				{ "assetCount", Context.Project->GetAssetRegistry().GetAssetCount() },
				{ "sceneId", Context.SceneAsset ? Json(Context.SceneAsset->ToString()) : Json(nullptr) },
				{ "sceneRevision", Context.History ? Context.History->GetRevision() : 0 },
				{ "runtimeActive", Context.RuntimeActive } });
		}
		if (ToolName == "assets.list")
		{
			if (!Context.Project) return std::unexpected("No explicitly selected project is open.");
			size_t Limit = 100;
			if (Arguments.contains("limit"))
			{
				if (!Arguments["limit"].is_number_integer()) return std::unexpected("limit must be an integer from 1 through 256.");
				const Json& Value = Arguments["limit"];
				const uint64_t Requested = Value.is_number_unsigned() ? Value.get<uint64_t>() :
					(Value.get<int64_t>() < 0 ? 0 : static_cast<uint64_t>(Value.get<int64_t>()));
				if (Requested < 1 || Requested > MaximumListedAssets)
					return std::unexpected("limit must be an integer from 1 through 256.");
				Limit = static_cast<size_t>(Requested);
			}
			const auto Assets = Context.Project->GetAssetRegistry().GetAssets(Limit);
			Json Records = Json::array();
			for (const PulseForge::AssetRecord& Asset : Assets)
				Records.push_back({ { "assetId", Asset.ID.ToString() }, { "path", Asset.ProjectRelativePath.generic_string() },
					{ "extension", Asset.ProjectRelativePath.extension().generic_string() } });
			return SerializeResult({ { "assets", std::move(Records) },
				{ "total", Context.Project->GetAssetRegistry().GetAssetCount() },
				{ "truncated", Context.Project->GetAssetRegistry().GetAssetCount() > Assets.size() } });
		}
		if (ToolName == "scene.inspect")
		{
			if (!Context.Project || !Context.Scene || !Context.SceneAsset || !Context.History)
				return std::unexpected("No managed scene is open in the explicitly selected project.");
			size_t Limit = 100;
			if (Arguments.contains("limit"))
			{
				if (!Arguments["limit"].is_number_integer()) return std::unexpected("limit must be an integer from 1 through 256.");
				const Json& Value = Arguments["limit"];
				const uint64_t Requested = Value.is_number_unsigned() ? Value.get<uint64_t>() :
					(Value.get<int64_t>() < 0 ? 0 : static_cast<uint64_t>(Value.get<int64_t>()));
				if (Requested < 1 || Requested > MaximumListedEntities)
					return std::unexpected("limit must be an integer from 1 through 256.");
				Limit = static_cast<size_t>(Requested);
			}
			const auto Entities = Context.Scene->GetEntities();
			Json Records = Json::array();
			for (size_t Index = 0; Index < (std::min)(Entities.size(), Limit); ++Index)
			{
				const PulseForge::Entity& Entity = Entities[Index];
				auto Tag = Entity.GetTag();
				auto Transform = Entity.GetTransform();
				if (!Tag || !Transform) return std::unexpected("The scene contains an entity with unreadable core components.");
				Records.push_back({ { "entityId", Entity.GetUUID().ToString() }, { "name", Tag->Name },
					{ "transform", { { "translation", { Transform->Translation.x, Transform->Translation.y, Transform->Translation.z } },
						{ "rotation", { Transform->Rotation.w, Transform->Rotation.x, Transform->Rotation.y, Transform->Rotation.z } },
						{ "scale", { Transform->Scale.x, Transform->Scale.y, Transform->Scale.z } } } },
					{ "editableProperties", Json::array({ "tag.name", "transform.translation", "transform.rotation", "transform.scale" }) } });
			}
			Json Result = { { "sceneId", Context.SceneAsset->ToString() }, { "entities", std::move(Records) },
				{ "entityCount", Entities.size() }, { "truncated", Entities.size() > Limit } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "scene.create_entity" || ToolName == "entity.set_transform" || ToolName == "entity.set_name" ||
			ToolName == "scene.save" || ToolName == "history.undo" || ToolName == "history.redo")
		{
			if (auto Identity = CheckSceneIdentity(Context, Arguments); !Identity) return std::unexpected(Identity.error());
			if (auto Revision = CheckRevision(Context, Arguments); !Revision) return std::unexpected(Revision.error());
		}

		if (ToolName == "scene.create_entity")
		{
			if (!Arguments.contains("name") || !Arguments["name"].is_string())
				return std::unexpected("name must be a string.");
			const std::string Name = Arguments["name"].get<std::string>();
			if (Name.empty() || Name.size() > MaximumEntityNameBytes || Name.find('\0') != std::string::npos)
				return std::unexpected("name must contain 1 to 256 bytes and no embedded NUL.");
			std::optional<PulseForge::UUID> CreatedID;
			auto Edit = RunSceneEdit(Context, "Create entity", [&]() -> std::expected<void, PulseForge::SceneError>
			{
				auto Created = Context.Scene->CreateEntity(Name);
				if (!Created) return std::unexpected(Created.error());
				CreatedID = Created->GetUUID();
				return {};
			});
			if (!Edit) return std::unexpected(Edit.error());
			Json Result = { { "created", true }, { "entityId", CreatedID->ToString() } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "entity.set_transform")
		{
			if (!Arguments.contains("entityId") || !Arguments["entityId"].is_string())
				return std::unexpected("entityId must be a UUID string.");
			auto Identifier = PulseForge::UUID::Parse(Arguments["entityId"].get<std::string>());
			if (!Identifier) return std::unexpected(Identifier.error().Message);
			if (!Arguments.contains("translation") || !Arguments.contains("rotation") || !Arguments.contains("scale"))
				return std::unexpected("translation, rotation and scale are all required.");
			auto Translation = ReadVector3(Arguments["translation"], "translation");
			auto Scale = ReadVector3(Arguments["scale"], "scale");
			if (!Translation) return std::unexpected(Translation.error());
			if (!Scale) return std::unexpected(Scale.error());
			const Json& RotationValue = Arguments["rotation"];
			if (!RotationValue.is_array() || RotationValue.size() != 4)
				return std::unexpected("rotation must be an array of exactly four finite numbers.");
			std::array<float, 4> RotationComponents{};
			for (size_t Index = 0; Index < RotationComponents.size(); ++Index)
			{
				if (!RotationValue[Index].is_number()) return std::unexpected("rotation must contain only finite numbers.");
				const double Component = RotationValue[Index].get<double>();
				if (!std::isfinite(Component) || std::abs(Component) > std::numeric_limits<float>::max())
					return std::unexpected("rotation contains a non-finite or unrepresentable value.");
				RotationComponents[Index] = static_cast<float>(Component);
			}
			const auto Target = Context.Scene->FindEntity(*Identifier);
			if (!Target) return std::unexpected("The entity does not exist in the current scene.");
			auto Current = Target->GetTransform();
			if (!Current) return std::unexpected(Current.error().Message);
			PulseForge::TransformComponent Proposed = *Current;
			Proposed.Translation = *Translation;
			Proposed.Rotation = glm::quat{ RotationComponents[0], RotationComponents[1], RotationComponents[2], RotationComponents[3] };
			Proposed.Scale = *Scale;
			if (Proposed.Translation == Current->Translation && Proposed.Rotation == Current->Rotation && Proposed.Scale == Current->Scale)
			{
				Json Result = { { "changed", false } };
				Result.update(RevisionState(Context));
				return SerializeResult(std::move(Result));
			}
			auto Edit = RunSceneEdit(Context, "Set entity transform", [&]() -> std::expected<void, PulseForge::SceneError>
			{
				return Target->SetTransform(Proposed);
			});
			if (!Edit) return std::unexpected(Edit.error());
			Json Result = { { "changed", true }, { "entityId", Identifier->ToString() } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "entity.set_name")
		{
			if (!Arguments.contains("entityId") || !Arguments["entityId"].is_string() ||
				!Arguments.contains("name") || !Arguments["name"].is_string())
				return std::unexpected("entityId and name must be strings.");
			auto Identifier = PulseForge::UUID::Parse(Arguments["entityId"].get<std::string>());
			if (!Identifier) return std::unexpected(Identifier.error().Message);
			const std::string Name = Arguments["name"].get<std::string>();
			if (Name.empty() || Name.size() > MaximumEntityNameBytes || Name.find('\0') != std::string::npos)
				return std::unexpected("name must contain 1 to 256 bytes and no embedded NUL.");
			const auto Target = Context.Scene->FindEntity(*Identifier);
			if (!Target) return std::unexpected("The entity does not exist in the current scene.");
			auto Tag = Target->GetTag();
			if (!Tag) return std::unexpected(Tag.error().Message);
			if (Tag->Name == Name)
			{
				Json Result = { { "changed", false } };
				Result.update(RevisionState(Context));
				return SerializeResult(std::move(Result));
			}
			Tag->Name = Name;
			auto Edit = RunSceneEdit(Context, "Rename entity", [&]() -> std::expected<void, PulseForge::SceneError>
			{
				return Target->SetTag(*Tag);
			});
			if (!Edit) return std::unexpected(Edit.error());
			Json Result = { { "changed", true }, { "entityId", Identifier->ToString() } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "scene.save")
		{
			if (!Context.SaveScene) return std::unexpected("The scene save service is unavailable.");
			auto Saved = Context.SaveScene();
			if (!Saved) return std::unexpected(Saved.error());
			Json Result = { { "saved", true } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}
		if (ToolName == "history.undo" || ToolName == "history.redo")
		{
			auto Changed = ToolName == "history.undo"
				? Context.History->Undo(Context.Scene, *Context.Workspace, Context.RuntimeActive, Context.RestoreState)
				: Context.History->Redo(Context.Scene, *Context.Workspace, Context.RuntimeActive, Context.RestoreState);
			if (!Changed) return std::unexpected(Changed.error());
			Json Result = { { "changed", *Changed } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}
		return std::unexpected("Unknown PulseForge scene tool: " + std::string(ToolName));
	}
} // namespace PulseForgeEditor
