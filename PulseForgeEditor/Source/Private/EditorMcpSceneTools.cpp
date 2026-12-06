#include "Editor/EditorMcpSceneTools.h"
#include "Editor/EditorSceneComponentCommands.h"

#include "Assets/AssetTypes.h"
#include "Assets/PrefabAssetService.h"
#include "Assets/PrefabInstanceReconciler.h"
#include "Scene/PropertyMetadata.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <type_traits>

namespace PulseForgeEditor
{
	namespace
	{
		using Json = nlohmann::json;
		constexpr size_t MaximumArgumentBytes = 64u * 1024u;
		constexpr size_t MaximumListedAssets = 256;
		constexpr size_t MaximumListedEntities = 256;
		constexpr size_t MaximumEntityNameBytes = 256;
		constexpr size_t MaximumListedProperties = 256;
		constexpr size_t MaximumPropertyStringBytes = 16u * 1024u;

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

		[[nodiscard]] const char* PropertyTypeName(PulseForge::PropertyValueType Type) noexcept
		{
			using PulseForge::PropertyValueType;
			switch (Type)
			{
			case PropertyValueType::Boolean: return "boolean";
			case PropertyValueType::Float: return "float";
			case PropertyValueType::Vector3: return "vector3";
			case PropertyValueType::Quaternion: return "quaternion";
			case PropertyValueType::AssetId: return "assetId";
			case PropertyValueType::OptionalAssetId: return "optionalAssetId";
			case PropertyValueType::String: return "string";
			case PropertyValueType::UnsignedInteger: return "unsignedInteger";
			}
			return "unsupported";
		}

		[[nodiscard]] const char* PropertyReferenceKindName(PulseForge::PropertyReferenceKind Kind) noexcept
		{
			using PulseForge::PropertyReferenceKind;
			switch (Kind)
			{
			case PropertyReferenceKind::None: return "none";
			case PropertyReferenceKind::MeshAsset: return "mesh";
			case PropertyReferenceKind::MaterialAsset: return "material";
			case PropertyReferenceKind::ScriptAsset: return "script";
			case PropertyReferenceKind::BlueprintAsset: return "blueprint";
			}
			return "unsupported";
		}

		[[nodiscard]] const char* AssetFileTypeName(PulseForge::AssetFileType Type) noexcept
		{
			using PulseForge::AssetFileType;
			switch (Type)
			{
			case AssetFileType::Environment: return "environment";
			case AssetFileType::Mesh: return "mesh";
			case AssetFileType::Audio: return "audio";
			case AssetFileType::Script: return "script";
			case AssetFileType::RuntimeUI: return "runtimeUI";
			case AssetFileType::Blueprint: return "blueprint";
			default: return "unsupported";
			}
		}

		[[nodiscard]] std::expected<Json, std::string> SerializePropertyValue(const PulseForge::PropertyValue& Value)
		{
			return std::visit([](const auto& Typed) -> std::expected<Json, std::string>
			{
				using ValueType = std::decay_t<decltype(Typed)>;
				if constexpr (std::is_same_v<ValueType, bool> || std::is_same_v<ValueType, std::string> ||
					std::is_same_v<ValueType, uint32_t>) return Json(Typed);
				else if constexpr (std::is_same_v<ValueType, float>)
				{
					if (!std::isfinite(Typed)) return std::unexpected("The current property contains a non-finite float.");
					return Json(Typed);
				}
				else if constexpr (std::is_same_v<ValueType, glm::vec3>)
				{
					if (!std::isfinite(Typed.x) || !std::isfinite(Typed.y) || !std::isfinite(Typed.z))
						return std::unexpected("The current property contains a non-finite vector.");
					return Json::array({ Typed.x, Typed.y, Typed.z });
				}
				else if constexpr (std::is_same_v<ValueType, glm::quat>)
				{
					if (!std::isfinite(Typed.w) || !std::isfinite(Typed.x) || !std::isfinite(Typed.y) || !std::isfinite(Typed.z))
						return std::unexpected("The current property contains a non-finite quaternion.");
					return Json::array({ Typed.w, Typed.x, Typed.y, Typed.z });
				}
				else if constexpr (std::is_same_v<ValueType, PulseForge::AssetID>) return Json(Typed.ToString());
				else if constexpr (std::is_same_v<ValueType, std::optional<PulseForge::AssetID>>)
					return Typed ? Json(Typed->ToString()) : Json(nullptr);
				else return std::unexpected("The current property type is not supported by MCP.");
			}, Value);
		}

		[[nodiscard]] std::expected<float, std::string> ReadFiniteFloat(const Json& Value, std::string_view Name)
		{
			if (!Value.is_number()) return std::unexpected(std::string(Name) + " must be a finite number representable as float.");
			const double Number = Value.get<double>();
			if (!std::isfinite(Number) || std::abs(Number) > std::numeric_limits<float>::max())
				return std::unexpected(std::string(Name) + " must be finite and representable as float.");
			const float Narrowed = static_cast<float>(Number);
			if (!std::isfinite(Narrowed)) return std::unexpected(std::string(Name) + " is not representable as float.");
			return Narrowed;
		}

		[[nodiscard]] std::expected<glm::quat, std::string> ReadQuaternion(const Json& Value)
		{
			if (!Value.is_array() || Value.size() != 4)
				return std::unexpected("value must be an array of four finite quaternion components (w, x, y, z).");
			std::array<float, 4> Components{};
			for (size_t Index = 0; Index < Components.size(); ++Index)
			{
				auto Component = ReadFiniteFloat(Value[Index], "value");
				if (!Component) return std::unexpected(Component.error());
				Components[Index] = *Component;
			}
			return glm::quat{ Components[0], Components[1], Components[2], Components[3] };
		}

		[[nodiscard]] std::expected<uint32_t, std::string> ReadUnsignedProperty(const Json& Value)
		{
			if (!Value.is_number_integer()) return std::unexpected("value must be an unsigned 32-bit integer.");
			if (Value.is_number_unsigned())
			{
				const uint64_t Number = Value.get<uint64_t>();
				if (Number > std::numeric_limits<uint32_t>::max())
					return std::unexpected("value exceeds the unsigned 32-bit range.");
				return static_cast<uint32_t>(Number);
			}
			const int64_t Number = Value.get<int64_t>();
			if (Number < 0 || static_cast<uint64_t>(Number) > std::numeric_limits<uint32_t>::max())
				return std::unexpected("value is outside the unsigned 32-bit range.");
			return static_cast<uint32_t>(Number);
		}

		[[nodiscard]] std::expected<PulseForge::PropertyValue, std::string> ReadPropertyValue(
			PulseForge::PropertyValueType Type, const Json& Value)
		{
			using PulseForge::PropertyValue;
			using PulseForge::PropertyValueType;
			switch (Type)
			{
			case PropertyValueType::Boolean:
				if (!Value.is_boolean()) return std::unexpected("value must be a boolean.");
				return PropertyValue{ Value.get<bool>() };
			case PropertyValueType::Float:
			{
				auto Number = ReadFiniteFloat(Value, "value");
				if (!Number) return std::unexpected(Number.error());
				return PropertyValue{ *Number };
			}
			case PropertyValueType::Vector3:
			{
				auto Vector = ReadVector3(Value, "value");
				if (!Vector) return std::unexpected(Vector.error());
				return PropertyValue{ *Vector };
			}
			case PropertyValueType::Quaternion:
			{
				auto Rotation = ReadQuaternion(Value);
				if (!Rotation) return std::unexpected(Rotation.error());
				return PropertyValue{ *Rotation };
			}
			case PropertyValueType::AssetId:
			case PropertyValueType::OptionalAssetId:
			{
				if (Type == PropertyValueType::OptionalAssetId && Value.is_null())
					return PropertyValue{ std::optional<PulseForge::AssetID>{} };
				if (!Value.is_string()) return std::unexpected("value must be an asset UUID string or null for an optional reference.");
				auto Identifier = PulseForge::AssetID::Parse(Value.get<std::string>());
				if (!Identifier) return std::unexpected(Identifier.error().Message);
				if (Type == PropertyValueType::AssetId) return PropertyValue{ *Identifier };
				return PropertyValue{ std::optional<PulseForge::AssetID>{ *Identifier } };
			}
			case PropertyValueType::String:
				if (!Value.is_string() || Value.get_ref<const std::string&>().size() > MaximumPropertyStringBytes ||
					Value.get_ref<const std::string&>().find('\0') != std::string::npos)
					return std::unexpected("value must be a string up to 16 KiB with no embedded NUL.");
				return PropertyValue{ Value.get<std::string>() };
			case PropertyValueType::UnsignedInteger:
			{
				auto Number = ReadUnsignedProperty(Value);
				if (!Number) return std::unexpected(Number.error());
				return PropertyValue{ *Number };
			}
			}
			return std::unexpected("The property type is not supported by MCP.");
		}

		[[nodiscard]] std::optional<PulseForge::AssetFileType> ReferenceAssetType(
			PulseForge::PropertyReferenceKind Kind) noexcept
		{
			using PulseForge::AssetFileType;
			using PulseForge::PropertyReferenceKind;
			switch (Kind)
			{
			case PropertyReferenceKind::None: return std::nullopt;
			case PropertyReferenceKind::MeshAsset: return AssetFileType::Mesh;
			case PropertyReferenceKind::MaterialAsset: return AssetFileType::Material;
			case PropertyReferenceKind::ScriptAsset: return AssetFileType::Script;
			case PropertyReferenceKind::BlueprintAsset: return AssetFileType::Blueprint;
			}
			return std::nullopt;
		}

		[[nodiscard]] std::expected<void, std::string> ValidatePropertyReference(
			const PulseForge::Project& ProjectValue, const PulseForge::PropertyDescriptor& Descriptor,
			const PulseForge::PropertyValue& Value)
		{
			const auto RequiredType = ReferenceAssetType(Descriptor.ReferenceKind);
			if (!RequiredType) return {};
			std::optional<PulseForge::AssetID> Identifier;
			if (const auto* Required = std::get_if<PulseForge::AssetID>(&Value)) Identifier = *Required;
			else if (const auto* Optional = std::get_if<std::optional<PulseForge::AssetID>>(&Value)) Identifier = *Optional;
			else return std::unexpected("The property value does not match its asset-reference policy.");
			if (!Identifier) return {};
			const auto Asset = ProjectValue.GetAssetRegistry().Find(*Identifier);
			if (!Asset || !PulseForge::HasAssetTypeExtension(Asset->ProjectRelativePath, *RequiredType))
				return std::unexpected("value must identify a registered asset of type " +
					std::string(PropertyReferenceKindName(Descriptor.ReferenceKind)) + ".");
			return {};
		}

		[[nodiscard]] bool IsMissingComponent(const PulseForge::PropertyAccessError& Error) noexcept
		{
			return Error.Code == PulseForge::PropertyAccessErrorCode::MissingComponent;
		}

		[[nodiscard]] Json PropertyDescriptorResult(std::string_view ComponentId, std::string_view PropertyId,
			std::string_view Label, PulseForge::PropertyValueType Type, std::string_view Units, bool Editable,
			const PulseForge::PropertyValue& Value, std::optional<float> Minimum = {}, std::optional<float> Maximum = {},
			PulseForge::PropertyReferenceKind ReferenceKind = PulseForge::PropertyReferenceKind::None)
		{
			auto SerializedValue = SerializePropertyValue(Value);
			Json Result = { { "componentId", ComponentId }, { "propertyId", PropertyId }, { "label", Label },
				{ "type", PropertyTypeName(Type) }, { "units", Units }, { "editable", Editable },
				{ "referenceKind", PropertyReferenceKindName(ReferenceKind) },
				{ "value", SerializedValue ? std::move(*SerializedValue) : Json(nullptr) } };
			if (Minimum) Result["minimum"] = *Minimum;
			if (Maximum) Result["maximum"] = *Maximum;
			if (!SerializedValue) Result["readError"] = SerializedValue.error();
			return Result;
		}

		[[nodiscard]] std::expected<void, std::string> CheckSceneDocumentIdentity(
			const EditorMcpSceneToolContext& Context, const Json& Arguments);

		[[nodiscard]] std::expected<void, std::string> CheckSceneIdentity(
			const EditorMcpSceneToolContext& Context, const Json& Arguments)
		{
			if (auto Identity = CheckSceneDocumentIdentity(Context, Arguments); !Identity) return Identity;
			if (Context.RuntimeActive) return std::unexpected("Scene authoring commands are unavailable while Play mode is active.");
			return {};
		}

		[[nodiscard]] std::expected<void, std::string> CheckSceneDocumentIdentity(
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
			{ "project.open", "Open project in workspace", "Open a project file beneath the MCP workspace root captured at session start. Unsaved Editor work must be saved first.",
				R"({"type":"object","properties":{"projectId":{"type":"string","minLength":36,"maxLength":36},"projectFile":{"type":"string","minLength":1,"maxLength":4096}},"required":["projectId","projectFile"],"additionalProperties":false})" },
			{ "project.create", "Create project in workspace", "Create an Empty or Starter3D project beneath the MCP workspace root through the Editor project creation service.",
				R"({"type":"object","properties":{"projectId":{"type":"string","minLength":36,"maxLength":36},"projectFile":{"type":"string","minLength":1,"maxLength":4096},"template":{"type":"string","enum":["empty","starter3D"]}},"required":["projectId","projectFile","template"],"additionalProperties":false})" },
			{ "assets.list", "List assets", "List project-relative asset identities and paths, bounded to 256 records.",
				R"({"type":"object","properties":{"limit":{"type":"integer","minimum":1,"maximum":256}},"additionalProperties":false})" },
			{ "assets.import_file", "Import asset file", "Copy an explicitly selected regular file into the active project through the Editor asset import service.",
				R"({"type":"object","properties":{"projectId":{"type":"string","minLength":36,"maxLength":36},"sourcePath":{"type":"string","minLength":1,"maxLength":4096},"destinationPath":{"type":"string","minLength":1,"maxLength":4096}},"required":["projectId","sourcePath","destinationPath"],"additionalProperties":false})" },
			{ "scene.inspect", "Inspect scene", "Inspect entities, transforms, scene revision and supported editable properties.",
				R"({"type":"object","properties":{"limit":{"type":"integer","minimum":1,"maximum":256}},"additionalProperties":false})" },
			{ "entity.properties.inspect", "Inspect entity properties", "Discover current editor-visible component values and their property metadata.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"entityId":{"type":"string"},"limit":{"type":"integer","minimum":1,"maximum":256}},"required":["projectId","sceneId","entityId"],"additionalProperties":false})" },
			{ "entity.components.available", "List addable components", "Discover which existing Inspector component types can be added to this local scene entity and which managed asset type each one requires.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"entityId":{"type":"string"}},"required":["projectId","sceneId","entityId"],"additionalProperties":false})" },
			{ "entity.component.add", "Add entity component", "Add one supported Inspector component through the active scene history transaction. Asset-backed component types require a registered assetId. Linked Prefab component overrides are not supported.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"entityId":{"type":"string"},"componentId":{"type":"string","enum":["camera","directionalLight","environmentLight","pointLight","spotLight","meshRenderer","rigidbody","physics.collider","audioSource","audioListener","script","runtimeUI","blueprint"]},"assetId":{"type":"string"}},"required":["projectId","sceneId","expectedRevision","entityId","componentId"],"additionalProperties":false})" },
			{ "scene.create_entity", "Create entity", "Create an entity through the active scene history transaction.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"name":{"type":"string","maxLength":256}},"required":["projectId","sceneId","expectedRevision","name"],"additionalProperties":false})" },
			{ "prefab.instantiate", "Instantiate Prefab", "Create a linked instance of a registered project Prefab in the active scene.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"prefabAssetId":{"type":"string"}},"required":["projectId","sceneId","expectedRevision","prefabAssetId"],"additionalProperties":false})" },
			{ "entity.property.set", "Set entity property", "Edit a discovered component property through scene validation, prefab overrides and authoritative history.",
				R"({"type":"object","properties":{"projectId":{"type":"string"},"sceneId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"entityId":{"type":"string"},"componentId":{"type":"string","maxLength":128},"propertyId":{"type":"string","maxLength":128},"value":{}},"required":["projectId","sceneId","expectedRevision","entityId","componentId","propertyId","value"],"additionalProperties":false})" },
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
		if (ToolName == "project.open")
		{
			if (!Context.Project) return std::unexpected("No explicitly selected project is open.");
			if (!Arguments.contains("projectId") || !Arguments["projectId"].is_string())
				return std::unexpected("projectId must match the currently selected project.");
			auto ExpectedProjectID = PulseForge::UUID::Parse(Arguments["projectId"].get<std::string>());
			if (!ExpectedProjectID || *ExpectedProjectID != Context.Project->GetDescription().ID)
				return std::unexpected("The selected project changed; inspect it again before opening another project.");
			if (!Arguments.contains("projectFile") || !Arguments["projectFile"].is_string())
				return std::unexpected("projectFile must be relative to the MCP workspace root.");
			const std::string& ProjectFileText = Arguments["projectFile"].get_ref<const std::string&>();
			if (ProjectFileText.empty() || ProjectFileText.size() > 4096)
				return std::unexpected("projectFile must be a workspace-relative path no longer than 4096 bytes.");
			if (ProjectFileText.find('\0') != std::string::npos || ProjectFileText.find(':') != std::string::npos)
				return std::unexpected("projectFile cannot contain NUL or drive/stream separators.");
			const std::filesystem::path RelativeProjectFile = std::filesystem::u8path(ProjectFileText);
			if (RelativeProjectFile.is_absolute() || RelativeProjectFile.has_root_name() || RelativeProjectFile.has_root_directory())
				return std::unexpected("projectFile must stay beneath the MCP workspace root.");
			for (const auto& Part : RelativeProjectFile)
				if (Part == "..") return std::unexpected("projectFile cannot escape the selected project root.");
			if (!PulseForge::HasAssetTypeExtension(RelativeProjectFile, PulseForge::AssetFileType::Project))
				return std::unexpected("projectFile must name a .pfproj file.");
			if (!Context.OpenProject) return std::unexpected("The Editor project-opening service is unavailable.");
			auto Opened = Context.OpenProject(ProjectFileText);
			if (!Opened) return std::unexpected(Opened.error());
			return SerializeResult({ { "opened", true }, { "projectFile", RelativeProjectFile.generic_string() } });
		}
		if (ToolName == "project.create")
		{
			if (!Context.Project) return std::unexpected("No explicitly selected project is open.");
			if (!Arguments.contains("projectId") || !Arguments["projectId"].is_string())
				return std::unexpected("projectId must match the currently selected project.");
			auto ExpectedProjectID = PulseForge::UUID::Parse(Arguments["projectId"].get<std::string>());
			if (!ExpectedProjectID || *ExpectedProjectID != Context.Project->GetDescription().ID)
				return std::unexpected("The selected project changed; inspect it again before creating another project.");
			if (!Arguments.contains("projectFile") || !Arguments["projectFile"].is_string())
				return std::unexpected("projectFile must be relative to the MCP workspace root.");
			const std::string& ProjectFileText = Arguments["projectFile"].get_ref<const std::string&>();
			if (ProjectFileText.empty() || ProjectFileText.size() > 4096)
				return std::unexpected("projectFile must be a workspace-relative path no longer than 4096 bytes.");
			if (ProjectFileText.find('\0') != std::string::npos || ProjectFileText.find(':') != std::string::npos)
				return std::unexpected("projectFile cannot contain NUL or drive/stream separators.");
			const std::filesystem::path RelativeProjectFile = std::filesystem::u8path(ProjectFileText);
			if (RelativeProjectFile.is_absolute() || RelativeProjectFile.has_root_name() || RelativeProjectFile.has_root_directory())
				return std::unexpected("projectFile must stay beneath the MCP workspace root.");
			for (const auto& Part : RelativeProjectFile)
				if (Part == "..") return std::unexpected("projectFile cannot escape the MCP workspace root.");
			if (!PulseForge::HasAssetTypeExtension(RelativeProjectFile, PulseForge::AssetFileType::Project))
				return std::unexpected("projectFile must name a .pfproj file.");
			if (!Arguments.contains("template") || !Arguments["template"].is_string())
				return std::unexpected("template must be 'empty' or 'starter3D'.");
			const std::string& Template = Arguments["template"].get_ref<const std::string&>();
			if (Template != "empty" && Template != "starter3D")
				return std::unexpected("template must be 'empty' or 'starter3D'.");
			if (!Context.CreateProject) return std::unexpected("The Editor project-creation service is unavailable.");
			auto Created = Context.CreateProject(ProjectFileText, Template);
			if (!Created) return std::unexpected(Created.error());
			return SerializeResult({ { "created", true }, { "projectFile", RelativeProjectFile.generic_string() },
				{ "template", Template } });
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
		if (ToolName == "assets.import_file")
		{
			if (!Context.Project) return std::unexpected("No explicitly selected project is open.");
			if (!Arguments.contains("projectId") || !Arguments["projectId"].is_string())
				return std::unexpected("projectId must match the currently selected project.");
			auto ExpectedProjectID = PulseForge::UUID::Parse(Arguments["projectId"].get<std::string>());
			if (!ExpectedProjectID || *ExpectedProjectID != Context.Project->GetDescription().ID)
				return std::unexpected("The selected project changed; inspect it again before importing an asset.");
			if (!Arguments.contains("sourcePath") || !Arguments["sourcePath"].is_string() ||
				!Arguments.contains("destinationPath") || !Arguments["destinationPath"].is_string())
				return std::unexpected("sourcePath and destinationPath must be strings.");
			const std::string& SourceText = Arguments["sourcePath"].get_ref<const std::string&>();
			const std::string& DestinationText = Arguments["destinationPath"].get_ref<const std::string&>();
			if (SourceText.empty() || SourceText.size() > 4096 || SourceText.find('\0') != std::string::npos)
				return std::unexpected("sourcePath must be an absolute path no longer than 4096 bytes and contain no NUL.");
			if (DestinationText.empty() || DestinationText.size() > 4096 || DestinationText.find('\0') != std::string::npos ||
				DestinationText.find(':') != std::string::npos)
				return std::unexpected("destinationPath must be a project-relative path no longer than 4096 bytes.");
			const std::filesystem::path SourcePath = std::filesystem::u8path(SourceText);
			const std::filesystem::path DestinationPath = std::filesystem::u8path(DestinationText);
			if (!SourcePath.is_absolute()) return std::unexpected("sourcePath must be an absolute file path.");
			if (DestinationPath.is_absolute() || DestinationPath.has_root_name() || DestinationPath.has_root_directory())
				return std::unexpected("destinationPath must stay beneath the selected project.");
			for (const auto& Part : DestinationPath)
				if (Part == "..") return std::unexpected("destinationPath cannot escape the selected project.");
			if (!Context.ImportAsset) return std::unexpected("The Editor asset import service is unavailable.");
			auto Imported = Context.ImportAsset(SourcePath, DestinationPath);
			if (!Imported)
			{
				std::string Message = "Asset import failed: " + Imported.error().Message;
				if (!Imported.error().Path.empty()) Message += " Path: " + Imported.error().Path.generic_string() + ".";
				if (Imported.error().RecoveryPath)
					Message += " Recovery data: " + Imported.error().RecoveryPath->generic_string() + ".";
				if (Imported.error().CommittedAsset)
					Message += " The asset was committed with UUID " + Imported.error().CommittedAsset->ID.ToString() +
						"; do not retry the import.";
				return std::unexpected(std::move(Message));
			}
			return SerializeResult({ { "assetId", Imported->ID.ToString() },
				{ "projectRelativePath", Imported->ProjectRelativePath.generic_string() } });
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

		if (ToolName == "entity.properties.inspect")
		{
			if (auto Identity = CheckSceneDocumentIdentity(Context, Arguments); !Identity)
				return std::unexpected(Identity.error());
			if (!Arguments.contains("entityId") || !Arguments["entityId"].is_string())
				return std::unexpected("entityId must be a UUID string.");
			auto Identifier = PulseForge::UUID::Parse(Arguments["entityId"].get<std::string>());
			if (!Identifier) return std::unexpected(Identifier.error().Message);
			const auto Target = Context.Scene->FindEntity(*Identifier);
			if (!Target) return std::unexpected("The entity does not exist in the current scene.");
			size_t Limit = MaximumListedProperties;
			if (Arguments.contains("limit"))
			{
				if (!Arguments["limit"].is_number_integer())
					return std::unexpected("limit must be an integer from 1 through 256.");
				const Json& Value = Arguments["limit"];
				const uint64_t Requested = Value.is_number_unsigned() ? Value.get<uint64_t>() :
					(Value.get<int64_t>() < 0 ? 0 : static_cast<uint64_t>(Value.get<int64_t>()));
				if (Requested < 1 || Requested > MaximumListedProperties)
					return std::unexpected("limit must be an integer from 1 through 256.");
				Limit = static_cast<size_t>(Requested);
			}

			Json Properties = Json::array();
			size_t PropertyCount = 0;
			bool Truncated = false;
			const auto AppendProperty = [&](Json Property)
			{
				++PropertyCount;
				if (Properties.size() < Limit) Properties.push_back(std::move(Property));
				else Truncated = true;
			};
			for (const PulseForge::PropertyDescriptor& Descriptor : PulseForge::GetPropertyDescriptors())
			{
				if (!Descriptor.EditorVisible) continue;
				auto Value = PulseForge::ReadProperty(*Target, Descriptor.ComponentId, Descriptor.Id);
				if (!Value)
				{
					if (IsMissingComponent(Value.error())) continue;
					return std::unexpected("Could not inspect " + std::string(Descriptor.ComponentId) + "." +
						std::string(Descriptor.Id) + ": " + Value.error().Message);
				}
				AppendProperty(PropertyDescriptorResult(Descriptor.ComponentId, Descriptor.Id, Descriptor.Label,
					Descriptor.Type, Descriptor.Units, Descriptor.Editable, *Value, Descriptor.AdvisoryMinimum,
					Descriptor.AdvisoryMaximum, Descriptor.ReferenceKind));
			}
			for (const std::string_view DynamicComponent : { PulseForge::PropertyComponentIds::ScriptFloat,
				PulseForge::PropertyComponentIds::BlueprintFloat })
			{
				auto DynamicDescriptors = PulseForge::GetDynamicPropertyDescriptors(*Target, DynamicComponent);
				if (!DynamicDescriptors)
				{
					if (IsMissingComponent(DynamicDescriptors.error())) continue;
					return std::unexpected("Could not inspect " + std::string(DynamicComponent) + ": " +
						DynamicDescriptors.error().Message);
				}
				for (const PulseForge::DynamicPropertyDescriptor& Descriptor : *DynamicDescriptors)
				{
					auto Value = PulseForge::ReadProperty(*Target, Descriptor.ComponentId, Descriptor.Id);
					if (!Value) return std::unexpected("Could not inspect " + Descriptor.ComponentId + "." +
						Descriptor.Id + ": " + Value.error().Message);
					AppendProperty(PropertyDescriptorResult(Descriptor.ComponentId, Descriptor.Id, Descriptor.Label,
						Descriptor.Type, {}, Descriptor.Editable, *Value, Descriptor.HardMinimum, Descriptor.HardMaximum));
				}
			}
			auto Tag = Target->GetTag();
			if (!Tag) return std::unexpected(Tag.error().Message);
			Json Result = { { "entityId", Identifier->ToString() }, { "name", Tag->Name },
				{ "properties", std::move(Properties) }, { "propertyCount", PropertyCount }, { "truncated", Truncated } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "entity.components.available")
		{
			if (auto Identity = CheckSceneDocumentIdentity(Context, Arguments); !Identity)
				return std::unexpected(Identity.error());
			if (!Arguments.contains("entityId") || !Arguments["entityId"].is_string())
				return std::unexpected("entityId must be a UUID string.");
			auto Identifier = PulseForge::UUID::Parse(Arguments["entityId"].get<std::string>());
			if (!Identifier) return std::unexpected(Identifier.error().Message);
			const auto Target = Context.Scene->FindEntity(*Identifier);
			if (!Target) return std::unexpected("The entity does not exist in the current scene.");
			auto Options = EditorSceneComponentCommands::GetAvailableOptions(*Target);
			if (!Options) return std::unexpected(Options.error());
			auto LinkedRoot = PulseForge::PrefabInstanceReconciler::FindLinkedRoot(*Context.Scene, *Target);
			if (!LinkedRoot) return std::unexpected(LinkedRoot.error().Message);

			Json Records = Json::array();
			for (const EditorSceneComponentAddOption* Option : *Options)
				Records.push_back({ { "componentId", Option->ID }, { "label", Option->Label },
					{ "requiredAssetType", Option->RequiredAssetType
						? Json(AssetFileTypeName(*Option->RequiredAssetType)) : Json(nullptr) } });
			const bool LinkedPrefabEntity = LinkedRoot->has_value();
			Json Result = { { "entityId", Identifier->ToString() }, { "components", std::move(Records) },
				{ "allowed", !LinkedPrefabEntity }, { "truncated", false } };
			if (LinkedPrefabEntity)
				Result["restriction"] = "Component changes are not supported on linked Prefab instances; edit the Prefab source instead.";
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "scene.create_entity" || ToolName == "prefab.instantiate" || ToolName == "entity.component.add" ||
			ToolName == "entity.property.set" ||
			ToolName == "entity.set_transform" || ToolName == "entity.set_name" ||
			ToolName == "scene.save" || ToolName == "history.undo" || ToolName == "history.redo")
		{
			if (auto Identity = CheckSceneIdentity(Context, Arguments); !Identity) return std::unexpected(Identity.error());
			if (auto Revision = CheckRevision(Context, Arguments); !Revision) return std::unexpected(Revision.error());
		}

		if (ToolName == "prefab.instantiate")
		{
			if (!Arguments.contains("prefabAssetId") || !Arguments["prefabAssetId"].is_string())
				return std::unexpected("prefabAssetId must be a managed Prefab asset UUID string.");
			auto PrefabIdentifier = PulseForge::AssetID::Parse(Arguments["prefabAssetId"].get<std::string>());
			if (!PrefabIdentifier) return std::unexpected(PrefabIdentifier.error().Message);
			const auto PrefabAsset = Context.Project->GetAssetRegistry().Find(*PrefabIdentifier);
			if (!PrefabAsset || !PulseForge::HasAssetTypeExtension(PrefabAsset->ProjectRelativePath, PulseForge::AssetFileType::Prefab))
				return std::unexpected("prefabAssetId is not a registered Prefab asset in the selected project.");

			std::optional<PulseForge::UUID> RootIdentifier;
			PulseForge::UUID InstanceIdentifier;
			Json EntityMappings = Json::array();
			size_t SourceEntityCount = 0;
			const auto Edit = RunSceneEdit(Context, "Instantiate Prefab", [&]() -> std::expected<void, PulseForge::SceneError>
			{
				auto Root = PulseForge::PrefabAssetService::InstantiateLinked(*PrefabIdentifier,
					Context.Project->GetRootPath(), Context.Project->GetAssetRegistry(), *Context.Scene);
				if (!Root)
					return std::unexpected(PulseForge::SceneError{ PulseForge::SceneErrorCode::InvalidPrefabInstance,
						Root.error().Message });
				auto Instance = Root->GetPrefabInstance();
				if (!Instance || !Instance->has_value())
					return std::unexpected(PulseForge::SceneError{ PulseForge::SceneErrorCode::InvalidPrefabInstance,
						Instance ? "The instantiated Prefab is missing linked-instance identity." : Instance.error().Message });
				RootIdentifier = Root->GetUUID();
				InstanceIdentifier = (**Instance).InstanceID;
				SourceEntityCount = (**Instance).SourceEntities.size();
				for (size_t Index = 0; Index < (std::min)(SourceEntityCount, MaximumListedProperties); ++Index)
				{
					const PulseForge::PrefabEntityMapping& Mapping = (**Instance).SourceEntities[Index];
					EntityMappings.push_back({ { "sourceEntityId", Mapping.SourceKey.ToString() },
						{ "entityId", Mapping.SceneEntity.ToString() } });
				}
				Context.Workspace->Selection().SelectSingle(*RootIdentifier);
				return {};
			});
			if (!Edit) return std::unexpected(Edit.error());
			Json Result = { { "created", true }, { "prefabAssetId", PrefabIdentifier->ToString() },
				{ "rootEntityId", RootIdentifier->ToString() }, { "instanceId", InstanceIdentifier.ToString() },
				{ "sourceEntityCount", SourceEntityCount }, { "sourceEntities", std::move(EntityMappings) },
				{ "truncated", SourceEntityCount > MaximumListedProperties } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "entity.component.add")
		{
			for (const std::string_view Key : { "entityId", "componentId" })
				if (!Arguments.contains(Key) || !Arguments[Key].is_string())
					return std::unexpected(std::string(Key) + " must be a string.");
			const std::string& ComponentID = Arguments["componentId"].get_ref<const std::string&>();
			if (ComponentID.empty() || ComponentID.size() > 128)
				return std::unexpected("componentId must contain 1 to 128 bytes.");
			const EditorSceneComponentAddOption* Option = EditorSceneComponentCommands::FindOption(ComponentID);
			if (!Option) return std::unexpected("componentId is not a supported Editor component type.");
			auto Identifier = PulseForge::UUID::Parse(Arguments["entityId"].get<std::string>());
			if (!Identifier) return std::unexpected(Identifier.error().Message);
			const auto Target = Context.Scene->FindEntity(*Identifier);
			if (!Target) return std::unexpected("The entity does not exist in the current scene.");
			auto LinkedRoot = PulseForge::PrefabInstanceReconciler::FindLinkedRoot(*Context.Scene, *Target);
			if (!LinkedRoot) return std::unexpected(LinkedRoot.error().Message);
			if (LinkedRoot->has_value())
				return std::unexpected("Component changes are not supported on linked Prefab instances; edit the Prefab source instead.");

			std::optional<PulseForge::AssetRecord> Asset;
			if (Arguments.contains("assetId"))
			{
				if (!Arguments["assetId"].is_string()) return std::unexpected("assetId must be a registered asset UUID string.");
				auto AssetIdentifier = PulseForge::AssetID::Parse(Arguments["assetId"].get<std::string>());
				if (!AssetIdentifier) return std::unexpected(AssetIdentifier.error().Message);
				Asset = Context.Project->GetAssetRegistry().Find(*AssetIdentifier);
				if (!Asset) return std::unexpected("assetId is not registered in the selected project.");
			}
			if (auto Validated = EditorSceneComponentCommands::Validate(ComponentID, Asset ? &*Asset : nullptr);
				!Validated) return std::unexpected(Validated.error());
			auto Available = EditorSceneComponentCommands::GetAvailableOptions(*Target);
			if (!Available) return std::unexpected(Available.error());
			if (std::none_of(Available->begin(), Available->end(),
				[&](const EditorSceneComponentAddOption* Candidate) { return Candidate->ID == ComponentID; }))
				return std::unexpected(std::string(Option->Label) + " is already attached to this entity.");

			const auto Edit = RunSceneEdit(Context, "Add " + std::string(Option->Label),
				[&]() -> std::expected<void, PulseForge::SceneError>
				{
					auto Added = EditorSceneComponentCommands::Add(*Context.Scene, *Target, ComponentID,
						Asset ? &*Asset : nullptr);
					if (!Added) return std::unexpected(PulseForge::SceneError{
						PulseForge::SceneErrorCode::StorageFailure, Added.error() });
					return {};
				});
			if (!Edit) return std::unexpected(Edit.error());
			Json Result = { { "changed", true }, { "entityId", Identifier->ToString() },
				{ "componentId", ComponentID }, { "assetId", Asset ? Json(Asset->ID.ToString()) : Json(nullptr) } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
		}

		if (ToolName == "entity.property.set")
		{
			for (const std::string_view Key : { "entityId", "componentId", "propertyId" })
				if (!Arguments.contains(Key) || !Arguments[Key].is_string())
					return std::unexpected(std::string(Key) + " must be a string.");
			const std::string& ComponentId = Arguments["componentId"].get_ref<const std::string&>();
			const std::string& PropertyId = Arguments["propertyId"].get_ref<const std::string&>();
			if (ComponentId.empty() || ComponentId.size() > 128 || PropertyId.empty() || PropertyId.size() > 128)
				return std::unexpected("componentId and propertyId must contain 1 to 128 bytes.");
			if (!Arguments.contains("value")) return std::unexpected("value is required.");
			auto Identifier = PulseForge::UUID::Parse(Arguments["entityId"].get<std::string>());
			if (!Identifier) return std::unexpected(Identifier.error().Message);
			const auto Target = Context.Scene->FindEntity(*Identifier);
			if (!Target) return std::unexpected("The entity does not exist in the current scene.");

			const PulseForge::PropertyDescriptor* StaticDescriptor =
				PulseForge::FindPropertyDescriptor(ComponentId, PropertyId);
			std::vector<PulseForge::DynamicPropertyDescriptor> DynamicDescriptors;
			const PulseForge::DynamicPropertyDescriptor* DynamicDescriptor = nullptr;
			if (!StaticDescriptor && (ComponentId == PulseForge::PropertyComponentIds::ScriptFloat ||
				ComponentId == PulseForge::PropertyComponentIds::BlueprintFloat))
			{
				auto Properties = PulseForge::GetDynamicPropertyDescriptors(*Target, ComponentId);
				if (!Properties) return std::unexpected(Properties.error().Message);
				DynamicDescriptors = std::move(*Properties);
				const auto Found = std::find_if(DynamicDescriptors.begin(), DynamicDescriptors.end(),
					[&](const PulseForge::DynamicPropertyDescriptor& Descriptor) { return Descriptor.Id == PropertyId; });
				if (Found != DynamicDescriptors.end()) DynamicDescriptor = &*Found;
			}
			if (!StaticDescriptor && !DynamicDescriptor)
				return std::unexpected("componentId/propertyId is not a discovered property on this entity.");
			const bool Editable = StaticDescriptor ? StaticDescriptor->EditorVisible && StaticDescriptor->Editable :
				DynamicDescriptor->Editable;
			if (!Editable) return std::unexpected("The requested property is not editable in the Editor.");
			const PulseForge::PropertyValueType Type = StaticDescriptor ? StaticDescriptor->Type : DynamicDescriptor->Type;
			auto Current = PulseForge::ReadProperty(*Target, ComponentId, PropertyId);
			if (!Current) return std::unexpected(Current.error().Message);
			if (DynamicDescriptor && Type == PulseForge::PropertyValueType::Float)
			{
				const Json& RawValue = Arguments["value"];
				if (!RawValue.is_number()) return std::unexpected("value must be a finite number representable as float.");
				const double Requested = RawValue.get<double>();
				if (!std::isfinite(Requested) || Requested < static_cast<double>(DynamicDescriptor->HardMinimum) ||
					Requested > static_cast<double>(DynamicDescriptor->HardMaximum))
					return std::unexpected("value is outside the supported range for this dynamic property.");
			}
			auto Proposed = ReadPropertyValue(Type, Arguments["value"]);
			if (!Proposed) return std::unexpected(Proposed.error());
			if (StaticDescriptor)
				if (auto ValidReference = ValidatePropertyReference(*Context.Project, *StaticDescriptor, *Proposed); !ValidReference)
					return std::unexpected(ValidReference.error());
			if (*Current == *Proposed)
			{
				Json Result = { { "changed", false }, { "entityId", Identifier->ToString() },
					{ "componentId", ComponentId }, { "propertyId", PropertyId } };
				Result.update(RevisionState(Context));
				return SerializeResult(std::move(Result));
			}

			auto LinkedRoot = PulseForge::PrefabInstanceReconciler::FindLinkedRoot(*Context.Scene, *Target);
			if (!LinkedRoot) return std::unexpected(LinkedRoot.error().Message);
			const bool IsLinkedInstance = LinkedRoot->has_value();
			if (IsLinkedInstance && !Context.RecordPrefabPropertyOverride)
				return std::unexpected("Linked Prefab edits require the Editor's prefab override owner.");

			const auto Edit = RunSceneEdit(Context, "Set " + ComponentId + "." + PropertyId,
				[&]() -> std::expected<void, PulseForge::SceneError>
				{
					auto Written = PulseForge::WriteProperty(*Target, ComponentId, PropertyId, *Proposed);
					if (!Written)
						return std::unexpected(PulseForge::SceneError{ PulseForge::SceneErrorCode::StorageFailure,
							Written.error().Message });
					if (IsLinkedInstance)
						if (auto Recorded = Context.RecordPrefabPropertyOverride(*Target, ComponentId, PropertyId); !Recorded)
							return std::unexpected(PulseForge::SceneError{ PulseForge::SceneErrorCode::InvalidPrefabInstance,
								Recorded.error() });
					return {};
				});
			if (!Edit) return std::unexpected(Edit.error());
			Json Result = { { "changed", true }, { "entityId", Identifier->ToString() },
				{ "componentId", ComponentId }, { "propertyId", PropertyId } };
			Result.update(RevisionState(Context));
			return SerializeResult(std::move(Result));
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
