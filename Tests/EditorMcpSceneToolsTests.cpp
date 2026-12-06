#include "TestEditorSupport.h"

#include "Assets/AssetMetadata.h"
#include "Assets/AssetOperations.h"
#include "Assets/PrefabAssetService.h"
#include "Assets/SceneAssetService.h"
#include "Audio/AudioSession.h"
#include "Core/PlatformServices.h"
#include "Editor/EditorMcpSceneTools.h"
#include "Editor/EditorMcpRuntimeUITools.h"
#include "Editor/EditorMcpStdioServer.h"
#include "Editor/EditorRuntimeUIDocumentEditor.h"
#include "Editor/EditorMcpWorkflowTools.h"
#include "Editor/EditorProjectOpening.h"
#include "Editor/EditorStyle.h"
#include "Input/GameplayInput.h"
#include "Input/GameplayInputStore.h"
#include "Runtime/SceneRuntime.h"
#include "Scene/Components/PointLightComponent.h"
#include "Scene/Components/ScriptComponent.h"
#include "Scene/PropertyMetadata.h"
#include "UI/RuntimeUI.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <optional>
#include <thread>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <cerrno>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
	using Json = nlohmann::json;
	[[nodiscard]] std::filesystem::path MakeFilesystemLongPathCompatible(std::filesystem::path Path)
	{
#if defined(_WIN32)
		if (Path.native().starts_with(L"\\\\?\\")) return Path;
		std::error_code AbsoluteError;
		const std::filesystem::path Absolute = std::filesystem::absolute(Path, AbsoluteError);
		if (AbsoluteError) return Path;
		std::wstring ExtendedPath;
		if (Absolute.native().starts_with(L"\\\\"))
		{
			ExtendedPath = L"\\\\?\\UNC\\";
			ExtendedPath.append(Absolute.native().begin() + 2, Absolute.native().end());
		}
		else
		{
			ExtendedPath = L"\\\\?\\";
			ExtendedPath += Absolute.native();
		}
		return std::filesystem::path(std::move(ExtendedPath));
#else
		return Path;
#endif
	}

	struct McpRuntimeUIAsset final
	{
		PulseForge::AssetID Asset;
		PulseForge::UUID Element;
	};

	[[nodiscard]] std::optional<McpRuntimeUIAsset> CreateMcpRuntimeUIAsset(PulseForge::Project& Project)
	{
		using namespace PulseForge;
		auto ElementID = UUID::Generate();
		if (!ElementID) return std::nullopt;
		const std::filesystem::path FontPath = Project.GetRootPath() / "Assets/MCP Font.ttf";
		std::error_code Error;
		std::filesystem::create_directories(FontPath.parent_path(), Error);
		if (Error) return std::nullopt;
		{
			std::ofstream Font(FontPath, std::ios::binary | std::ios::trunc);
			if (!Font) return std::nullopt;
			Font.write("fixture font", 12);
			Font.flush();
			if (!Font) return std::nullopt;
		}
		auto FontMetadata = AssetMetadataSerializer::CreateForNewAsset(FontPath);
		if (!FontMetadata) return std::nullopt;
		RuntimeUIDocument Document;
		RuntimeUIElement Text;
		Text.ID = *ElementID;
		Text.Kind = RuntimeUIElementKind::Text;
		Text.Font = FontMetadata->ID;
		Text.Text = "Before MCP edit";
		Document.Elements.push_back(std::move(Text));
		auto Bytes = SerializeRuntimeUIDocument(Document);
		if (!Bytes) return std::nullopt;
		const std::filesystem::path RelativePath = "Assets/MCP Authoring.pfui";
		const auto Source = Project.GetRootPath() / RelativePath;
		Error.clear();
		std::filesystem::create_directories(Source.parent_path(), Error);
		if (Error) return std::nullopt;
		std::ofstream Output(Source, std::ios::binary | std::ios::trunc);
		if (!Output) return std::nullopt;
		Output.write(Bytes->data(), static_cast<std::streamsize>(Bytes->size()));
		Output.flush();
		if (!Output) return std::nullopt;
		Output.close();
		if (Output.fail()) return std::nullopt;
		auto Metadata = AssetMetadataSerializer::CreateForNewAsset(Source);
		if (!Metadata) return std::nullopt;
		if (!Project.GetAssetRegistry().Rebuild(Project.GetRootPath())) return std::nullopt;
		return McpRuntimeUIAsset{ Metadata->ID, *ElementID };
	}

	void TestMcpClientUsesAuthoritativeSceneHistory(TestRunner& Tests)
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;

		auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code FileError;
		const std::filesystem::path TempRoot = std::filesystem::temp_directory_path(FileError);
		PF_CHECK(Tests, !FileError);
		if (FileError) return;
		const std::filesystem::path Root = TempRoot / ("PulseForge MCP Authoring " + Identifier->ToString());
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup()
			{
				std::error_code Error;
				std::filesystem::remove_all(Root, Error);
			}
		} CleanupRoot{ Root };

		const std::filesystem::path ProjectFile = Root / "MCP Authoring.pfproj";
		auto Prepared = PrepareEditorProjectCreation(ProjectFile);
		PF_CHECK(Tests, Prepared.has_value());
		if (!Prepared || !Prepared->StartupScene || !Prepared->StartupSceneAsset) return;
		PF_CHECK(Tests, !CommitPreparedProjectSettings(*Prepared).has_value());
		Project ProjectValue = std::move(Prepared->Project);
		std::unique_ptr<Scene> SceneValue = std::move(Prepared->StartupScene);
		const AssetID SceneAsset = *Prepared->StartupSceneAsset;
		PF_CHECK(Tests, SceneAssetService::Save(SceneAsset, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry(), *SceneValue));
		const std::filesystem::path ScriptPath = ProjectValue.GetRootPath() / "Assets/MCP Linked Property.lua";
		std::error_code ScriptDirectoryError;
		std::filesystem::create_directories(ScriptPath.parent_path(), ScriptDirectoryError);
		PF_CHECK(Tests, !ScriptDirectoryError);
		if (ScriptDirectoryError) return;
		{
			std::ofstream Script(ScriptPath, std::ios::binary | std::ios::trunc);
			constexpr std::string_view Source = "function OnUpdate() end\n";
			PF_CHECK(Tests, static_cast<bool>(Script));
			if (!Script) return;
			Script.write(Source.data(), static_cast<std::streamsize>(Source.size()));
			Script.flush();
			PF_CHECK(Tests, static_cast<bool>(Script));
			if (!Script) return;
		}
		auto ScriptMetadata = AssetMetadataSerializer::CreateForNewAsset(ScriptPath);
		PF_CHECK(Tests, ScriptMetadata.has_value());
		if (!ScriptMetadata) return;
		PF_CHECK(Tests, ProjectValue.GetAssetRegistry().Rebuild(ProjectValue.GetRootPath()));

		Scene PrefabSource;
		auto PrefabSourceRoot = PrefabSource.CreateEntity("MCP linked lamp");
		auto PrefabSourceChild = PrefabSource.CreateEntity("MCP linked lamp child");
		PF_CHECK(Tests, PrefabSourceRoot && PrefabSourceChild);
		if (!PrefabSourceRoot || !PrefabSourceChild) return;
		PointLightComponent SourceLight;
		SourceLight.Intensity = 5.25f;
		PF_CHECK(Tests, PrefabSourceRoot->SetPointLight(SourceLight));
		ScriptComponent SourceScript{ .ScriptAsset = ScriptMetadata->ID };
		PF_CHECK(Tests, PrefabSourceRoot->SetScript(SourceScript));
		PF_CHECK(Tests, AddScriptFloatProperty(*PrefabSourceRoot, "exposure", 2.5f));
		PF_CHECK(Tests, PrefabSourceChild->SetParent(*PrefabSourceRoot));
		const UUID SourceRootID = PrefabSourceRoot->GetUUID();
		const UUID SourceChildID = PrefabSourceChild->GetUUID();
		const std::filesystem::path PrefabPath = ProjectValue.GetRootPath() / "Assets/Prefabs/MCP Linked Lamp.prefab";
		std::error_code PrefabDirectoryError;
		std::filesystem::create_directories(PrefabPath.parent_path(), PrefabDirectoryError);
		PF_CHECK(Tests, !PrefabDirectoryError);
		if (PrefabDirectoryError) return;
		auto PrefabAsset = PrefabAssetService::Create(ProjectValue.GetAssetRegistry(), ProjectValue.GetRootPath(),
			"Assets/Prefabs/MCP Linked Lamp.prefab", PrefabSource, *PrefabSourceRoot);
		PF_CHECK(Tests, PrefabAsset.has_value());
		if (!PrefabAsset) return;

		EditorSceneEditController History;
		EditorSceneWorkspaceState Workspace;
		History.Reset(SceneValue.get());
		History.MarkSaved(SceneValue.get());
		const EditorSceneEditController::RestoreCallback Restore = [&](std::string_view State)
			{ return History.Restore(State, *SceneValue, Workspace); };
		bool RejectPrefabOverride = false;
		bool OpenProjectRequested = false;
		std::string OpenProjectPath;
		bool CreateProjectRequested = false;
		std::string CreateProjectPath;
		std::string CreateProjectTemplate;
		std::filesystem::path CreatedProjectFile;
		std::optional<UUID> CreatedProjectID;
		std::optional<AssetID> CreatedProjectSceneID;
		size_t CreatedProjectEntityCount = 0;
		EditorMcpSceneToolContext Context{
			.Project = &ProjectValue,
			.Scene = SceneValue.get(),
			.SceneAsset = SceneAsset,
			.History = &History,
			.Workspace = &Workspace,
			.RuntimeActive = false,
			.RestoreState = Restore,
			.SaveScene = [&]() -> std::expected<void, std::string>
			{
				auto Saved = SceneAssetService::Save(SceneAsset, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry(), *SceneValue);
				if (!Saved) return std::unexpected(Saved.error().Message);
				History.MarkSaved(SceneValue.get());
				return {};
			},
			.OpenProject = [&](std::string_view RelativeProjectFile) -> std::expected<void, std::string>
			{
				OpenProjectRequested = true;
				OpenProjectPath = RelativeProjectFile;
				return {};
			},
			.CreateProject = [&](std::string_view RelativeProjectFile, std::string_view Template) -> std::expected<void, std::string>
			{
				CreateProjectRequested = true;
				CreateProjectPath = RelativeProjectFile;
				CreateProjectTemplate = Template;
				const auto ProjectTemplate = Template == "starter3D"
					? EditorProjectCreationTemplate::Starter3D : EditorProjectCreationTemplate::Empty;
				auto PreparedProject = PrepareEditorProjectCreation(ProjectValue.GetRootPath() /
					std::filesystem::u8path(RelativeProjectFile.begin(), RelativeProjectFile.end()), ProjectTemplate);
				if (!PreparedProject) return std::unexpected(PreparedProject.error().Message);
				if (!PreparedProject->StartupScene || !PreparedProject->StartupSceneAsset)
					return std::unexpected("The project creation service returned no startup scene.");
				if (auto CommitError = CommitPreparedProjectSettings(*PreparedProject))
					return std::unexpected(*CommitError);
				auto SceneSaved = SceneAssetService::Save(*PreparedProject->StartupSceneAsset,
					PreparedProject->Project.GetRootPath(), PreparedProject->Project.GetAssetRegistry(),
					*PreparedProject->StartupScene);
				if (!SceneSaved) return std::unexpected(SceneSaved.error().Message);
				CreatedProjectFile = PreparedProject->Project.GetFilePath();
				CreatedProjectID = PreparedProject->Project.GetDescription().ID;
				CreatedProjectSceneID = *PreparedProject->StartupSceneAsset;
				CreatedProjectEntityCount = PreparedProject->StartupScene->GetEntityCount();
				return {};
			},
			.RecordPrefabPropertyOverride = [&](const Entity& Target, std::string_view ComponentId,
				std::string_view PropertyId) -> std::expected<void, std::string>
			{
				if (RejectPrefabOverride) return std::unexpected("Injected linked override rejection.");
				auto LinkedRoot = PrefabInstanceReconciler::FindLinkedRoot(*SceneValue, Target);
				if (!LinkedRoot) return std::unexpected(LinkedRoot.error().Message);
				if (!LinkedRoot->has_value()) return std::unexpected("The requested override target is not in a linked Prefab.");
				auto Value = ReadProperty(Target, ComponentId, PropertyId);
				if (!Value) return std::unexpected(Value.error().Message);
				auto Recorded = PrefabInstanceReconciler::RecordPropertyOverride(**LinkedRoot, Target,
					std::string(ComponentId), std::string(PropertyId), std::move(*Value));
				if (!Recorded) return std::unexpected(Recorded.error().Message);
				return {};
			}
		};
		const auto Tools = EditorMcpSceneTools::GetDefinitions();
		EditorMcpProtocol Protocol;
		const EditorMcpToolHandler Handler = [&](std::string_view Name, std::string_view Arguments)
			{ return EditorMcpSceneTools::Handle(Context, Name, Arguments); };
		const std::string ProtocolVersion = "2026-07-28";
		const Json RequestMetadata = {
			{ "io.modelcontextprotocol/protocolVersion", ProtocolVersion },
			{ "io.modelcontextprotocol/clientCapabilities", Json::object() },
			{ "io.modelcontextprotocol/clientInfo", { { "name", "PulseForge MCP regression" }, { "version", "1" } } }
		};
		const auto Exchange = [&](Json Request) -> Json
		{
			auto Response = Protocol.HandleLine(Request.dump(), Tools, Handler);
			PF_CHECK(Tests, Response.has_value());
			PF_CHECK(Tests, Response && Response->has_value());
			if (!Response || !Response->has_value()) return Json::object();
			try { return Json::parse(**Response); }
			catch (const Json::exception&) { PF_CHECK(Tests, false); return Json::object(); }
		};

		const Json Discovery = Exchange({ { "jsonrpc", "2.0" }, { "id", 1 }, { "method", "server/discover" },
			{ "params", { { "_meta", RequestMetadata } } } });
		PF_CHECK(Tests, Discovery["result"]["supportedVersions"].size() == 1);
		PF_CHECK(Tests, Discovery["result"]["supportedVersions"][0] == ProtocolVersion);
		PF_CHECK(Tests, Discovery["result"]["resultType"] == "complete" &&
			Discovery["result"]["cacheScope"] == "private" && Discovery["result"]["ttlMs"] == 0);
		const Json ToolList = Exchange({ { "jsonrpc", "2.0" }, { "id", 2 }, { "method", "tools/list" },
			{ "params", { { "_meta", RequestMetadata } } } });
		PF_CHECK(Tests, ToolList["result"]["tools"].size() == Tools.size());
		PF_CHECK(Tests, ToolList["result"]["resultType"] == "complete" &&
			ToolList["result"]["cacheScope"] == "private" && ToolList["result"]["ttlMs"] == 0);
		PF_CHECK(Tests, std::any_of(ToolList["result"]["tools"].begin(), ToolList["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "prefab.instantiate"; }));
		PF_CHECK(Tests, std::any_of(ToolList["result"]["tools"].begin(), ToolList["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "entity.properties.inspect"; }));
		PF_CHECK(Tests, std::any_of(ToolList["result"]["tools"].begin(), ToolList["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "entity.property.set"; }));

		const auto Call = [&](int ID, std::string_view Name, Json Arguments)
		{
			return Exchange({ { "jsonrpc", "2.0" }, { "id", ID }, { "method", "tools/call" },
				{ "params", { { "_meta", RequestMetadata }, { "name", Name }, { "arguments", std::move(Arguments) } } } });
		};
		Json OpenProjectArguments = { { "projectId", ProjectValue.GetDescription().ID.ToString() },
			{ "projectFile", "Nested/Child.pfproj" } };
		const Json OpenProjectResponse = Call(31, "project.open", OpenProjectArguments);
		PF_CHECK(Tests, OpenProjectResponse["result"]["resultType"] == "complete" &&
			OpenProjectResponse["result"]["isError"] == false &&
			OpenProjectResponse["result"]["structuredContent"]["opened"] == true && OpenProjectRequested &&
			OpenProjectPath == "Nested/Child.pfproj");
		Json StaleOpenProjectArguments = OpenProjectArguments;
		StaleOpenProjectArguments["projectId"] = UUID{}.ToString();
		const Json StaleOpenProjectResponse = Call(32, "project.open", StaleOpenProjectArguments);
		PF_CHECK(Tests, StaleOpenProjectResponse["result"]["isError"] == true &&
			OpenProjectPath == "Nested/Child.pfproj");
		Json EscapingOpenProjectArguments = OpenProjectArguments;
		EscapingOpenProjectArguments["projectFile"] = "../Outside.pfproj";
		const Json EscapingOpenProjectResponse = Call(33, "project.open", EscapingOpenProjectArguments);
		PF_CHECK(Tests, EscapingOpenProjectResponse["result"]["isError"] == true &&
			OpenProjectPath == "Nested/Child.pfproj");
		Json StreamOpenProjectArguments = OpenProjectArguments;
		StreamOpenProjectArguments["projectFile"] = "Nested:stream.pfproj";
		const Json StreamOpenProjectResponse = Call(36, "project.open", StreamOpenProjectArguments);
		PF_CHECK(Tests, StreamOpenProjectResponse["result"]["isError"] == true &&
			OpenProjectPath == "Nested/Child.pfproj");
		Json NulOpenProjectArguments = OpenProjectArguments;
		NulOpenProjectArguments["projectFile"] = std::string("Nested/") + '\0' + "Child.pfproj";
		const Json NulOpenProjectResponse = Call(37, "project.open", NulOpenProjectArguments);
		PF_CHECK(Tests, NulOpenProjectResponse["result"]["isError"] == true &&
			OpenProjectPath == "Nested/Child.pfproj");
		Json CreateProjectArguments = { { "projectId", ProjectValue.GetDescription().ID.ToString() },
			{ "projectFile", "AgentGame/AgentGame.pfproj" }, { "template", "starter3D" } };
		const Json CreateProjectResponse = Call(34, "project.create", CreateProjectArguments);
		PF_CHECK(Tests, CreateProjectResponse["result"]["isError"] == false &&
			CreateProjectResponse["result"]["structuredContent"]["created"] == true && CreateProjectRequested &&
			CreateProjectPath == "AgentGame/AgentGame.pfproj" && CreateProjectTemplate == "starter3D");
		PF_CHECK(Tests, CreatedProjectID.has_value() && CreatedProjectSceneID.has_value() &&
			CreatedProjectFile.filename() == "AgentGame.pfproj" && CreatedProjectEntityCount == 4 &&
			std::filesystem::is_regular_file(CreatedProjectFile));
		auto ReopenedCreatedProject = Project::Open(CreatedProjectFile);
		PF_CHECK(Tests, ReopenedCreatedProject.has_value());
		if (ReopenedCreatedProject && CreatedProjectID && CreatedProjectSceneID)
		{
			PF_CHECK(Tests, ReopenedCreatedProject->GetDescription().ID == *CreatedProjectID &&
				ReopenedCreatedProject->GetDescription().StartScene == CreatedProjectSceneID);
			auto ReopenedCreatedScene = std::make_unique<Scene>();
			auto LoadedCreatedScene = SceneAssetService::Load(*CreatedProjectSceneID,
				ReopenedCreatedProject->GetRootPath(), ReopenedCreatedProject->GetAssetRegistry(), *ReopenedCreatedScene);
			PF_CHECK(Tests, LoadedCreatedScene.has_value() && ReopenedCreatedScene->GetEntityCount() == 4);
		}
		Json InvalidCreateTemplateArguments = CreateProjectArguments;
		InvalidCreateTemplateArguments["template"] = "custom";
		const Json InvalidCreateTemplateResponse = Call(35, "project.create", InvalidCreateTemplateArguments);
		PF_CHECK(Tests, InvalidCreateTemplateResponse["result"]["isError"] == true &&
			CreateProjectPath == "AgentGame/AgentGame.pfproj");
		const Json ProjectInfoResponse = Call(3, "project.inspect", Json::object());
		const Json ProjectInfo = ProjectInfoResponse["result"]["structuredContent"];
		PF_CHECK(Tests, ProjectInfo["projectId"] == ProjectValue.GetDescription().ID.ToString());
		PF_CHECK(Tests, ProjectInfo["sceneId"] == SceneAsset.ToString());
		PF_CHECK(Tests, ProjectInfo["name"] == ProjectValue.GetDescription().Name);

		const Json InitialSceneResponse = Call(4, "scene.inspect", Json::object());
		const Json InitialScene = InitialSceneResponse["result"]["structuredContent"];
		PF_CHECK(Tests, InitialScene["entityCount"] == 0);
		PF_CHECK(Tests, InitialScene["dirty"] == false);
		const uint64_t InitialRevision = History.GetRevision();
		Json CreateArguments = {
			{ "projectId", ProjectValue.GetDescription().ID.ToString() }, { "sceneId", SceneAsset.ToString() },
			{ "expectedRevision", InitialRevision }, { "name", "MCP objective" }
		};
		const Json CreatedResponse = Call(5, "scene.create_entity", CreateArguments);
		PF_CHECK(Tests, CreatedResponse["result"]["isError"] == false);
		const Json Created = CreatedResponse["result"]["structuredContent"];
		PF_CHECK(Tests, Created["created"] == true);
		PF_CHECK(Tests, Created["revision"].get<uint64_t>() == InitialRevision + 1);
		PF_CHECK(Tests, Created["dirty"] == true);
		PF_CHECK(Tests, SceneValue->GetEntityCount() == 1);
		auto CreatedID = UUID::Parse(Created["entityId"].get<std::string>());
		PF_CHECK(Tests, CreatedID.has_value());
		if (!CreatedID) return;

		Json StaleArguments = CreateArguments;
		StaleArguments["expectedRevision"] = InitialRevision;
		StaleArguments["name"] = "Must not appear";
		const Json StaleResponse = Call(6, "scene.create_entity", StaleArguments);
		PF_CHECK(Tests, StaleResponse["result"]["isError"] == true);
		PF_CHECK(Tests, StaleResponse["result"]["structuredContent"]["error"].get<std::string>().find("stale") != std::string::npos);
		PF_CHECK(Tests, SceneValue->GetEntityCount() == 1);
		PF_CHECK(Tests, History.GetRevision() == InitialRevision + 1);
		PF_CHECK(Tests, History.CanUndo());

		const auto MakeIdentity = [&]
		{
			return Json{ { "projectId", ProjectValue.GetDescription().ID.ToString() }, { "sceneId", SceneAsset.ToString() },
				{ "expectedRevision", History.GetRevision() } };
		};
		Json ComponentEntityIdentity = MakeIdentity();
		ComponentEntityIdentity["entityId"] = CreatedID->ToString();
		const Json ComponentOptions = Call(38, "entity.components.available", ComponentEntityIdentity)["result"]["structuredContent"];
		const auto PointLightOption = std::find_if(ComponentOptions["components"].begin(), ComponentOptions["components"].end(),
			[](const Json& Option) { return Option.value("componentId", std::string{}) == "pointLight"; });
		PF_CHECK(Tests, ComponentOptions["allowed"] == true && PointLightOption != ComponentOptions["components"].end());
		Json AddPointLightArguments = ComponentEntityIdentity;
		AddPointLightArguments["componentId"] = "pointLight";
		const uint64_t BeforeAddPointLight = History.GetRevision();
		const Json AddPointLightResponse = Call(39, "entity.component.add", AddPointLightArguments);
		PF_CHECK(Tests, AddPointLightResponse["result"]["isError"] == false &&
			AddPointLightResponse["result"]["structuredContent"]["revision"] == BeforeAddPointLight + 1);
		auto AddedPointLightEntity = SceneValue->FindEntity(*CreatedID);
		PF_CHECK(Tests, AddedPointLightEntity && AddedPointLightEntity->GetPointLight() &&
			AddedPointLightEntity->GetPointLight()->has_value());
		const Json UndoAddIdentity = MakeIdentity();
		const Json UndoAddResponse = Call(40, "history.undo", UndoAddIdentity);
		PF_CHECK(Tests, UndoAddResponse["result"]["isError"] == false && UndoAddResponse["result"]["structuredContent"]["canRedo"] == true);
		auto UndoAddedPointLightEntity = SceneValue->FindEntity(*CreatedID);
		PF_CHECK(Tests, UndoAddedPointLightEntity && UndoAddedPointLightEntity->GetPointLight() &&
			!UndoAddedPointLightEntity->GetPointLight()->has_value());
		Json RejectedOnRedoBranch = MakeIdentity();
		RejectedOnRedoBranch["entityId"] = CreatedID->ToString();
		RejectedOnRedoBranch["componentId"] = "unknownComponent";
		const uint64_t BeforeRejectedOnRedoBranch = History.GetRevision();
		const Json RejectedOnRedoBranchResponse = Call(41, "entity.component.add", RejectedOnRedoBranch);
		PF_CHECK(Tests, RejectedOnRedoBranchResponse["result"]["isError"] == true &&
			History.GetRevision() == BeforeRejectedOnRedoBranch && History.CanRedo());
		Json MissingAssetOnRedoBranch = MakeIdentity();
		MissingAssetOnRedoBranch["entityId"] = CreatedID->ToString();
		MissingAssetOnRedoBranch["componentId"] = "meshRenderer";
		const uint64_t BeforeMissingAssetOnRedoBranch = History.GetRevision();
		const Json MissingAssetOnRedoBranchResponse = Call(46, "entity.component.add", MissingAssetOnRedoBranch);
		PF_CHECK(Tests, MissingAssetOnRedoBranchResponse["result"]["isError"] == true &&
			History.GetRevision() == BeforeMissingAssetOnRedoBranch && History.CanRedo());
		const Json RedoAddResponse = Call(42, "history.redo", MakeIdentity());
		PF_CHECK(Tests, RedoAddResponse["result"]["isError"] == false && RedoAddResponse["result"]["structuredContent"]["canRedo"] == false);
		Json DuplicatePointLight = MakeIdentity();
		DuplicatePointLight["entityId"] = CreatedID->ToString();
		DuplicatePointLight["componentId"] = "pointLight";
		const uint64_t BeforeDuplicatePointLight = History.GetRevision();
		PF_CHECK(Tests, Call(43, "entity.component.add", DuplicatePointLight)["result"]["isError"] == true &&
			History.GetRevision() == BeforeDuplicatePointLight);

		Json TransformArguments = MakeIdentity();
		TransformArguments["entityId"] = CreatedID->ToString();
		TransformArguments["translation"] = { 2.5, -3.0, 7.25 };
		TransformArguments["rotation"] = { 1.0, 0.0, 0.0, 0.0 };
		TransformArguments["scale"] = { 1.0, 2.0, 1.0 };
		const Json TransformResponse = Call(7, "entity.set_transform", TransformArguments);
		PF_CHECK(Tests, TransformResponse["result"]["isError"] == false);
		PF_CHECK(Tests, TransformResponse["result"]["structuredContent"]["changed"] == true);
		auto CreatedEntity = SceneValue->FindEntity(*CreatedID);
		PF_CHECK(Tests, CreatedEntity.has_value());
		if (!CreatedEntity) return;
		auto Transform = CreatedEntity->GetTransform();
		PF_CHECK(Tests, Transform.has_value());
		PF_CHECK(Tests, Transform && Transform->Translation == glm::vec3(2.5f, -3.0f, 7.25f));
		PF_CHECK(Tests, Transform && Transform->Scale == glm::vec3(1.0f, 2.0f, 1.0f));

		Json RenameArguments = MakeIdentity();
		RenameArguments["entityId"] = CreatedID->ToString();
		RenameArguments["name"] = "Relay station control";
		const Json RenameResponse = Call(8, "entity.set_name", RenameArguments);
		PF_CHECK(Tests, RenameResponse["result"]["isError"] == false);
		PF_CHECK(Tests, History.CanUndo());

		Json SaveArguments = MakeIdentity();
		const Json SaveResponse = Call(9, "scene.save", SaveArguments);
		PF_CHECK(Tests, SaveResponse["result"]["isError"] == false);
		PF_CHECK(Tests, History.IsDirty() == false);
		Scene Reloaded;
		PF_CHECK(Tests, SceneAssetService::Load(SceneAsset, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry(), Reloaded));
		PF_CHECK(Tests, Reloaded.GetEntityCount() == 1);
		auto ReloadedEntity = Reloaded.FindEntity(*CreatedID);
		PF_CHECK(Tests, ReloadedEntity.has_value());
		if (ReloadedEntity)
		{
			auto ReloadedTag = ReloadedEntity->GetTag();
			auto ReloadedTransform = ReloadedEntity->GetTransform();
			PF_CHECK(Tests, ReloadedTag && ReloadedTag->Name == "Relay station control");
			PF_CHECK(Tests, ReloadedTransform && ReloadedTransform->Translation == glm::vec3(2.5f, -3.0f, 7.25f));
		}

		Json UndoArguments = MakeIdentity();
		const Json UndoResponse = Call(10, "history.undo", UndoArguments);
		PF_CHECK(Tests, UndoResponse["result"]["structuredContent"]["changed"] == true);
		auto UndoneEntity = SceneValue->FindEntity(*CreatedID);
		PF_CHECK(Tests, UndoneEntity.has_value());
		if (UndoneEntity)
		{
			auto UndoneTag = UndoneEntity->GetTag();
			PF_CHECK(Tests, UndoneTag && UndoneTag->Name == "MCP objective");
		}
		Json RedoArguments = MakeIdentity();
		const Json RedoResponse = Call(11, "history.redo", RedoArguments);
		PF_CHECK(Tests, RedoResponse["result"]["structuredContent"]["changed"] == true);
		auto RedoneEntity = SceneValue->FindEntity(*CreatedID);
		PF_CHECK(Tests, RedoneEntity.has_value());
		if (RedoneEntity)
		{
			auto RedoneTag = RedoneEntity->GetTag();
			PF_CHECK(Tests, RedoneTag && RedoneTag->Name == "Relay station control");
		}

		Json PrefabArguments = MakeIdentity();
		PrefabArguments["prefabAssetId"] = PrefabAsset->ID.ToString();
		const Json PrefabResponse = Call(20, "prefab.instantiate", PrefabArguments);
		PF_CHECK(Tests, PrefabResponse["result"]["isError"] == false);
		const Json PrefabCreated = PrefabResponse["result"]["structuredContent"];
		PF_CHECK(Tests, PrefabCreated["created"] == true);
		PF_CHECK(Tests, PrefabCreated["prefabAssetId"] == PrefabAsset->ID.ToString());
		PF_CHECK(Tests, PrefabCreated["sourceEntityCount"] == 2 && PrefabCreated["sourceEntities"].size() == 2);
		PF_CHECK(Tests, PrefabCreated["truncated"] == false);
		auto LinkedRootID = UUID::Parse(PrefabCreated["rootEntityId"].get<std::string>());
		PF_CHECK(Tests, LinkedRootID && *LinkedRootID != SourceRootID);
		PF_CHECK(Tests, Workspace.Selection().GetPrimary() == LinkedRootID);
		PF_CHECK(Tests, History.GetRevision() == PrefabArguments["expectedRevision"].get<uint64_t>() + 1);
		if (!LinkedRootID) return;
		const Json MappingRecords = PrefabCreated["sourceEntities"];
		auto RootMapping = std::find_if(MappingRecords.begin(), MappingRecords.end(), [&](const Json& Mapping)
			{ return Mapping.value("sourceEntityId", std::string{}) == SourceRootID.ToString(); });
		auto ChildMapping = std::find_if(MappingRecords.begin(), MappingRecords.end(), [&](const Json& Mapping)
			{ return Mapping.value("sourceEntityId", std::string{}) == SourceChildID.ToString(); });
		PF_CHECK(Tests, RootMapping != MappingRecords.end() && ChildMapping != MappingRecords.end());
		PF_CHECK(Tests, RootMapping != MappingRecords.end() && RootMapping->value("entityId", std::string{}) == LinkedRootID->ToString());
		if (RootMapping == MappingRecords.end() || ChildMapping == MappingRecords.end()) return;
		auto LinkedChildID = UUID::Parse(ChildMapping->value("entityId", std::string{}));
		PF_CHECK(Tests, LinkedChildID && *LinkedChildID != SourceChildID);
		auto LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		PF_CHECK(Tests, LinkedRootEntity.has_value());
		if (!LinkedRootEntity) return;
		Json LinkedComponentIdentity = MakeIdentity();
		LinkedComponentIdentity["entityId"] = LinkedRootID->ToString();
		const Json LinkedComponentOptions = Call(44, "entity.components.available", LinkedComponentIdentity)["result"]["structuredContent"];
		PF_CHECK(Tests, LinkedComponentOptions["allowed"] == false && LinkedComponentOptions.contains("restriction"));
		Json LinkedComponentAdd = LinkedComponentIdentity;
		LinkedComponentAdd["componentId"] = "camera";
		const uint64_t BeforeLinkedComponentAdd = History.GetRevision();
		const Json LinkedComponentAddResponse = Call(45, "entity.component.add", LinkedComponentAdd);
		PF_CHECK(Tests, LinkedComponentAddResponse["result"]["isError"] == true &&
			LinkedComponentAddResponse["result"]["structuredContent"]["error"].get<std::string>().find("linked Prefab") != std::string::npos &&
			History.GetRevision() == BeforeLinkedComponentAdd);
		auto LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value());
		if (!LinkedInstance || !LinkedInstance->has_value()) return;
		PF_CHECK(Tests, (**LinkedInstance).InstanceID.ToString() == PrefabCreated["instanceId"].get<std::string>());
		PF_CHECK(Tests, (**LinkedInstance).SourceEntities.size() == 2 && (**LinkedInstance).Overrides.empty());
		auto LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 5.25f);
		const auto FindPrefabOverride = [](const auto& Instance, std::string_view ComponentId, std::string_view PropertyId)
		{
			return std::find_if(Instance.Overrides.begin(), Instance.Overrides.end(), [&](const auto& Override)
			{
				return Override.ComponentID == ComponentId && Override.PropertyID == PropertyId;
			});
		};

		Json PropertyInspectArguments = MakeIdentity();
		PropertyInspectArguments["entityId"] = LinkedRootID->ToString();
		const Json PropertyInspectResponse = Call(21, "entity.properties.inspect", PropertyInspectArguments);
		PF_CHECK(Tests, PropertyInspectResponse["result"]["isError"] == false);
		const Json PropertySnapshot = PropertyInspectResponse["result"]["structuredContent"];
		const auto FindIntensity = [](const Json& Properties)
		{
			return std::find_if(Properties.begin(), Properties.end(), [](const Json& Property)
			{
				return Property.value("componentId", std::string{}) == "pointLight" &&
					Property.value("propertyId", std::string{}) == "intensity";
			});
		};
		auto IntensityDescriptor = FindIntensity(PropertySnapshot["properties"]);
		PF_CHECK(Tests, IntensityDescriptor != PropertySnapshot["properties"].end());
		if (IntensityDescriptor == PropertySnapshot["properties"].end()) return;
		PF_CHECK(Tests, IntensityDescriptor->value("type", std::string{}) == "float" &&
			IntensityDescriptor->value("editable", false) && (*IntensityDescriptor)["value"] == 5.25f &&
			(*IntensityDescriptor)["minimum"] == 0.0f && (*IntensityDescriptor)["maximum"] == 1000000.0f);
		const auto FindExposure = [](const Json& Properties)
		{
			return std::find_if(Properties.begin(), Properties.end(), [](const Json& Property)
			{
				return Property.value("componentId", std::string{}) == "script.float" &&
					Property.value("propertyId", std::string{}) == "exposure";
			});
		};
		auto ExposureDescriptor = FindExposure(PropertySnapshot["properties"]);
		PF_CHECK(Tests, ExposureDescriptor != PropertySnapshot["properties"].end());
		if (ExposureDescriptor == PropertySnapshot["properties"].end()) return;
		PF_CHECK(Tests, ExposureDescriptor->value("type", std::string{}) == "float" &&
			ExposureDescriptor->value("editable", false) && (*ExposureDescriptor)["value"] == 2.5f &&
			(*ExposureDescriptor)["minimum"] == -1000000000.0f && (*ExposureDescriptor)["maximum"] == 1000000000.0f);

		Json DynamicPropertyArguments = MakeIdentity();
		DynamicPropertyArguments["entityId"] = LinkedRootID->ToString();
		DynamicPropertyArguments["componentId"] = "script.float";
		DynamicPropertyArguments["propertyId"] = "exposure";
		DynamicPropertyArguments["value"] = 4.75;
		const uint64_t BeforeDynamicRevision = History.GetRevision();
		const Json DynamicPropertyResponse = Call(22, "entity.property.set", DynamicPropertyArguments);
		PF_CHECK(Tests, DynamicPropertyResponse["result"]["isError"] == false &&
			DynamicPropertyResponse["result"]["structuredContent"]["changed"] == true);
		PF_CHECK(Tests, History.GetRevision() == BeforeDynamicRevision + 1 && History.IsDirty());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		PF_CHECK(Tests, LinkedRootEntity.has_value());
		if (!LinkedRootEntity) return;
		auto LinkedScript = LinkedRootEntity->GetScript();
		PF_CHECK(Tests, LinkedScript && LinkedScript->has_value() && (**LinkedScript).FindFloatProperty("exposure") == 4.75f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 1);
		if (!LinkedInstance || !LinkedInstance->has_value()) return;
		auto ExposureOverride = FindPrefabOverride(**LinkedInstance, "script.float", "exposure");
		PF_CHECK(Tests, ExposureOverride != (**LinkedInstance).Overrides.end() &&
			std::get_if<float>(&ExposureOverride->Value) && *std::get_if<float>(&ExposureOverride->Value) == 4.75f);

		Json DynamicOverflowArguments = DynamicPropertyArguments;
		DynamicOverflowArguments["expectedRevision"] = History.GetRevision();
		DynamicOverflowArguments["value"] = 1000000001.0;
		const uint64_t BeforeDynamicOverflowRevision = History.GetRevision();
		const Json DynamicOverflowResponse = Call(23, "entity.property.set", DynamicOverflowArguments);
		PF_CHECK(Tests, DynamicOverflowResponse["result"]["isError"] == true &&
			History.GetRevision() == BeforeDynamicOverflowRevision && History.CanUndo() && !History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		PF_CHECK(Tests, LinkedRootEntity.has_value());
		if (!LinkedRootEntity) return;
		LinkedScript = LinkedRootEntity->GetScript();
		PF_CHECK(Tests, LinkedScript && LinkedScript->has_value() && (**LinkedScript).FindFloatProperty("exposure") == 4.75f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 1);

		Json UndoDynamicArguments = MakeIdentity();
		const Json UndoDynamicResponse = Call(24, "history.undo", UndoDynamicArguments);
		PF_CHECK(Tests, UndoDynamicResponse["result"]["isError"] == false &&
			UndoDynamicResponse["result"]["structuredContent"]["changed"] == true && History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		if (!LinkedRootEntity) { PF_CHECK(Tests, false); return; }
		LinkedScript = LinkedRootEntity->GetScript();
		PF_CHECK(Tests, LinkedScript && LinkedScript->has_value() && (**LinkedScript).FindFloatProperty("exposure") == 2.5f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.empty());
		Json RedoDynamicArguments = MakeIdentity();
		const Json RedoDynamicResponse = Call(25, "history.redo", RedoDynamicArguments);
		PF_CHECK(Tests, RedoDynamicResponse["result"]["isError"] == false &&
			RedoDynamicResponse["result"]["structuredContent"]["changed"] == true && !History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		if (!LinkedRootEntity) { PF_CHECK(Tests, false); return; }
		LinkedScript = LinkedRootEntity->GetScript();
		PF_CHECK(Tests, LinkedScript && LinkedScript->has_value() && (**LinkedScript).FindFloatProperty("exposure") == 4.75f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 1);

		Json PropertyEditArguments = MakeIdentity();
		PropertyEditArguments["entityId"] = LinkedRootID->ToString();
		PropertyEditArguments["componentId"] = "pointLight";
		PropertyEditArguments["propertyId"] = "intensity";
		PropertyEditArguments["value"] = 9.5;
		const uint64_t BeforePropertyRevision = History.GetRevision();
		const Json PropertyEditResponse = Call(22, "entity.property.set", PropertyEditArguments);
		PF_CHECK(Tests, PropertyEditResponse["result"]["isError"] == false);
		PF_CHECK(Tests, PropertyEditResponse["result"]["structuredContent"]["changed"] == true);
		PF_CHECK(Tests, History.GetRevision() == BeforePropertyRevision + 1 && History.IsDirty());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		PF_CHECK(Tests, LinkedRootEntity.has_value());
		if (!LinkedRootEntity) return;
		LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 9.5f);
		if (!LinkedRootEntity || !LinkedLight || !LinkedLight->has_value()) return;
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 2);
		if (LinkedInstance && LinkedInstance->has_value())
		{
			auto Override = FindPrefabOverride(**LinkedInstance, "pointLight", "intensity");
			PF_CHECK(Tests, Override != (**LinkedInstance).Overrides.end() &&
				std::get_if<float>(&Override->Value) && *std::get_if<float>(&Override->Value) == 9.5f);
		}

		Json StalePropertyArguments = PropertyEditArguments;
		StalePropertyArguments["expectedRevision"] = BeforePropertyRevision;
		StalePropertyArguments["value"] = 7.5;
		const Json StalePropertyResponse = Call(23, "entity.property.set", StalePropertyArguments);
		PF_CHECK(Tests, StalePropertyResponse["result"]["isError"] == true);
		PF_CHECK(Tests, History.GetRevision() == BeforePropertyRevision + 1);
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 9.5f);

		Json UndoPropertyArguments = MakeIdentity();
		const Json UndoPropertyResponse = Call(24, "history.undo", UndoPropertyArguments);
		PF_CHECK(Tests, UndoPropertyResponse["result"]["isError"] == false &&
			UndoPropertyResponse["result"]["structuredContent"]["changed"] == true);
		PF_CHECK(Tests, History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 5.25f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 1);
		if (LinkedInstance && LinkedInstance->has_value())
			PF_CHECK(Tests, FindPrefabOverride(**LinkedInstance, "script.float", "exposure") != (**LinkedInstance).Overrides.end());

		Json InvalidPropertyArguments = MakeIdentity();
		InvalidPropertyArguments["entityId"] = LinkedRootID->ToString();
		InvalidPropertyArguments["componentId"] = "pointLight";
		InvalidPropertyArguments["propertyId"] = "intensity";
		InvalidPropertyArguments["value"] = -1.0;
		const Json InvalidPropertyResponse = Call(25, "entity.property.set", InvalidPropertyArguments);
		PF_CHECK(Tests, InvalidPropertyResponse["result"]["isError"] == true);
		PF_CHECK(Tests, History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 5.25f);

		RejectPrefabOverride = true;
		Json RejectedOverrideArguments = MakeIdentity();
		RejectedOverrideArguments["entityId"] = LinkedRootID->ToString();
		RejectedOverrideArguments["componentId"] = "pointLight";
		RejectedOverrideArguments["propertyId"] = "intensity";
		RejectedOverrideArguments["value"] = 7.25;
		const Json RejectedOverrideResponse = Call(26, "entity.property.set", RejectedOverrideArguments);
		PF_CHECK(Tests, RejectedOverrideResponse["result"]["isError"] == true);
		PF_CHECK(Tests, History.GetRevision() == BeforePropertyRevision + 4);
		PF_CHECK(Tests, History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 5.25f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 1);
		RejectPrefabOverride = false;

		Json RedoPropertyArguments = MakeIdentity();
		const Json RedoPropertyResponse = Call(27, "history.redo", RedoPropertyArguments);
		PF_CHECK(Tests, RedoPropertyResponse["result"]["isError"] == false &&
			RedoPropertyResponse["result"]["structuredContent"]["changed"] == true);
		PF_CHECK(Tests, !History.CanRedo());
		LinkedRootEntity = SceneValue->FindEntity(*LinkedRootID);
		LinkedLight = LinkedRootEntity->GetPointLight();
		PF_CHECK(Tests, LinkedLight && LinkedLight->has_value() && (**LinkedLight).Intensity == 9.5f);
		LinkedInstance = LinkedRootEntity->GetPrefabInstance();
		PF_CHECK(Tests, LinkedInstance && LinkedInstance->has_value() && (**LinkedInstance).Overrides.size() == 2);

		Json SavePrefabSceneArguments = MakeIdentity();
		const Json SavePrefabSceneResponse = Call(28, "scene.save", SavePrefabSceneArguments);
		PF_CHECK(Tests, SavePrefabSceneResponse["result"]["isError"] == false && !History.IsDirty());
		Json UndoSavedPropertyArguments = MakeIdentity();
		const Json UndoSavedPropertyResponse = Call(29, "history.undo", UndoSavedPropertyArguments);
		PF_CHECK(Tests, UndoSavedPropertyResponse["result"]["structuredContent"]["changed"] == true && History.IsDirty());
		Json RedoSavedPropertyArguments = MakeIdentity();
		const Json RedoSavedPropertyResponse = Call(30, "history.redo", RedoSavedPropertyArguments);
		PF_CHECK(Tests, RedoSavedPropertyResponse["result"]["structuredContent"]["changed"] == true && !History.IsDirty());
		Scene PrefabSceneReloaded;
		PF_CHECK(Tests, SceneAssetService::Load(SceneAsset, ProjectValue.GetRootPath(), ProjectValue.GetAssetRegistry(), PrefabSceneReloaded));
		auto ReloadedPrefabRoot = PrefabSceneReloaded.FindEntity(*LinkedRootID);
		PF_CHECK(Tests, ReloadedPrefabRoot.has_value());
		if (ReloadedPrefabRoot)
		{
			auto ReloadedLight = ReloadedPrefabRoot->GetPointLight();
			auto ReloadedInstance = ReloadedPrefabRoot->GetPrefabInstance();
			PF_CHECK(Tests, ReloadedLight && ReloadedLight->has_value() && (**ReloadedLight).Intensity == 9.5f);
			PF_CHECK(Tests, ReloadedInstance && ReloadedInstance->has_value() &&
				(**ReloadedInstance).InstanceID.ToString() == PrefabCreated["instanceId"].get<std::string>() &&
				(**ReloadedInstance).SourceEntities.size() == 2 && (**ReloadedInstance).Overrides.size() == 2);
			if (ReloadedInstance && ReloadedInstance->has_value())
			{
				auto ReloadedScript = ReloadedPrefabRoot->GetScript();
				PF_CHECK(Tests, ReloadedScript && ReloadedScript->has_value() &&
					(**ReloadedScript).FindFloatProperty("exposure") == 4.75f);
				auto ReloadedChild = PrefabSceneReloaded.FindEntity(*LinkedChildID);
				PF_CHECK(Tests, ReloadedChild.has_value());
			}
		}

		Context.RuntimeActive = true;
		Json RuntimeBlockedArguments = MakeIdentity();
		RuntimeBlockedArguments["name"] = "Must not edit during Play";
		const Json RuntimeBlocked = Call(12, "scene.create_entity", RuntimeBlockedArguments);
		PF_CHECK(Tests, RuntimeBlocked["result"]["isError"] == true);
		PF_CHECK(Tests, SceneValue->GetEntityCount() == 3);
	}

	void TestMcpWorkflowDelegatesToEditorOwners(TestRunner& Tests)
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		GameplayActionMap PulseableActions;
		for (const ActionValueType Type : { ActionValueType::Digital, ActionValueType::Axis1D, ActionValueType::Axis2D })
		{
			GameplayActionDefinition Action;
			Action.Id = "pulseable." + std::to_string(static_cast<uint8_t>(Type));
			Action.Type = Type;
			Action.Context = InputContext::Gameplay;
			Action.Bindings.push_back(ActionBinding{ .Id = "keyboard", .Kind = ActionBindingKind::Button,
				.Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::D) }, .ScaleX = 1.0f });
			PulseableActions.Actions.push_back(std::move(Action));
		}
		for (const ActionValueType Type : { ActionValueType::Digital, ActionValueType::Axis1D, ActionValueType::Axis2D })
		{
			const std::string ActionID = "pulseable." + std::to_string(static_cast<uint8_t>(Type));
			auto Target = EditorMcpWorkflowTools::ResolveActionPulseTarget(PulseableActions, ActionID, "keyboard");
			PF_CHECK(Tests, Target && Target->Action->Type == Type && Target->Binding->ScaleX == 1.0f);
		}
		PF_CHECK(Tests, !EditorMcpWorkflowTools::ResolveActionPulseTarget(PulseableActions, "missing", "keyboard"));
		PF_CHECK(Tests, !EditorMcpWorkflowTools::ResolveActionPulseTarget(PulseableActions, "pulseable.2", "missing"));
		auto NonGameplay = PulseableActions;
		NonGameplay.Actions[2].Context = InputContext::RuntimeUI;
		PF_CHECK(Tests, !EditorMcpWorkflowTools::ResolveActionPulseTarget(NonGameplay, "pulseable.2", "keyboard"));
		auto InvalidBinding = PulseableActions;
		InvalidBinding.Actions[2].Bindings[0].Kind = ActionBindingKind::Axis;
		PF_CHECK(Tests, !EditorMcpWorkflowTools::ResolveActionPulseTarget(InvalidBinding, "pulseable.2", "keyboard"));
		auto ModifiedBinding = PulseableActions;
		ModifiedBinding.Actions[2].Bindings[0].ModifierCount = 1;
		PF_CHECK(Tests, !EditorMcpWorkflowTools::ResolveActionPulseTarget(ModifiedBinding, "pulseable.2", "keyboard"));

		auto ProjectID = UUID::Generate();
		auto SceneID = AssetID::Generate();
		PF_CHECK(Tests, ProjectID.has_value() && SceneID.has_value());
		if (!ProjectID || !SceneID) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) / ("PulseForge MCP workflow " + ProjectID->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct Cleanup final
		{
			std::filesystem::path Root;
			~Cleanup() { std::error_code Error; std::filesystem::remove_all(Root, Error); }
		} CleanupRoot{ Root };
		std::filesystem::create_directories(Root, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;

		EditorBuildProfileController Profiles;
		EditorMcpWorkflowToolContext Context;
		Context.BuildProfiles = &Profiles;
		Context.GameplayActions = &PulseableActions;
		Context.BuildProfileContext.SavedProjectFile = Root / "Project.pfproj";
		Context.BuildProfileContext.ProjectStartupScene = *SceneID;
		Context.BuildProfileContext.CurrentSceneAsset = *SceneID;
		bool RuntimeActive = false;
		bool ActionPulsePending = false;
		std::string SentAction;
		Context.StartPlay = [&]() -> std::expected<void, std::string>
		{
			RuntimeActive = true;
			return {};
		};
		Context.StopPlay = [&] { RuntimeActive = false; };
		Context.InspectPlay = [&](std::string_view) -> std::expected<std::string, std::string>
			{ return Json({ { "running", true }, { "score", 0 }, { "runtimeUiText", "MCP workflow HUD" },
				{ "actionPulsePending", ActionPulsePending } }).dump(); };
		Context.SendAction = [&](std::string_view Action, std::string_view Binding, size_t Frames)
			-> std::expected<std::string, std::string>
		{
			SentAction = std::string(Action) + ":" + std::string(Binding) + ":" + std::to_string(Frames);
			return std::string(R"({"queued":true})");
		};
		Context.ResolveProfilePath = [&](std::string_view Relative) -> std::expected<std::filesystem::path, std::string>
		{
			const std::filesystem::path Path = std::filesystem::u8path(Relative.begin(), Relative.end());
			if (Path.is_absolute() || Path.lexically_normal().generic_string().starts_with(".."))
				return std::unexpected("profile path escapes project");
			return Root / Path;
		};

		const auto Call = [&](std::string_view Name, const Json& Arguments = Json::object())
			-> std::expected<Json, std::string>
		{
			auto Result = EditorMcpWorkflowTools::Handle(Context, Name, Arguments.dump());
			if (!Result) return std::unexpected(Result.error());
			try { return Json::parse(*Result); }
			catch (const Json::exception& Exception) { return std::unexpected(Exception.what()); }
		};
		PF_CHECK(Tests, EditorMcpWorkflowTools::Owns("play.start"));
		PF_CHECK(Tests, !EditorMcpWorkflowTools::Owns("scene.inspect"));
		const auto Definitions = EditorMcpWorkflowTools::GetDefinitions();
		PF_CHECK(Tests, std::any_of(Definitions.begin(), Definitions.end(),
			[](const EditorMcpToolDefinition& Definition) { return Definition.Name == "play.actions.list"; }));
		const auto BuildProfileDefinition = std::find_if(Definitions.begin(), Definitions.end(),
			[](const EditorMcpToolDefinition& Definition) { return Definition.Name == "build.profile.configure"; });
		PF_CHECK(Tests, BuildProfileDefinition != Definitions.end());
		if (BuildProfileDefinition != Definitions.end())
		{
			const Json InputSchema = Json::parse(BuildProfileDefinition->InputSchemaJson);
			PF_CHECK(Tests, InputSchema["properties"]["artifactRole"]["enum"] == Json::array({ "player", "dedicatedServer" }));
		}
		auto Started = Call("play.start");
		PF_CHECK(Tests, Started && (*Started)["running"] == true && RuntimeActive);
		Context.RuntimeActive = true;
		auto ActionList = Call("play.actions.list", { { "offset", 0 }, { "limit", 2 } });
		PF_CHECK(Tests, ActionList && (*ActionList)["total"] == 3 && (*ActionList)["bindings"].size() == 2 &&
			(*ActionList)["bindings"][0]["pulseable"] == true &&
			(*ActionList)["bindings"][0]["primaryControl"] == "Key.D");
		auto ActionListTail = Call("play.actions.list", { { "offset", 2 }, { "limit", 2 } });
		PF_CHECK(Tests, ActionListTail && (*ActionListTail)["bindings"].size() == 1 &&
			(*ActionListTail)["hasMore"] == false);
		PF_CHECK(Tests, !Call("play.actions.list", { { "offset", -1 } }));
		auto Action = Call("play.send_action", { { "actionId", (*ActionList)["bindings"][0]["actionId"] },
			{ "bindingId", (*ActionList)["bindings"][0]["bindingId"] }, { "frames", 3 } });
		PF_CHECK(Tests, Action && (*Action)["queued"] == true);
		PF_CHECK(Tests, SentAction == (*ActionList)["bindings"][0]["actionId"].get<std::string>() + ":" +
			(*ActionList)["bindings"][0]["bindingId"].get<std::string>() + ":3");
		PF_CHECK(Tests, !Call("play.send_action", { { "actionId", "Interact" }, { "bindingId", "primary" }, { "frames", 601 } }));
		const auto* SavedActionMap = Context.GameplayActions;
		Context.GameplayActions = nullptr;
		PF_CHECK(Tests, !Call("play.actions.list"));
		Context.GameplayActions = SavedActionMap;
		Context.GameplayActions = &NonGameplay;
		auto UnsupportedContext = Call("play.actions.list", { { "offset", 2 }, { "limit", 1 } });
		PF_CHECK(Tests, UnsupportedContext && (*UnsupportedContext)["bindings"][0]["pulseable"] == false &&
			(*UnsupportedContext)["bindings"][0]["pulseabilityReason"].get<std::string>().find("Gameplay context") != std::string::npos);
		Context.GameplayActions = SavedActionMap;
		Context.GameplayActions = &InvalidBinding;
		auto UnsupportedBinding = Call("play.actions.list", { { "offset", 2 }, { "limit", 1 } });
		PF_CHECK(Tests, UnsupportedBinding && (*UnsupportedBinding)["bindings"][0]["pulseable"] == false &&
			(*UnsupportedBinding)["bindings"][0]["pulseabilityReason"].get<std::string>().find("keyboard Button") != std::string::npos);
		Context.GameplayActions = SavedActionMap;
		auto Inspected = Call("play.inspect");
		PF_CHECK(Tests, Inspected && (*Inspected)["score"] == 0 &&
			(*Inspected)["runtimeUiText"] == "MCP workflow HUD" && (*Inspected)["actionPulsePending"] == false);
		ActionPulsePending = true;
		auto PendingAction = Call("play.inspect");
		PF_CHECK(Tests, PendingAction && (*PendingAction)["actionPulsePending"] == true);
		ActionPulsePending = false;
		auto Stopped = Call("play.stop");
		PF_CHECK(Tests, Stopped && (*Stopped)["running"] == false && !RuntimeActive);
		Context.RuntimeActive = false;

		auto Created = Call("build.profile.create");
		PF_CHECK(Tests, Created && !(*Created)["profile"].is_null());
		auto Configured = Call("build.profile.configure", {
			{ "displayName", "MCP test profile" }, { "configuration", "Release" },
			{ "startupSceneId", SceneID->ToString() }, { "defaultOutputPath", "Build/Exports/MCP Test" },
			{ "dynamicRootIds", Json::array({ SceneID->ToString() }) },
			{ "window", { { "width", 1440 }, { "height", 900 } } }
		});
		PF_CHECK(Tests, Configured && (*Configured)["profile"]["displayName"] == "MCP test profile");
		PF_CHECK(Tests, Configured && (*Configured)["profile"]["window"]["width"] == 1440);
		auto ConfiguredServer = Call("build.profile.configure", {
			{ "artifactRole", "dedicatedServer" }, { "window", { { "width", 800 }, { "height", 600 } } }
		});
		PF_CHECK(Tests, ConfiguredServer && (*ConfiguredServer)["profile"]["artifactRole"] == "dedicatedServer" &&
			(*ConfiguredServer)["profile"]["targetPlatform"] == "linux" &&
			(*ConfiguredServer)["profile"]["architecture"] == "x64" &&
			(*ConfiguredServer)["profile"]["window"].is_null());
		Configured = Call("build.profile.configure", {
			{ "artifactRole", "player" }, { "targetPlatform", (*Configured)["profile"]["targetPlatform"] },
			{ "architecture", (*Configured)["profile"]["architecture"] }, { "configuration", "Release" },
			{ "startupSceneId", SceneID->ToString() }, { "dynamicRootIds", Json::array({ SceneID->ToString() }) },
			{ "defaultOutputPath", "Build/Exports/MCP Test" },
			{ "window", { { "width", 1440 }, { "height", 900 } } }
		});
		PF_CHECK(Tests, Configured && (*Configured)["profile"]["artifactRole"] == "player" &&
			(*Configured)["profile"]["window"]["width"] == 1440);
		PF_CHECK(Tests, !Call("build.profile.configure", { { "defaultOutputPath", "../outside" } }));
		auto Saved = Call("build.profile.save", { { "projectRelativePath", "MCP.pfbuildprofile" } });
		PF_CHECK(Tests, Saved && (*Saved)["profilePath"].get<std::string>().find("MCP.pfbuildprofile") != std::string::npos);
		auto LoadedProfile = ExportBuildProfileSerializer::Load(Root / "MCP.pfbuildprofile");
		PF_CHECK(Tests, LoadedProfile && LoadedProfile->DisplayName == "MCP test profile");
		PF_CHECK(Tests, LoadedProfile && LoadedProfile->DynamicRoots.size() == 1);
		PF_CHECK(Tests, !Call("build.validate"));
	}

	struct McpChildProject final
	{
		PulseForge::Project ProjectValue;
		std::unique_ptr<PulseForge::Scene> SceneValue;
		PulseForge::AssetID SceneAsset;
		std::filesystem::path Root;
		McpChildProject(PulseForge::Project&& Project, std::unique_ptr<PulseForge::Scene> Scene,
			PulseForge::AssetID Asset, std::filesystem::path ProjectRoot)
			: ProjectValue(std::move(Project)), SceneValue(std::move(Scene)), SceneAsset(Asset), Root(std::move(ProjectRoot)) {}
		McpChildProject(McpChildProject&&) noexcept = default;
		McpChildProject& operator=(McpChildProject&&) noexcept = default;
		McpChildProject(const McpChildProject&) = delete;
		McpChildProject& operator=(const McpChildProject&) = delete;

		~McpChildProject()
		{
			if (Root.empty()) return;
			std::error_code Error;
			std::filesystem::remove_all(Root, Error);
		}
	};

	[[nodiscard]] std::optional<McpChildProject> MakeMcpChildProject(bool SignalRelayProject)
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		auto Identifier = UUID::Generate();
		if (!Identifier) return std::nullopt;
		std::error_code Error;
		const auto SystemTempRoot = std::filesystem::temp_directory_path(Error);
		if (Error) return std::nullopt;
		// The export service intentionally rejects paths that traverse links. macOS commonly exposes
		// its temporary directory through /var, so keep this disposable fixture on its resolved path.
		const auto TempRoot = std::filesystem::canonical(SystemTempRoot, Error);
		if (Error) return std::nullopt;
		if (SignalRelayProject)
		{
#if defined(PF_SIGNAL_RELAY_TEST_PROJECT)
			const std::filesystem::path SourceProjectFile(PF_SIGNAL_RELAY_TEST_PROJECT);
			const std::filesystem::path FixtureRoot = TempRoot / ("PulseForge MCP Signal Relay " + Identifier->ToString());
			std::filesystem::copy(SourceProjectFile.parent_path(), FixtureRoot,
				std::filesystem::copy_options::recursive, Error);
			if (Error) return std::nullopt;
			auto ProjectValue = Project::Open(FixtureRoot / SourceProjectFile.filename());
			if (!ProjectValue || !ProjectValue->GetDescription().StartScene) return std::nullopt;
			const AssetID SceneAsset = *ProjectValue->GetDescription().StartScene;
			auto SceneValue = std::make_unique<Scene>();
			if (!SceneAssetService::Load(SceneAsset, ProjectValue->GetRootPath(),
					ProjectValue->GetAssetRegistry(), *SceneValue))
				return std::nullopt;
			return McpChildProject(std::move(*ProjectValue), std::move(SceneValue), SceneAsset, FixtureRoot);
#else
			return std::nullopt;
#endif
		}
		const auto ProjectFile = TempRoot / ("PulseForge MCP stdio " + Identifier->ToString()) / "Project.pfproj";
		auto Prepared = PrepareEditorProjectCreation(ProjectFile);
		if (!Prepared || !Prepared->StartupScene || !Prepared->StartupSceneAsset) return std::nullopt;
		if (CommitPreparedProjectSettings(*Prepared)) return std::nullopt;
		McpChildProject Result(std::move(Prepared->Project), std::move(Prepared->StartupScene),
			*Prepared->StartupSceneAsset, ProjectFile.parent_path());
		if (!SceneAssetService::Save(Result.SceneAsset, Result.ProjectValue.GetRootPath(),
				Result.ProjectValue.GetAssetRegistry(), *Result.SceneValue)) return std::nullopt;
		return std::optional<McpChildProject>(std::move(Result));
	}

	[[nodiscard]] int RunMcpFreshStarterStdioChild()
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		PulseForge::Log::Init(true);
		auto Fixture = MakeMcpChildProject(false);
		if (!Fixture) return 40;
		const std::filesystem::path ExportUserData = Fixture->Root.parent_path() /
			(Fixture->Root.filename().string() + " User Data");
		std::error_code ExportUserDataError;
		std::filesystem::create_directories(ExportUserData, ExportUserDataError);
		if (ExportUserDataError) return 51;
#if defined(_WIN32)
		if (!SetEnvironmentVariableW(L"PULSEFORGE_USER_DATA_DIR", ExportUserData.c_str())) return 52;
#else
		const std::string ExportUserDataText = ExportUserData.string();
		if (setenv("PULSEFORGE_USER_DATA_DIR", ExportUserDataText.c_str(), 1) != 0) return 52;
#endif
		struct ExportUserDataCleanup final
		{
			std::filesystem::path Path;
			~ExportUserDataCleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
		} CleanupExportUserData{ ExportUserData };
		std::optional<McpChildProject> RetiredFixture;
		std::optional<std::filesystem::path> CreatedProjectFile;
		std::optional<UUID> CreatedProjectID;
		std::optional<AssetID> CreatedSceneID;
		std::optional<UUID> EditedEntityID;
		std::optional<UUID> MCPAddedEntityID;
		std::optional<AssetID> MCPAddedMeshAssetID;
		std::optional<AssetID> MCPImportedMeshAssetID;
		std::optional<AssetID> PlayScriptAssetID;
		GameplayInputService GameplayInput;
		GameplayActionMap GameplayActions;
		GameplayActionDefinition StepAction;
		StepAction.Id = "mcp.step";
		StepAction.Type = ActionValueType::Digital;
		StepAction.Context = InputContext::Gameplay;
		StepAction.Bindings.push_back(ActionBinding{ .Id = "space", .Kind = ActionBindingKind::Button,
			.Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) } });
		GameplayActions.Actions.push_back(std::move(StepAction));
		InputRoutingState InputRouting;
		InputRouting.FocusedWindow = 99;
		InputRouting.Contexts[0] = { .Context = InputContext::Gameplay, .Consumes = InputDeviceMask::None,
			.OwnerWindow = 99, .Active = true };
		InputRouting.ContextCount = 1;
		std::unique_ptr<AudioSession> PlayAudioSession;
		std::unique_ptr<Scene> PlayScene;
		std::unique_ptr<SceneRuntime> PlayRuntime;
		EditorBuildProfileController BuildProfiles;
		EditorMcpWorkflowToolContext WorkflowContext;
		WorkflowContext.BuildProfiles = &BuildProfiles;
		WorkflowContext.GameplayActions = &GameplayActions;
		WorkflowContext.ResolveProfilePath = [&](std::string_view RelativePath)
			-> std::expected<std::filesystem::path, std::string>
		{
			const std::filesystem::path Relative = std::filesystem::u8path(RelativePath.begin(), RelativePath.end());
			if (Relative.empty() || Relative.is_absolute() || Relative.has_root_name() || Relative.has_root_directory())
				return std::unexpected("The profile path must be relative to the MCP fixture project.");
			for (const auto& Part : Relative)
				if (Part == "..") return std::unexpected("The profile path cannot escape the MCP fixture project.");
			return Fixture->ProjectValue.GetRootPath() / Relative;
		};
		EditorSceneEditController History;
		EditorSceneWorkspaceState Workspace;
		History.Reset(Fixture->SceneValue.get());
		History.MarkSaved(Fixture->SceneValue.get());
		EditorMcpSceneToolContext Context{
			.Project = &Fixture->ProjectValue,
			.Scene = Fixture->SceneValue.get(),
			.SceneAsset = Fixture->SceneAsset,
			.History = &History,
			.Workspace = &Workspace,
			.RuntimeActive = false,
			.RestoreState = [&](std::string_view State)
			{
				return History.Restore(State, *Fixture->SceneValue, Workspace);
			},
			.SaveScene = [&]() -> std::expected<void, std::string>
			{
				auto Saved = SceneAssetService::Save(Fixture->SceneAsset, Fixture->ProjectValue.GetRootPath(),
					Fixture->ProjectValue.GetAssetRegistry(), *Fixture->SceneValue);
				if (!Saved) return std::unexpected(Saved.error().Message);
				History.MarkSaved(Fixture->SceneValue.get());
				return {};
			}
		};
		Context.CreateProject = [&](std::string_view RelativeProjectFile, std::string_view Template)
			-> std::expected<void, std::string>
		{
			const std::filesystem::path Relative = std::filesystem::u8path(RelativeProjectFile.begin(), RelativeProjectFile.end());
			const EditorProjectCreationTemplate CreationTemplate = Template == "starter3D"
				? EditorProjectCreationTemplate::Starter3D : EditorProjectCreationTemplate::Empty;
			auto Prepared = PrepareEditorProjectCreation(Fixture->ProjectValue.GetRootPath() / Relative, CreationTemplate);
			if (!Prepared) return std::unexpected(Prepared.error().Message);
			if (!Prepared->StartupScene || !Prepared->StartupSceneAsset)
				return std::unexpected("The Starter3D creation service returned no startup scene.");
			if (auto CommitError = CommitPreparedProjectSettings(*Prepared))
				return std::unexpected(*CommitError);
			if (auto Saved = SceneAssetService::Save(*Prepared->StartupSceneAsset, Prepared->Project.GetRootPath(),
				Prepared->Project.GetAssetRegistry(), *Prepared->StartupScene); !Saved)
				return std::unexpected(Saved.error().Message);
			McpChildProject Created(std::move(Prepared->Project), std::move(Prepared->StartupScene),
				*Prepared->StartupSceneAsset, Relative.parent_path().empty()
					? Fixture->Root / Relative.stem() : Fixture->Root / Relative.parent_path());
			RetiredFixture.emplace(std::move(*Fixture));
			Fixture->Root.clear();
			Fixture.reset();
			Fixture.emplace(std::move(Created));
			Context.Project = &Fixture->ProjectValue;
			Context.Scene = Fixture->SceneValue.get();
			Context.SceneAsset = Fixture->SceneAsset;
			History.Reset(Fixture->SceneValue.get());
			History.MarkSaved(Fixture->SceneValue.get());
			Workspace.Reset();
			CreatedProjectFile = Fixture->ProjectValue.GetFilePath();
			CreatedProjectID = Fixture->ProjectValue.GetDescription().ID;
			CreatedSceneID = Fixture->SceneAsset;
			WorkflowContext.BuildProfileContext.SavedProjectFile = Fixture->ProjectValue.GetFilePath();
			WorkflowContext.BuildProfileContext.ProjectStartupScene = Fixture->SceneAsset;
			WorkflowContext.BuildProfileContext.CurrentSceneAsset = Fixture->SceneAsset;
			for (Entity Candidate : Fixture->SceneValue->GetEntities())
			{
				auto Tag = Candidate.GetTag();
				if (Tag && Tag->Name == "Starter Cube")
				{
					EditedEntityID = Candidate.GetUUID();
					break;
				}
			}
			if (!EditedEntityID) return std::unexpected("The Starter3D scene has no stable Starter Cube identity.");
			const std::filesystem::path ScriptPath = Fixture->ProjectValue.GetRootPath() / "Assets/MCP Agent Action.lua";
			{
				std::ofstream Script(ScriptPath, std::ios::binary | std::ios::trunc);
				constexpr std::string_view Source =
					"function OnUpdate()\n"
					"  if input.was_action_pressed('mcp.step') then\n"
					"    local x, y, z = entity:get_translation()\n"
					"    assert(entity:set_translation(x + 1, y, z))\n"
					"  end\n"
					"end\n";
				if (!Script) return std::unexpected("Could not create the MCP Play action fixture script.");
				Script.write(Source.data(), static_cast<std::streamsize>(Source.size()));
				Script.flush();
				if (!Script) return std::unexpected("Could not write the MCP Play action fixture script.");
			}
			auto ScriptMetadata = AssetMetadataSerializer::CreateForNewAsset(ScriptPath);
			if (!ScriptMetadata || !Fixture->ProjectValue.GetAssetRegistry().Rebuild(Fixture->ProjectValue.GetRootPath()))
				return std::unexpected("Could not register the MCP Play action fixture script.");
			PlayScriptAssetID = ScriptMetadata->ID;
			return {};
		};
		Context.ImportAsset = [&](const std::filesystem::path& SourcePath, const std::filesystem::path& DestinationPath)
			-> std::expected<AssetRecord, AssetOperationError>
		{
			auto Imported = AssetOperations::ImportFile(Fixture->ProjectValue.GetAssetRegistry(),
				Fixture->ProjectValue.GetRootPath(), SourcePath, DestinationPath);
			if (!Imported) return std::unexpected(std::move(Imported.error()));
			return Imported;
		};
		WorkflowContext.StartPlay = [&]() -> std::expected<void, std::string>
		{
			if (PlayRuntime) return std::unexpected("Play is already active in the MCP starter project.");
			if (auto Applied = GameplayInput.SetActionMap(GameplayActions); !Applied)
				return std::unexpected(Applied.error().Message);
			AudioSessionDesc AudioDescription;
			AudioDescription.Engine.OutputBackend = AudioOutputBackend::Null;
			AudioDescription.UserDataDirectory = Fixture->Root / "user-data";
			auto Audio = AudioSession::CreateForProject(Fixture->ProjectValue, std::move(AudioDescription));
			if (!Audio) return std::unexpected(Audio.error().Message);
			auto CandidateScene = std::make_unique<Scene>();
			auto Loaded = SceneAssetService::Load(Fixture->SceneAsset, Fixture->ProjectValue.GetRootPath(),
				Fixture->ProjectValue.GetAssetRegistry(), *CandidateScene);
			if (!Loaded) return std::unexpected(Loaded.error().Message);
			auto StarterCube = CandidateScene->FindEntity(*EditedEntityID);
			if (!StarterCube || !PlayScriptAssetID)
				return std::unexpected("The saved Starter3D Play fixture is unavailable.");
			if (auto Attached = StarterCube->SetScript(ScriptComponent{ *PlayScriptAssetID }); !Attached)
				return std::unexpected(Attached.error().Message);
			SceneRuntimeServices RuntimeServices{ .GameplayInput = &GameplayInput, .AudioSessionState = Audio->get() };
			auto CandidateRuntime = std::make_unique<SceneRuntime>(Fixture->ProjectValue, SceneRuntimeDesc{}, RuntimeServices);
			if (auto Started = CandidateRuntime->Start(*CandidateScene); !Started)
				return std::unexpected(Started.error().Message);
			GameplayInput.PublishFrame(InputRouting);
			if (auto Advanced = CandidateRuntime->Advance(*CandidateScene, Timestep(1.0 / 60.0)); !Advanced)
				return std::unexpected(Advanced.error().Message);
			PlayAudioSession = std::move(*Audio);
			PlayScene = std::move(CandidateScene);
			PlayRuntime = std::move(CandidateRuntime);
			return {};
		};
		WorkflowContext.StopPlay = [&]
		{
			if (PlayRuntime) PlayRuntime->Stop();
			PlayRuntime.reset();
			PlayScene.reset();
			PlayAudioSession.reset();
			GameplayInput.Reset();
		};
		WorkflowContext.InspectPlay = [&](std::string_view EntityID) -> std::expected<std::string, std::string>
		{
			Json Result = { { "running", PlayRuntime != nullptr } };
			if (!PlayScene) return Result.dump();
			const auto Entities = PlayScene->GetEntities();
			Result["entityCount"] = Entities.size();
			if (!EntityID.empty())
			{
				auto RequestedID = UUID::Parse(EntityID);
				if (!RequestedID) return std::unexpected("The requested runtime entity ID is invalid.");
				auto EntityValue = PlayScene->FindEntity(*RequestedID);
				if (!EntityValue) return std::unexpected("The requested runtime entity is unavailable.");
				auto Tag = EntityValue->GetTag();
				auto Transform = EntityValue->GetTransform();
				if (!Tag || !Transform) return std::unexpected("MCP Play fixture entity state is unavailable.");
				Result["entity"] = { { "entityId", EntityValue->GetUUID().ToString() }, { "name", Tag->Name },
					{ "translation", { Transform->Translation.x, Transform->Translation.y, Transform->Translation.z } } };
			}
			Result["scriptDiagnostics"] = PlayRuntime->GetScriptDiagnostics().size();
			return Result.dump();
		};
		WorkflowContext.SendAction = [&](std::string_view ActionID, std::string_view BindingID, size_t Frames)
			-> std::expected<std::string, std::string>
		{
			if (!PlayRuntime || !PlayScene) return std::unexpected("Start Play before sending a game action.");
			auto Target = EditorMcpWorkflowTools::ResolveActionPulseTarget(GameplayActions, ActionID, BindingID);
			if (!Target) return std::unexpected(Target.error());
			const auto& Binding = *Target->Binding;
			if (!GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = Binding.Primary, .Window = 99 }))
				return std::unexpected("Could not queue MCP Play action press.");
			for (size_t Frame = 0; Frame < Frames; ++Frame)
			{
				GameplayInput.PublishFrame(InputRouting);
				if (auto Advanced = PlayRuntime->Advance(*PlayScene, Timestep(1.0 / 60.0)); !Advanced)
					return std::unexpected(Advanced.error().Message);
			}
			if (!GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = Binding.Primary, .Window = 99 }))
				return std::unexpected("Could not queue MCP Play action release.");
			GameplayInput.PublishFrame(InputRouting);
			if (auto Advanced = PlayRuntime->Advance(*PlayScene, Timestep(1.0 / 60.0)); !Advanced)
				return std::unexpected(Advanced.error().Message);
			return Json({ { "queued", true }, { "actionId", ActionID }, { "bindingId", BindingID }, { "frames", Frames } }).dump();
		};

		auto ToolDefinitions = EditorMcpSceneTools::GetDefinitions();
		for (EditorMcpToolDefinition& Definition : EditorMcpWorkflowTools::GetDefinitions())
			ToolDefinitions.push_back(std::move(Definition));
		EditorMcpStdioServer Server;
		if (!Server.Start(std::move(ToolDefinitions), [&](std::string_view Name, std::string_view Arguments)
			{
				WorkflowContext.RuntimeActive = PlayRuntime != nullptr;
				auto Result = EditorMcpWorkflowTools::Owns(Name)
					? EditorMcpWorkflowTools::Handle(WorkflowContext, Name, Arguments)
					: EditorMcpSceneTools::Handle(Context, Name, Arguments);
				if (!Result) return Result;
				try
				{
					const Json Response = Json::parse(*Result);
					if (Name == "scene.create_entity" && Response.value("created", false))
					{
						auto ParsedID = UUID::Parse(Response.value("entityId", std::string{}));
						if (ParsedID) MCPAddedEntityID = *ParsedID;
					}
					else if (Name == "entity.component.add" && Response.value("changed", false) &&
						Response.value("componentId", std::string{}) == "meshRenderer")
					{
						auto ParsedID = UUID::Parse(Response.value("entityId", std::string{}));
						auto ParsedAsset = AssetID::Parse(Response.value("assetId", std::string{}));
						if (ParsedID && ParsedAsset)
						{
							MCPAddedEntityID = *ParsedID;
							MCPAddedMeshAssetID = *ParsedAsset;
						}
					}
					else if (Name == "assets.import_file" && Response.contains("assetId") && Response["assetId"].is_string())
					{
						auto ParsedAsset = AssetID::Parse(Response["assetId"].get<std::string>());
						if (ParsedAsset) MCPImportedMeshAssetID = *ParsedAsset;
					}
				}
				catch (const Json::exception&) { }
				return Result;
			})) return 41;
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
		while (Server.IsRunning() && std::chrono::steady_clock::now() < Deadline)
		{
			auto Polled = Server.Poll();
			if (!Polled) return 42;
			if (!*Polled) break;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (Server.IsRunning()) return 43;
		if (!CreatedProjectFile || !CreatedProjectID || !CreatedSceneID || !EditedEntityID || !MCPAddedEntityID ||
			!MCPAddedMeshAssetID || !MCPImportedMeshAssetID || PlayRuntime || History.IsDirty()) return 44;
		auto ReopenedProject = Project::Open(*CreatedProjectFile);
		if (!ReopenedProject || ReopenedProject->GetDescription().ID != *CreatedProjectID ||
			ReopenedProject->GetDescription().StartScene != CreatedSceneID) return 45;
		Scene ReopenedScene;
		if (!SceneAssetService::Load(*CreatedSceneID, ReopenedProject->GetRootPath(),
			ReopenedProject->GetAssetRegistry(), ReopenedScene)) return 46;
		const auto ReopenedCube = ReopenedScene.FindEntity(*EditedEntityID);
		if (!ReopenedCube) return 47;
		const auto ReopenedTransform = ReopenedCube->GetTransform();
		if (!ReopenedTransform || ReopenedTransform->Translation != glm::vec3(2.25f, 0.5f, -1.75f)) return 48;
		const auto ReopenedPlacedEntity = ReopenedScene.FindEntity(*MCPAddedEntityID);
		if (!ReopenedPlacedEntity) return 49;
		const auto ReopenedMeshRenderer = ReopenedPlacedEntity->GetMeshRenderer();
		if (!ReopenedMeshRenderer || !ReopenedMeshRenderer->has_value() ||
			(**ReopenedMeshRenderer).MeshAsset != *MCPAddedMeshAssetID ||
			*MCPAddedMeshAssetID != *MCPImportedMeshAssetID ||
			!ReopenedProject->GetAssetRegistry().Find(*MCPAddedMeshAssetID)) return 50;
		return 0;
	}

	[[nodiscard]] int RunMcpStdioTestChild(
		std::string_view ImportSourcePathText, bool SignalRelayProject, bool FreshStarterProject)
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		if (FreshStarterProject) return RunMcpFreshStarterStdioChild();
		PulseForge::Log::Init(true);
		auto Fixture = MakeMcpChildProject(SignalRelayProject);
		if (!Fixture) return 20;
		const std::filesystem::path ExportUserData = Fixture->Root.parent_path() /
			(Fixture->Root.filename().string() + " User Data");
		std::error_code ExportUserDataError;
		std::filesystem::create_directories(ExportUserData, ExportUserDataError);
		if (ExportUserDataError) return 21;
#if defined(_WIN32)
		if (!SetEnvironmentVariableW(L"PULSEFORGE_USER_DATA_DIR", ExportUserData.c_str())) return 22;
#else
		const std::string ExportUserDataText = ExportUserData.string();
		if (setenv("PULSEFORGE_USER_DATA_DIR", ExportUserDataText.c_str(), 1) != 0) return 22;
#endif
		struct ExportUserDataCleanup final
		{
			std::filesystem::path Path;
			~ExportUserDataCleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
		} CleanupExportUserData{ ExportUserData };
		auto UIAsset = CreateMcpRuntimeUIAsset(Fixture->ProjectValue);
		if (!UIAsset) return 24;
		const std::filesystem::path PlayScriptPath = Fixture->ProjectValue.GetRootPath() / "Assets/MCP Play Action.lua";
		{
			std::ofstream Script(PlayScriptPath, std::ios::binary | std::ios::trunc);
			constexpr std::string_view Source =
				"function OnUpdate()\n"
				"  local x, y, z = entity:get_translation()\n"
				"  if input.was_action_pressed('mcp.step') then\n"
				"    x = x + 1\n"
				"  end\n"
				"  local moveX, moveY = input.get_vector('mcp.move')\n"
				"  assert(entity:set_translation(x + moveX, y, z + moveY))\n"
				"end\n";
			if (!Script) return 26;
			Script.write(Source.data(), static_cast<std::streamsize>(Source.size()));
			Script.flush();
			if (!Script) return 27;
		}
		auto PlayScriptMetadata = AssetMetadataSerializer::CreateForNewAsset(PlayScriptPath);
		if (!PlayScriptMetadata || !Fixture->ProjectValue.GetAssetRegistry().Rebuild(Fixture->ProjectValue.GetRootPath())) return 28;
		GameplayInputService GameplayInput;
		GameplayActionMap PlayActionMap;
		if (SignalRelayProject)
		{
			auto LoadedActionMap = LoadProjectGameplayActionMap(Fixture->ProjectValue.GetRootPath());
			if (!LoadedActionMap) return 29;
			PlayActionMap = std::move(*LoadedActionMap);
		}
		GameplayActionDefinition StepAction;
		StepAction.Id = "mcp.step";
		StepAction.Type = ActionValueType::Digital;
		StepAction.Context = InputContext::Gameplay;
		StepAction.Bindings.push_back(ActionBinding{ .Id = "space",
			.Kind = ActionBindingKind::Button, .Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::Space) } });
		PlayActionMap.Actions.push_back(std::move(StepAction));
		GameplayActionDefinition MoveAction;
		MoveAction.Id = "mcp.move";
		MoveAction.Type = ActionValueType::Axis2D;
		MoveAction.Context = InputContext::Gameplay;
		MoveAction.Bindings.push_back(ActionBinding{ .Id = "right", .Kind = ActionBindingKind::Button,
			.Primary = { InputDevice::Keyboard, static_cast<uint16_t>(InputKey::D) }, .ScaleX = 1.0f });
		PlayActionMap.Actions.push_back(std::move(MoveAction));
		if (!GameplayInput.SetActionMap(PlayActionMap)) return 29;
		InputRoutingState PlayInputRouting;
		PlayInputRouting.FocusedWindow = 99;
		PlayInputRouting.Contexts[0] = { .Context = InputContext::Gameplay,
			.Consumes = InputDeviceMask::None, .OwnerWindow = 99, .Active = true };
		PlayInputRouting.ContextCount = 1;
		EditorDocumentManager UIDocuments;
		EditorDocumentEditorRegistry UIEditors;
		EditorStyle UIStyle;
		EditorRuntimeUIDocumentEditor UIDocumentEditor(UIDocuments, UIEditors, UIStyle);
		if (!UIDocumentEditor.Register()) return 25;
		EditorMcpRuntimeUIToolContext UIContext{
			.Project = &Fixture->ProjectValue,
			.Documents = &UIDocuments,
			.DocumentEditor = &UIDocumentEditor,
			.RuntimeActive = false
		};
		EditorSceneEditController History;
		EditorSceneWorkspaceState Workspace;
		History.Reset(Fixture->SceneValue.get());
		History.MarkSaved(Fixture->SceneValue.get());
		EditorMcpSceneToolContext Context{
			.Project = &Fixture->ProjectValue, .Scene = Fixture->SceneValue.get(), .SceneAsset = Fixture->SceneAsset,
			.History = &History, .Workspace = &Workspace, .RuntimeActive = false,
			.RestoreState = [&](std::string_view State) { return History.Restore(State, *Fixture->SceneValue, Workspace); },
			.SaveScene = [&]() -> std::expected<void, std::string>
			{
				auto Saved = SceneAssetService::Save(Fixture->SceneAsset, Fixture->ProjectValue.GetRootPath(),
					Fixture->ProjectValue.GetAssetRegistry(), *Fixture->SceneValue);
				if (!Saved) return std::unexpected(Saved.error().Message);
				History.MarkSaved(Fixture->SceneValue.get());
				return {};
			}
		};
		Context.ImportAsset = [&](const std::filesystem::path& SourcePath,
			const std::filesystem::path& DestinationPath)
			-> std::expected<AssetRecord, AssetOperationError>
		{
			auto Imported = AssetOperations::ImportFile(Fixture->ProjectValue.GetAssetRegistry(),
				Fixture->ProjectValue.GetRootPath(), SourcePath, DestinationPath);
			if (!Imported) return std::unexpected(std::move(Imported.error()));
			const auto ImportedPath = Fixture->ProjectValue.GetRootPath() / Imported->ProjectRelativePath;
			std::ifstream ImportedFile(ImportedPath, std::ios::binary);
			const std::string ImportedContents((std::istreambuf_iterator<char>(ImportedFile)), std::istreambuf_iterator<char>());
			auto ImportedMetadata = AssetMetadataSerializer::LoadFromFile(AssetMetadataSerializer::GetSidecarPath(ImportedPath));
			const auto Registered = Fixture->ProjectValue.GetAssetRegistry().Find(Imported->ID);
			if (!ImportedFile.is_open() || ImportedContents != "MCP stdio asset import regression payload" ||
				!ImportedMetadata || ImportedMetadata->ID != Imported->ID || !Registered ||
				Registered->ProjectRelativePath != Imported->ProjectRelativePath)
				return std::unexpected(AssetOperationError{ AssetOperationErrorCode::FilesystemFailure, ImportedPath,
					"The MCP import regression could not verify copied bytes, metadata identity and refreshed registry." });
			return Imported;
		};
		std::unique_ptr<AudioSession> PlayAudioSession;
		std::unique_ptr<Scene> PlayScene;
		std::unique_ptr<SceneRuntime> PlayRuntime;
		EditorBuildProfileController BuildProfiles;
		EditorMcpWorkflowToolContext WorkflowContext;
		WorkflowContext.BuildProfiles = &BuildProfiles;
		WorkflowContext.GameplayActions = &GameplayInput.GetActionMap();
		WorkflowContext.BuildProfileContext.SavedProjectFile = Fixture->ProjectValue.GetFilePath();
		WorkflowContext.BuildProfileContext.ProjectStartupScene = Fixture->SceneAsset;
		WorkflowContext.BuildProfileContext.CurrentSceneAsset = Fixture->SceneAsset;
		WorkflowContext.ResolveProfilePath = [&](std::string_view RelativePath) -> std::expected<std::filesystem::path, std::string>
		{
			const std::filesystem::path Relative = std::filesystem::u8path(RelativePath.begin(), RelativePath.end());
			if (Relative.empty() || Relative.is_absolute() || Relative.has_root_name() || Relative.has_root_directory())
				return std::unexpected("The profile path must be relative to the MCP fixture project.");
			for (const auto& Part : Relative)
				if (Part == "..") return std::unexpected("The profile path cannot escape the MCP fixture project.");
			return Fixture->ProjectValue.GetRootPath() / Relative;
		};
		WorkflowContext.HandleUI = [&](std::string_view Name, std::string_view Arguments)
			{ return EditorMcpRuntimeUITools::Handle(UIContext, Name, Arguments); };
		WorkflowContext.StartPlay = [&]() -> std::expected<void, std::string>
		{
			if (PlayRuntime) return std::unexpected("Play is already running in the MCP fixture.");
			if (auto Applied = GameplayInput.SetActionMap(PlayActionMap); !Applied)
				return std::unexpected(Applied.error().Message);
			AudioSessionDesc AudioDescription;
			AudioDescription.Engine.OutputBackend = AudioOutputBackend::Null;
			AudioDescription.UserDataDirectory = Fixture->Root / "user-data";
			auto Audio = AudioSession::CreateForProject(Fixture->ProjectValue, std::move(AudioDescription));
			if (!Audio) return std::unexpected(Audio.error().Message);
			auto CandidateScene = std::make_unique<Scene>();
			auto Loaded = SceneAssetService::Load(Fixture->SceneAsset, Fixture->ProjectValue.GetRootPath(),
				Fixture->ProjectValue.GetAssetRegistry(), *CandidateScene);
			if (!Loaded) return std::unexpected(Loaded.error().Message);
			auto Entities = CandidateScene->GetEntities();
			const auto AuthoredActor = std::find_if(Entities.begin(), Entities.end(), [](Entity Candidate)
			{
				auto Tag = Candidate.GetTag();
				return Tag && Tag->Name == "MCP runtime actor";
			});
			if (AuthoredActor == Entities.end())
				return std::unexpected("The saved scene does not contain the entity authored through MCP.");
			const UUID ActorIdentifier = AuthoredActor->GetUUID();
			if (auto Attached = AuthoredActor->SetScript(ScriptComponent{ PlayScriptMetadata->ID }); !Attached)
				return std::unexpected(Attached.error().Message);
			SceneRuntimeServices RuntimeServices{ .GameplayInput = &GameplayInput, .AudioSessionState = Audio->get() };
			auto CandidateRuntime = std::make_unique<SceneRuntime>(Fixture->ProjectValue, SceneRuntimeDesc{}, RuntimeServices);
			if (auto Started = CandidateRuntime->Start(*CandidateScene); !Started)
				return std::unexpected(Started.error().Message);
			GameplayInput.PublishFrame(PlayInputRouting);
			if (auto Advanced = CandidateRuntime->Advance(*CandidateScene, Timestep(1.0 / 60.0)); !Advanced)
				return std::unexpected(Advanced.error().Message);
			PlayAudioSession = std::move(*Audio);
			PlayScene = std::move(CandidateScene);
			PlayRuntime = std::move(CandidateRuntime);
			return {};
		};
		WorkflowContext.StopPlay = [&]
		{
			if (PlayRuntime) PlayRuntime->Stop();
			PlayRuntime.reset();
			PlayScene.reset();
			PlayAudioSession.reset();
			GameplayInput.Reset();
		};
		WorkflowContext.InspectPlay = [&](std::string_view EntityID) -> std::expected<std::string, std::string>
		{
			Json Result = { { "running", PlayRuntime != nullptr } };
			if (PlayScene)
			{
				const auto Entities = PlayScene->GetEntities();
				Result["entityCount"] = Entities.size();
				if (!EntityID.empty())
				{
					auto RequestedEntityID = UUID::Parse(EntityID);
					if (!RequestedEntityID)
						return std::unexpected("The requested runtime entity ID is invalid.");
					auto Entity = PlayScene->FindEntity(*RequestedEntityID);
					if (!Entity) return std::unexpected("The requested runtime entity is unavailable.");
					auto Tag = Entity->GetTag();
					auto Transform = Entity->GetTransform();
					if (!Tag || !Transform) return std::unexpected("MCP Play fixture entity state is unavailable.");
					Result["entity"] = { { "entityId", Entity->GetUUID().ToString() }, { "name", Tag->Name },
						{ "translation", { Transform->Translation.x, Transform->Translation.y, Transform->Translation.z } },
						{ "rotation", { Transform->Rotation.w, Transform->Rotation.x, Transform->Rotation.y, Transform->Rotation.z } },
						{ "scale", { Transform->Scale.x, Transform->Scale.y, Transform->Scale.z } } };
				}
				Result["scriptDiagnostics"] = PlayRuntime->GetScriptDiagnostics().size();
				std::string RuntimeUIText;
				for (const RuntimeUIDrawCommand& Command : PlayRuntime->GetRuntimeUIDrawCommands())
				{
					if (!Command.Text.empty())
					{
						if (!RuntimeUIText.empty()) RuntimeUIText += "\n";
						RuntimeUIText += Command.Text;
					}
				}
				Result["runtimeUiText"] = RuntimeUIText;
			}
			return Result.dump();
		};
		WorkflowContext.SendAction = [&](std::string_view ActionID, std::string_view BindingID, size_t Frames)
			-> std::expected<std::string, std::string>
		{
			if (!PlayRuntime || !PlayScene) return std::unexpected("Start Play before sending a game action.");
			auto Target = EditorMcpWorkflowTools::ResolveActionPulseTarget(GameplayInput.GetActionMap(), ActionID, BindingID);
			if (!Target) return std::unexpected(Target.error());
			const auto& Action = *Target->Action;
			const auto& Binding = *Target->Binding;
			if (!GameplayInput.QueueEvent({ .Kind = InputEventKind::Pressed, .Control = Binding.Primary, .Window = 99 }))
				return std::unexpected("Could not queue MCP Play action press.");
			for (size_t Frame = 0; Frame < Frames; ++Frame)
			{
				GameplayInput.PublishFrame(PlayInputRouting);
				auto Advanced = PlayRuntime->Advance(*PlayScene, Timestep(1.0 / 60.0));
				if (!Advanced) return std::unexpected(Advanced.error().Message);
			}
			if (!GameplayInput.QueueEvent({ .Kind = InputEventKind::Released, .Control = Binding.Primary, .Window = 99 }))
				return std::unexpected("Could not queue MCP Play action release.");
			GameplayInput.PublishFrame(PlayInputRouting);
			auto Released = PlayRuntime->Advance(*PlayScene, Timestep(1.0 / 60.0));
			if (!Released) return std::unexpected(Released.error().Message);
			return Json({ { "queued", true }, { "actionId", Action.Id }, { "bindingId", Binding.Id }, { "frames", Frames } }).dump();
		};
		auto Tools = EditorMcpSceneTools::GetDefinitions();
		for (auto& Definition : EditorMcpWorkflowTools::GetDefinitions()) Tools.push_back(std::move(Definition));
		EditorMcpStdioServer Server;
		if (!Server.Start(std::move(Tools), [&](std::string_view Name, std::string_view Arguments)
			{
				WorkflowContext.RuntimeActive = PlayRuntime != nullptr;
				if (EditorMcpWorkflowTools::Owns(Name)) return EditorMcpWorkflowTools::Handle(WorkflowContext, Name, Arguments);
				return EditorMcpSceneTools::Handle(Context, Name, Arguments);
			})) return 21;
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(105);
		while (Server.IsRunning() && std::chrono::steady_clock::now() < Deadline)
		{
			auto Polled = Server.Poll();
			if (!Polled) return 22;
			if (!*Polled) break;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (Server.IsRunning()) return 23;
		return 0;
	}

	void TestMcpStdioClientUsesRegisteredTransport(TestRunner& Tests, bool SignalRelayProject, bool FreshStarterProject = false)
	{
		const auto Executable = PulseForge::Platform::GetExecutablePath();
		PF_CHECK(Tests, Executable.has_value());
		if (!Executable) return;
		auto ImportSourceIdentifier = PulseForge::UUID::Generate();
		PF_CHECK(Tests, ImportSourceIdentifier.has_value());
		if (!ImportSourceIdentifier) return;
		const std::filesystem::path ImportSourcePath = FreshStarterProject
			? std::filesystem::path(PF_EDITOR_WORKFLOW_GLTF)
			: std::filesystem::temp_directory_path() / ("PulseForgeMcpImport_" + ImportSourceIdentifier->ToString() + ".bin");
		constexpr std::string_view ImportContents = "MCP stdio asset import regression payload";
		if (!FreshStarterProject)
		{
			std::ofstream Source(ImportSourcePath, std::ios::binary | std::ios::trunc);
			PF_CHECK(Tests, Source.is_open());
			if (!Source) return;
			Source.write(ImportContents.data(), static_cast<std::streamsize>(ImportContents.size()));
			Source.flush();
			PF_CHECK(Tests, static_cast<bool>(Source));
			if (!Source) return;
		}
		struct ImportSourceCleanup final
		{
			std::filesystem::path Path;
			bool Remove = false;
			~ImportSourceCleanup() { if (Remove) { std::error_code Error; std::filesystem::remove(Path, Error); } }
		} ImportSourceFile{ ImportSourcePath, !FreshStarterProject };
		const std::string ImportSourcePathText = ImportSourcePath.generic_string();
		std::string InputBuffer;
#if defined(_WIN32)
		SECURITY_ATTRIBUTES Security{ sizeof(Security), nullptr, TRUE };
		HANDLE ChildInputRead = nullptr, ParentInputWrite = nullptr;
		HANDLE ParentOutputRead = nullptr, ChildOutputWrite = nullptr;
		PF_CHECK(Tests, CreatePipe(&ChildInputRead, &ParentInputWrite, &Security, 0) != FALSE);
		PF_CHECK(Tests, CreatePipe(&ParentOutputRead, &ChildOutputWrite, &Security, 0) != FALSE);
		if (!ChildInputRead || !ParentInputWrite || !ParentOutputRead || !ChildOutputWrite) return;
		(void)SetHandleInformation(ParentInputWrite, HANDLE_FLAG_INHERIT, 0);
		(void)SetHandleInformation(ParentOutputRead, HANDLE_FLAG_INHERIT, 0);
		STARTUPINFOW Startup{};
		Startup.cb = sizeof(Startup);
		Startup.dwFlags = STARTF_USESTDHANDLES;
		Startup.hStdInput = ChildInputRead;
		Startup.hStdOutput = ChildOutputWrite;
		Startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
		PROCESS_INFORMATION Process{};
		const std::wstring ImportSourcePathWide = ImportSourcePath.native();
		std::wstring Command = L"\"" + Executable->native() + L"\" --mcp-test-stdio-child \"" +
			ImportSourcePathWide + L"\"";
		if (SignalRelayProject) Command += L" --signal-relay";
		if (FreshStarterProject) Command += L" --fresh-starter";
		std::vector<wchar_t> MutableCommand(Command.begin(), Command.end());
		MutableCommand.push_back(L'\0');
		const BOOL Spawned = CreateProcessW(Executable->c_str(), MutableCommand.data(), nullptr, nullptr, TRUE,
			CREATE_NO_WINDOW, nullptr, nullptr, &Startup, &Process);
		PF_CHECK(Tests, Spawned != FALSE);
		CloseHandle(ChildInputRead);
		CloseHandle(ChildOutputWrite);
		if (!Spawned) { CloseHandle(ParentInputWrite); CloseHandle(ParentOutputRead); return; }
		struct ProcessHandles final
		{
			HANDLE Input, Output, Process, Thread;
			~ProcessHandles() { if (Input) CloseHandle(Input); if (Output) CloseHandle(Output); if (Thread) CloseHandle(Thread); if (Process) CloseHandle(Process); }
		} Handles{ ParentInputWrite, ParentOutputRead, Process.hProcess, Process.hThread };
		const auto Exchange = [&](Json Request) -> std::optional<Json>
		{
			std::string Frame = Request.dump() + "\n";
			DWORD Written = 0;
			if (!WriteFile(Handles.Input, Frame.data(), static_cast<DWORD>(Frame.size()), &Written, nullptr) || Written != Frame.size())
				return std::nullopt;
			const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
			while (std::chrono::steady_clock::now() < Deadline)
			{
				DWORD Available = 0;
				if (PeekNamedPipe(Handles.Output, nullptr, 0, nullptr, &Available, nullptr) && Available > 0)
				{
					std::array<char, 4096> Buffer{};
					DWORD Read = 0;
					if (!ReadFile(Handles.Output, Buffer.data(), (std::min)(Available, static_cast<DWORD>(Buffer.size())), &Read, nullptr))
						return std::nullopt;
					InputBuffer.append(Buffer.data(), Read);
					const size_t Newline = InputBuffer.find('\n');
					if (Newline != std::string::npos)
					{
						std::string Line = InputBuffer.substr(0, Newline);
						InputBuffer.erase(0, Newline + 1);
						try { return Json::parse(Line); } catch (const Json::exception&) { return std::nullopt; }
					}
				}
				if (WaitForSingleObject(Handles.Process, 0) == WAIT_OBJECT_0) return std::nullopt;
				Sleep(1);
			}
			return std::nullopt;
		};
		const auto Notify = [&](Json Notification)
		{
			const std::string Frame = Notification.dump() + "\n";
			DWORD Written = 0;
			return WriteFile(Handles.Input, Frame.data(), static_cast<DWORD>(Frame.size()), &Written, nullptr) != FALSE &&
				Written == Frame.size();
		};
#else
		int ChildInput[2]{ -1, -1 }, ChildOutput[2]{ -1, -1 };
		PF_CHECK(Tests, pipe(ChildInput) == 0 && pipe(ChildOutput) == 0);
		if (ChildInput[0] < 0 || ChildOutput[0] < 0) return;
		const pid_t Child = fork();
		PF_CHECK(Tests, Child >= 0);
		if (Child < 0) return;
		if (Child == 0)
		{
			(void)dup2(ChildInput[0], STDIN_FILENO);
			(void)dup2(ChildOutput[1], STDOUT_FILENO);
			close(ChildInput[0]); close(ChildInput[1]); close(ChildOutput[0]); close(ChildOutput[1]);
		if (SignalRelayProject)
			execl(Executable->c_str(), Executable->c_str(), "--mcp-test-stdio-child",
				ImportSourcePathText.c_str(), "--signal-relay", static_cast<char*>(nullptr));
		else if (FreshStarterProject)
			execl(Executable->c_str(), Executable->c_str(), "--mcp-test-stdio-child",
				ImportSourcePathText.c_str(), "--fresh-starter", static_cast<char*>(nullptr));
		else
			execl(Executable->c_str(), Executable->c_str(), "--mcp-test-stdio-child",
				ImportSourcePathText.c_str(), static_cast<char*>(nullptr));
			::_exit(127);
		}
		close(ChildInput[0]); close(ChildOutput[1]);
		struct ProcessHandles final
		{
			int Input, Output;
			pid_t Process;
			~ProcessHandles() { if (Input >= 0) close(Input); if (Output >= 0) close(Output); if (Process > 0) { int Status = 0; (void)waitpid(Process, &Status, 0); } }
		} Handles{ ChildInput[1], ChildOutput[0], Child };
		const auto Exchange = [&](Json Request) -> std::optional<Json>
		{
			std::string Frame = Request.dump() + "\n";
			if (write(Handles.Input, Frame.data(), Frame.size()) != static_cast<ssize_t>(Frame.size())) return std::nullopt;
			const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
			while (std::chrono::steady_clock::now() < Deadline)
			{
				pollfd Descriptor{ .fd = Handles.Output, .events = POLLIN, .revents = 0 };
				if (poll(&Descriptor, 1, 20) > 0)
				{
					std::array<char, 4096> Buffer{};
					const ssize_t Read = read(Handles.Output, Buffer.data(), Buffer.size());
					if (Read <= 0) return std::nullopt;
					InputBuffer.append(Buffer.data(), static_cast<size_t>(Read));
					const size_t Newline = InputBuffer.find('\n');
					if (Newline != std::string::npos)
					{
						std::string Line = InputBuffer.substr(0, Newline);
						InputBuffer.erase(0, Newline + 1);
						try { return Json::parse(Line); } catch (const Json::exception&) { return std::nullopt; }
					}
				}
			}
			return std::nullopt;
		};
		const auto Notify = [&](Json Notification)
		{
			const std::string Frame = Notification.dump() + "\n";
			size_t Offset = 0;
			while (Offset < Frame.size())
			{
				const ssize_t Written = write(Handles.Input, Frame.data() + Offset, Frame.size() - Offset);
				if (Written < 0 && errno == EINTR) continue;
				if (Written <= 0) return false;
				Offset += static_cast<size_t>(Written);
			}
			return true;
		};
#endif
		const auto FinishChild = [&]() -> std::optional<int>
		{
#if defined(_WIN32)
			if (Handles.Input)
			{
				CloseHandle(Handles.Input);
				Handles.Input = nullptr;
			}
			if (WaitForSingleObject(Handles.Process, 15000) != WAIT_OBJECT_0)
			{
				(void)TerminateProcess(Handles.Process, 255);
				(void)WaitForSingleObject(Handles.Process, INFINITE);
				return std::nullopt;
			}
			DWORD ExitCode = 255;
			if (!GetExitCodeProcess(Handles.Process, &ExitCode)) return std::nullopt;
			return static_cast<int>(ExitCode);
#else
			if (Handles.Input >= 0)
			{
				close(Handles.Input);
				Handles.Input = -1;
			}
			int Status = 0;
			pid_t WaitResult = -1;
			do { WaitResult = waitpid(Handles.Process, &Status, 0); } while (WaitResult < 0 && errno == EINTR);
			Handles.Process = -1;
			if (WaitResult < 0 || !WIFEXITED(Status)) return std::nullopt;
			return WEXITSTATUS(Status);
#endif
		};
		const Json Initialize = { { "jsonrpc", "2.0" }, { "id", 1 }, { "method", "initialize" },
			{ "params", { { "protocolVersion", "2025-11-25" }, { "capabilities", Json::object() },
				{ "clientInfo", { { "name", "PulseForge standard MCP regression" }, { "version", "1" } } } } } };
		auto Initialized = Exchange(Initialize);
		PF_CHECK(Tests, Initialized && (*Initialized)["result"]["protocolVersion"] == "2025-11-25");
		PF_CHECK(Tests, Initialized && (*Initialized)["result"]["capabilities"]["tools"]["listChanged"] == false);
		PF_CHECK(Tests, Initialized && (*Initialized)["result"]["serverInfo"]["name"].is_string());
		PF_CHECK(Tests, Notify({ { "jsonrpc", "2.0" }, { "method", "notifications/initialized" } }));
		const auto PlainParams = [&](Json Parameters = Json::object())
		{
			return Parameters;
		};
		auto Tools = Exchange({ { "jsonrpc", "2.0" }, { "id", 2 }, { "method", "tools/list" },
			{ "params", PlainParams() } });
		PF_CHECK(Tests, Tools && (*Tools)["result"]["tools"].size() >= 14);
		PF_CHECK(Tests, Tools && (FreshStarterProject || std::any_of((*Tools)["result"]["tools"].begin(),
			(*Tools)["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "ui.set_text"; })));
		PF_CHECK(Tests, Tools && std::any_of((*Tools)["result"]["tools"].begin(), (*Tools)["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "entity.components.available"; }));
		PF_CHECK(Tests, Tools && std::any_of((*Tools)["result"]["tools"].begin(), (*Tools)["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "entity.component.add"; }));
		if (FreshStarterProject)
		{
			const auto CallTool = [&](int ID, std::string_view Name, Json Arguments = Json::object())
			{
				return Exchange({ { "jsonrpc", "2.0" }, { "id", ID }, { "method", "tools/call" },
					{ "params", PlainParams({ { "name", Name }, { "arguments", std::move(Arguments) } }) } });
			};
			auto InitialProject = CallTool(3, "project.inspect");
			PF_CHECK(Tests, InitialProject && (*InitialProject)["result"]["isError"] == false);
			if (!InitialProject || (*InitialProject)["result"]["isError"] != false) return;
			const Json InitialProjectInfo = (*InitialProject)["result"]["structuredContent"];
			auto CreateProject = CallTool(4, "project.create", {
				{ "projectId", InitialProjectInfo["projectId"] },
				{ "projectFile", "AgentGame/AgentGame.pfproj" }, { "template", "starter3D" } });
			PF_CHECK(Tests, CreateProject && (*CreateProject)["result"]["isError"] == false &&
				(*CreateProject)["result"]["structuredContent"]["created"] == true);
			if (!CreateProject || (*CreateProject)["result"]["isError"] != false) return;
			auto ProjectAfterCreate = CallTool(5, "project.inspect");
			PF_CHECK(Tests, ProjectAfterCreate && (*ProjectAfterCreate)["result"]["isError"] == false);
			if (!ProjectAfterCreate || (*ProjectAfterCreate)["result"]["isError"] != false) return;
			const Json NewProjectInfo = (*ProjectAfterCreate)["result"]["structuredContent"];
			PF_CHECK(Tests, NewProjectInfo["projectId"] != InitialProjectInfo["projectId"] &&
				NewProjectInfo["projectFile"] == "AgentGame.pfproj" &&
				NewProjectInfo["startupSceneId"].is_string() &&
				NewProjectInfo["sceneId"] == NewProjectInfo["startupSceneId"]);
			auto ImportMesh = CallTool(65, "assets.import_file", {
				{ "projectId", NewProjectInfo["projectId"] }, { "sourcePath", ImportSourcePathText },
				{ "destinationPath", "Assets/Models/Imported Workflow Cube.gltf" } });
			PF_CHECK(Tests, ImportMesh && (*ImportMesh)["result"]["isError"] == false &&
				(*ImportMesh)["result"]["structuredContent"]["projectRelativePath"] ==
					"Assets/Models/Imported Workflow Cube.gltf");
			if (!ImportMesh || (*ImportMesh)["result"]["isError"] != false) return;
			const std::string ImportedMeshAssetID = (*ImportMesh)["result"]["structuredContent"]["assetId"].get<std::string>();
			auto AssetsAfterImport = CallTool(66, "assets.list", { { "limit", 256 } });
			bool ImportedMeshListed = false;
			if (AssetsAfterImport && (*AssetsAfterImport)["result"]["isError"] == false)
				for (const Json& Asset : (*AssetsAfterImport)["result"]["structuredContent"]["assets"])
					ImportedMeshListed = ImportedMeshListed ||
						(Asset.value("assetId", std::string{}) == ImportedMeshAssetID &&
						Asset.value("path", std::string{}) == "Assets/Models/Imported Workflow Cube.gltf");
			PF_CHECK(Tests, ImportedMeshListed);
			auto SceneBeforeEdit = CallTool(6, "scene.inspect", { { "limit", 16 } });
			PF_CHECK(Tests, SceneBeforeEdit && (*SceneBeforeEdit)["result"]["isError"] == false &&
				(*SceneBeforeEdit)["result"]["structuredContent"]["entityCount"] == 4 &&
				(*SceneBeforeEdit)["result"]["structuredContent"]["dirty"] == false &&
				(*SceneBeforeEdit)["result"]["structuredContent"]["canUndo"] == false);
			if (!SceneBeforeEdit || (*SceneBeforeEdit)["result"]["isError"] != false) return;
			const Json SceneBeforeInfo = (*SceneBeforeEdit)["result"]["structuredContent"];
			const auto Cube = std::find_if(SceneBeforeInfo["entities"].begin(), SceneBeforeInfo["entities"].end(),
				[](const Json& Entity) { return Entity.value("name", std::string{}) == "Starter Cube"; });
			PF_CHECK(Tests, Cube != SceneBeforeInfo["entities"].end());
			if (Cube == SceneBeforeInfo["entities"].end()) return;
			const std::string CubeID = Cube->value("entityId", std::string{});
			const Json OriginalTranslation = (*Cube)["transform"]["translation"];
			const auto MakeIdentity = [&](const Json& Revision)
			{
				return Json{ { "projectId", NewProjectInfo["projectId"] }, { "sceneId", NewProjectInfo["sceneId"] },
					{ "entityId", CubeID }, { "expectedRevision", Revision } };
			};
			auto DiscoverProperties = CallTool(7, "entity.properties.inspect", MakeIdentity(SceneBeforeInfo["revision"]));
			PF_CHECK(Tests, DiscoverProperties && (*DiscoverProperties)["result"]["isError"] == false);
			bool DiscoveredTranslation = false;
			if (DiscoverProperties)
				for (const Json& Property : (*DiscoverProperties)["result"]["structuredContent"]["properties"])
					DiscoveredTranslation = DiscoveredTranslation || (Property.value("componentId", std::string{}) == "transform" &&
						Property.value("propertyId", std::string{}) == "translation" && Property.value("editable", false));
			PF_CHECK(Tests, DiscoveredTranslation);
			auto CubeProperties = CallTool(50, "entity.properties.inspect", MakeIdentity(SceneBeforeInfo["revision"]));
			PF_CHECK(Tests, CubeProperties && (*CubeProperties)["result"]["isError"] == false);
			std::optional<std::string> StarterMeshAssetID;
			if (CubeProperties && (*CubeProperties)["result"]["isError"] == false)
				for (const Json& Property : (*CubeProperties)["result"]["structuredContent"]["properties"])
					if (Property.value("componentId", std::string{}) == "meshRenderer" &&
						Property.value("propertyId", std::string{}) == "meshAsset" && Property["value"].is_string())
						StarterMeshAssetID = Property["value"].get<std::string>();
			PF_CHECK(Tests, StarterMeshAssetID.has_value());
			if (!StarterMeshAssetID) return;
			const auto MakeSceneIdentity = [&](const Json& Revision)
			{
				return Json{ { "projectId", NewProjectInfo["projectId"] }, { "sceneId", NewProjectInfo["sceneId"] },
					{ "expectedRevision", Revision } };
			};
			Json CreatePlacedEntityArguments = MakeSceneIdentity(SceneBeforeInfo["revision"]);
			CreatePlacedEntityArguments["name"] = "MCP Placed Model";
			auto CreatePlacedEntity = CallTool(51, "scene.create_entity", CreatePlacedEntityArguments);
			PF_CHECK(Tests, CreatePlacedEntity && (*CreatePlacedEntity)["result"]["isError"] == false);
			if (!CreatePlacedEntity || (*CreatePlacedEntity)["result"]["isError"] != false) return;
			const Json CreatedPlacedEntityInfo = (*CreatePlacedEntity)["result"]["structuredContent"];
			const std::string PlacedEntityID = CreatedPlacedEntityInfo["entityId"].get<std::string>();
			const Json PlacedEntityIdentity = { { "projectId", NewProjectInfo["projectId"] },
				{ "sceneId", NewProjectInfo["sceneId"] }, { "entityId", PlacedEntityID } };
			auto AvailableComponents = CallTool(52, "entity.components.available", PlacedEntityIdentity);
			PF_CHECK(Tests, AvailableComponents && (*AvailableComponents)["result"]["isError"] == false);
			bool MeshRendererAvailable = false;
			if (AvailableComponents && (*AvailableComponents)["result"]["isError"] == false)
				for (const Json& Option : (*AvailableComponents)["result"]["structuredContent"]["components"])
					MeshRendererAvailable = MeshRendererAvailable ||
						(Option.value("componentId", std::string{}) == "meshRenderer" &&
							Option.value("requiredAssetType", std::string{}) == "mesh");
			PF_CHECK(Tests, MeshRendererAvailable);
			Json AddMeshArguments = MakeSceneIdentity(CreatedPlacedEntityInfo["revision"]);
			AddMeshArguments["entityId"] = PlacedEntityID;
			AddMeshArguments["componentId"] = "meshRenderer";
			auto MissingMeshAsset = CallTool(53, "entity.component.add", AddMeshArguments);
			PF_CHECK(Tests, MissingMeshAsset && (*MissingMeshAsset)["result"]["isError"] == true);
			Json WrongMeshAsset = AddMeshArguments;
			WrongMeshAsset["assetId"] = NewProjectInfo["sceneId"];
			auto RejectedMeshAsset = CallTool(54, "entity.component.add", WrongMeshAsset);
			PF_CHECK(Tests, RejectedMeshAsset && (*RejectedMeshAsset)["result"]["isError"] == true);
			auto SceneAfterRejectedMeshAdds = CallTool(64, "scene.inspect", { { "limit", 16 } });
			PF_CHECK(Tests, SceneAfterRejectedMeshAdds && (*SceneAfterRejectedMeshAdds)["result"]["isError"] == false &&
				(*SceneAfterRejectedMeshAdds)["result"]["structuredContent"]["revision"] ==
					CreatedPlacedEntityInfo["revision"]);
			AddMeshArguments["assetId"] = ImportedMeshAssetID;
			auto AddMesh = CallTool(55, "entity.component.add", AddMeshArguments);
			PF_CHECK(Tests, AddMesh && (*AddMesh)["result"]["isError"] == false &&
				(*AddMesh)["result"]["structuredContent"]["revision"] ==
					CreatedPlacedEntityInfo["revision"].get<uint64_t>() + 1);
			if (!AddMesh || (*AddMesh)["result"]["isError"] != false) return;
			const Json AddedMeshInfo = (*AddMesh)["result"]["structuredContent"];
			auto DuplicateMesh = CallTool(56, "entity.component.add", AddMeshArguments);
			auto SceneAfterDuplicateMesh = CallTool(57, "scene.inspect", { { "limit", 16 } });
			PF_CHECK(Tests, DuplicateMesh && (*DuplicateMesh)["result"]["isError"] == true &&
				SceneAfterDuplicateMesh && (*SceneAfterDuplicateMesh)["result"]["structuredContent"]["revision"] == AddedMeshInfo["revision"]);
			auto UndoMesh = CallTool(58, "history.undo", MakeSceneIdentity(AddedMeshInfo["revision"]));
			PF_CHECK(Tests, UndoMesh && (*UndoMesh)["result"]["isError"] == false &&
				(*UndoMesh)["result"]["structuredContent"]["canRedo"] == true);
			if (!UndoMesh || (*UndoMesh)["result"]["isError"] != false) return;
			const Json UndoMeshInfo = (*UndoMesh)["result"]["structuredContent"];
			Json StaleMeshArguments = AddMeshArguments;
			StaleMeshArguments["expectedRevision"] = AddedMeshInfo["revision"];
			auto StaleMesh = CallTool(59, "entity.component.add", StaleMeshArguments);
			auto SceneAfterStaleMesh = CallTool(60, "scene.inspect", { { "limit", 16 } });
			PF_CHECK(Tests, StaleMesh && (*StaleMesh)["result"]["isError"] == true && SceneAfterStaleMesh &&
				(*SceneAfterStaleMesh)["result"]["structuredContent"]["revision"] == UndoMeshInfo["revision"] &&
				(*SceneAfterStaleMesh)["result"]["structuredContent"]["canRedo"] == true);
			auto RedoMesh = CallTool(61, "history.redo", MakeSceneIdentity(UndoMeshInfo["revision"]));
			PF_CHECK(Tests, RedoMesh && (*RedoMesh)["result"]["isError"] == false &&
				(*RedoMesh)["result"]["structuredContent"]["revision"] ==
					UndoMeshInfo["revision"].get<uint64_t>() + 1);
			if (!RedoMesh || (*RedoMesh)["result"]["isError"] != false) return;
			const Json RedoMeshInfo = (*RedoMesh)["result"]["structuredContent"];
			auto MeshProperties = CallTool(62, "entity.properties.inspect", PlacedEntityIdentity);
			bool MeshAssetRoundTrip = false;
			if (MeshProperties && (*MeshProperties)["result"]["isError"] == false)
				for (const Json& Property : (*MeshProperties)["result"]["structuredContent"]["properties"])
					MeshAssetRoundTrip = MeshAssetRoundTrip ||
						(Property.value("componentId", std::string{}) == "meshRenderer" &&
							Property.value("propertyId", std::string{}) == "meshAsset" &&
							Property.value("value", std::string{}) == ImportedMeshAssetID);
			PF_CHECK(Tests, MeshAssetRoundTrip);
			auto SaveMeshScene = CallTool(63, "scene.save", MakeSceneIdentity(RedoMeshInfo["revision"]));
			PF_CHECK(Tests, SaveMeshScene && (*SaveMeshScene)["result"]["isError"] == false &&
				(*SaveMeshScene)["result"]["structuredContent"]["dirty"] == false);
			Json ChangeTranslationArguments = MakeIdentity(RedoMeshInfo["revision"]);
			ChangeTranslationArguments["componentId"] = "transform";
			ChangeTranslationArguments["propertyId"] = "translation";
			const Json EditedTranslation = { 2.25, 0.5, -1.75 };
			ChangeTranslationArguments["value"] = EditedTranslation;
			auto ChangeTranslation = CallTool(8, "entity.property.set", ChangeTranslationArguments);
			PF_CHECK(Tests, ChangeTranslation && (*ChangeTranslation)["result"]["isError"] == false &&
				(*ChangeTranslation)["result"]["structuredContent"]["dirty"] == true &&
				(*ChangeTranslation)["result"]["structuredContent"]["canUndo"] == true);
			if (!ChangeTranslation || (*ChangeTranslation)["result"]["isError"] != false) return;
			const Json ChangedInfo = (*ChangeTranslation)["result"]["structuredContent"];
			Json StaleTranslationArguments = ChangeTranslationArguments;
			StaleTranslationArguments["value"] = { 99.0, 99.0, 99.0 };
			auto StaleTranslation = CallTool(9, "entity.property.set", StaleTranslationArguments);
			PF_CHECK(Tests, StaleTranslation && (*StaleTranslation)["result"]["isError"] == true);
			auto SceneAfterStaleEdit = CallTool(10, "scene.inspect", { { "limit", 16 } });
			PF_CHECK(Tests, SceneAfterStaleEdit && (*SceneAfterStaleEdit)["result"]["structuredContent"]["revision"] ==
				ChangedInfo["revision"] && (*SceneAfterStaleEdit)["result"]["structuredContent"]["dirty"] == true);
			Json UndoArguments = MakeIdentity(ChangedInfo["revision"]);
			auto Undo = CallTool(11, "history.undo", UndoArguments);
			if (!Undo || (*Undo)["result"]["isError"] != false ||
				(*Undo)["result"]["structuredContent"]["changed"] != true ||
				(*Undo)["result"]["structuredContent"]["dirty"] != false ||
				(*Undo)["result"]["structuredContent"]["canRedo"] != true)
				PF_INFO("MCP fresh Starter3D Undo response: {}", Undo ? Undo->dump() : "<no response>");
			PF_CHECK(Tests, Undo && (*Undo)["result"]["isError"] == false &&
				(*Undo)["result"]["structuredContent"]["changed"] == true &&
				(*Undo)["result"]["structuredContent"]["dirty"] == false &&
				(*Undo)["result"]["structuredContent"]["canRedo"] == true);
			if (!Undo || (*Undo)["result"]["isError"] != false) return;
			const Json UndoInfo = (*Undo)["result"]["structuredContent"];
			auto SceneAfterUndo = CallTool(12, "scene.inspect", { { "limit", 16 } });
			bool UndoRestoredOriginal = false;
			if (SceneAfterUndo && (*SceneAfterUndo)["result"]["isError"] == false)
			{
				const Json& UndoEntities = (*SceneAfterUndo)["result"]["structuredContent"]["entities"];
				const auto UndoCube = std::find_if(UndoEntities.begin(), UndoEntities.end(),
					[&](const Json& Entity) { return Entity.value("entityId", std::string{}) == CubeID; });
				UndoRestoredOriginal = UndoCube != UndoEntities.end() &&
					(*UndoCube)["transform"]["translation"] == OriginalTranslation;
			}
			PF_CHECK(Tests, UndoRestoredOriginal);
			auto Redo = CallTool(13, "history.redo", MakeIdentity(UndoInfo["revision"]));
			PF_CHECK(Tests, Redo && (*Redo)["result"]["isError"] == false &&
				(*Redo)["result"]["structuredContent"]["changed"] == true &&
				(*Redo)["result"]["structuredContent"]["dirty"] == true);
			if (!Redo || (*Redo)["result"]["isError"] != false) return;
			const Json RedoInfo = (*Redo)["result"]["structuredContent"];
			auto Save = CallTool(14, "scene.save", MakeIdentity(RedoInfo["revision"]));
			PF_CHECK(Tests, Save && (*Save)["result"]["isError"] == false &&
				(*Save)["result"]["structuredContent"]["saved"] == true &&
				(*Save)["result"]["structuredContent"]["dirty"] == false);
			auto StartPlay = CallTool(70, "play.start");
			PF_CHECK(Tests, StartPlay && (*StartPlay)["result"]["isError"] == false &&
				(*StartPlay)["result"]["structuredContent"]["running"] == true);
			auto PlayInitial = CallTool(71, "play.inspect", { { "entityId", CubeID } });
			if (!PlayInitial || (*PlayInitial)["result"]["isError"] != false ||
				!(*PlayInitial)["result"]["structuredContent"]["entity"]["translation"].is_array() ||
				(*PlayInitial)["result"]["structuredContent"]["entity"]["translation"].size() != 3 ||
				std::abs((*PlayInitial)["result"]["structuredContent"]["entity"]["translation"][0].get<double>() -
					EditedTranslation[0].get<double>()) > 0.001 ||
				std::abs((*PlayInitial)["result"]["structuredContent"]["entity"]["translation"][1].get<double>() -
					EditedTranslation[1].get<double>()) > 0.001 ||
				std::abs((*PlayInitial)["result"]["structuredContent"]["entity"]["translation"][2].get<double>() -
					EditedTranslation[2].get<double>()) > 0.001 ||
				(*PlayInitial)["result"]["structuredContent"]["scriptDiagnostics"] != 0)
				PF_INFO("MCP fresh Starter3D Play initial response: {}", PlayInitial ? PlayInitial->dump() : "<no response>");
			PF_CHECK(Tests, PlayInitial && (*PlayInitial)["result"]["isError"] == false &&
				(*PlayInitial)["result"]["structuredContent"]["running"] == true &&
				std::abs((*PlayInitial)["result"]["structuredContent"]["entity"]["translation"][0].get<double>() -
					EditedTranslation[0].get<double>()) < 0.001 &&
				std::abs((*PlayInitial)["result"]["structuredContent"]["entity"]["translation"][1].get<double>() -
					EditedTranslation[1].get<double>()) < 0.001 &&
				std::abs((*PlayInitial)["result"]["structuredContent"]["entity"]["translation"][2].get<double>() -
					EditedTranslation[2].get<double>()) < 0.001 &&
				(*PlayInitial)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
			auto SendStep = CallTool(72, "play.send_action", {
				{ "actionId", "mcp.step" }, { "bindingId", "space" }, { "frames", 1 } });
			PF_CHECK(Tests, SendStep && (*SendStep)["result"]["isError"] == false &&
				(*SendStep)["result"]["structuredContent"]["queued"] == true);
			auto PlayAfterStep = CallTool(73, "play.inspect", { { "entityId", CubeID } });
			double PlayAfterStepX = 0.0;
			if (PlayAfterStep && (*PlayAfterStep)["result"]["isError"] == false &&
				(*PlayAfterStep)["result"]["structuredContent"]["entity"]["translation"][0].is_number())
				PlayAfterStepX = (*PlayAfterStep)["result"]["structuredContent"]["entity"]["translation"][0].get<double>();
			if (!PlayAfterStep || (*PlayAfterStep)["result"]["isError"] != false ||
				!(*PlayAfterStep)["result"]["structuredContent"]["entity"]["translation"][0].is_number() ||
				std::abs(PlayAfterStepX - EditedTranslation[0].get<double>() - 1.0) >= 0.001 ||
				(*PlayAfterStep)["result"]["structuredContent"]["scriptDiagnostics"] != 0)
				PF_INFO("MCP fresh Starter3D Play action response: {}", PlayAfterStep ? PlayAfterStep->dump() : "<no response>");
			PF_CHECK(Tests, PlayAfterStep && (*PlayAfterStep)["result"]["isError"] == false &&
				(*PlayAfterStep)["result"]["structuredContent"]["entity"]["translation"][0].is_number() &&
				std::abs(PlayAfterStepX - EditedTranslation[0].get<double>() - 1.0) < 0.001 &&
				(*PlayAfterStep)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
			auto StopPlay = CallTool(74, "play.stop");
			PF_CHECK(Tests, StopPlay && (*StopPlay)["result"]["isError"] == false &&
				(*StopPlay)["result"]["structuredContent"]["running"] == false);
			auto PlayAfterStop = CallTool(75, "play.inspect");
			PF_CHECK(Tests, PlayAfterStop && (*PlayAfterStop)["result"]["isError"] == false &&
				(*PlayAfterStop)["result"]["structuredContent"]["running"] == false);
			auto SceneAfterPlay = CallTool(84, "scene.inspect", { { "limit", 16 } });
			bool EditorSceneUnchanged = false;
			if (SceneAfterPlay && (*SceneAfterPlay)["result"]["isError"] == false)
				for (const Json& Entity : (*SceneAfterPlay)["result"]["structuredContent"]["entities"])
					if (Entity.value("entityId", std::string{}) == CubeID)
						EditorSceneUnchanged = Entity["transform"]["translation"] == EditedTranslation;
			PF_CHECK(Tests, EditorSceneUnchanged &&
				(*SceneAfterPlay)["result"]["structuredContent"]["dirty"] == false &&
				(*SceneAfterPlay)["result"]["structuredContent"]["revision"] == RedoInfo["revision"]);
			const std::filesystem::path TemplateDescriptorPath(PF_EDITOR_MCP_PLAYER_TEMPLATE_DESCRIPTOR);
			auto TemplateDescriptor = PulseForge::LoadExportTemplateDescriptor(TemplateDescriptorPath);
			PF_CHECK(Tests, TemplateDescriptor.has_value());
			if (!TemplateDescriptor) return;
			auto CreateBuildProfile = CallTool(76, "build.profile.create");
			PF_CHECK(Tests, CreateBuildProfile && (*CreateBuildProfile)["result"]["isError"] == false &&
				(*CreateBuildProfile)["result"]["structuredContent"]["profile"].is_object());
			if (!CreateBuildProfile || (*CreateBuildProfile)["result"]["isError"] != false) return;
			const char* TargetPlatform = TemplateDescriptor->TargetPlatform == PulseForge::ExportTargetPlatform::Windows ? "windows" :
				TemplateDescriptor->TargetPlatform == PulseForge::ExportTargetPlatform::Linux ? "linux" : "macos";
			const char* Architecture = TemplateDescriptor->TargetArchitecture == PulseForge::ExportTargetArchitecture::X64
				? "x64" : "arm64";
			const std::string Configuration(PulseForge::GetCookedBuildConfigurationName(TemplateDescriptor->Configuration));
			auto ConfigureBuildProfile = CallTool(77, "build.profile.configure", {
				{ "displayName", "MCP fresh Starter3D workflow" }, { "targetPlatform", TargetPlatform },
				{ "architecture", Architecture }, { "configuration", Configuration },
				{ "startupSceneId", NewProjectInfo["startupSceneId"] }, { "dynamicRootIds", Json::array() },
				{ "defaultOutputPath", "Build/Exports/MCP fresh Starter3D workflow" } });
			PF_CHECK(Tests, ConfigureBuildProfile && (*ConfigureBuildProfile)["result"]["isError"] == false);
			if (!ConfigureBuildProfile || (*ConfigureBuildProfile)["result"]["isError"] != false) return;
			auto SaveBuildProfile = CallTool(78, "build.profile.save", {
				{ "projectRelativePath", "MCP fresh Starter3D.pfbuildprofile" } });
			PF_CHECK(Tests, SaveBuildProfile && (*SaveBuildProfile)["result"]["isError"] == false);
			auto SelectTemplate = CallTool(79, "build.template.select", {
				{ "descriptorPath", TemplateDescriptorPath.generic_string() } });
			PF_CHECK(Tests, SelectTemplate && (*SelectTemplate)["result"]["isError"] == false);
			auto ValidateBuild = CallTool(80, "build.validate");
			PF_CHECK(Tests, ValidateBuild && (*ValidateBuild)["result"]["isError"] == false &&
				(*ValidateBuild)["result"]["structuredContent"]["valid"] == true &&
				(*ValidateBuild)["result"]["structuredContent"]["savedContentReady"] == true);
			auto StartExport = CallTool(81, "build.export.start");
			PF_CHECK(Tests, StartExport && (*StartExport)["result"]["isError"] == false);
			if (!StartExport || (*StartExport)["result"]["isError"] != false) return;
			Json ExportState = (*StartExport)["result"]["structuredContent"]["export"];
			const auto ExportDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(75);
			int ExportStatusID = 90;
			while (ExportState.value("running", false) && std::chrono::steady_clock::now() < ExportDeadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(25));
				auto ExportStatus = CallTool(ExportStatusID++, "build.export.status");
				PF_CHECK(Tests, ExportStatus && (*ExportStatus)["result"]["isError"] == false);
				if (!ExportStatus || (*ExportStatus)["result"]["isError"] != false) return;
				ExportState = (*ExportStatus)["result"]["structuredContent"]["export"];
			}
			if (ExportState["running"] != false || ExportState["phase"] != "complete" || !ExportState["error"].is_null() ||
				!ExportState["publishedOutput"].is_string())
				PF_INFO("MCP fresh Starter3D export response: {}", ExportState.dump());
			PF_CHECK(Tests, ExportState["running"] == false && ExportState["phase"] == "complete" &&
				ExportState["error"].is_null() && ExportState["publishedOutput"].is_string());
			if (ExportState["publishedOutput"].is_string())
			{
				const std::filesystem::path PublishedOutput = std::filesystem::u8path(
					ExportState["publishedOutput"].get<std::string>());
				const std::filesystem::path Entrypoint = PublishedOutput /
					std::filesystem::u8path(TemplateDescriptor->Entrypoint);
				std::error_code EntrypointError;
				PF_CHECK(Tests, std::filesystem::is_regular_file(MakeFilesystemLongPathCompatible(Entrypoint), EntrypointError) &&
					!EntrypointError);
			}
			const auto ChildExit = FinishChild();
			PF_CHECK(Tests, ChildExit && *ChildExit == 0);
			return;
		}
		if (Tools)
		{
			const auto CreateTool = std::find_if((*Tools)["result"]["tools"].begin(), (*Tools)["result"]["tools"].end(),
				[](const Json& Tool) { return Tool.value("name", std::string{}) == "scene.create_entity"; });
			PF_CHECK(Tests, CreateTool != (*Tools)["result"]["tools"].end());
			if (CreateTool != (*Tools)["result"]["tools"].end())
			{
				PF_CHECK(Tests, (*CreateTool)["inputSchema"]["type"] == "object");
				const Json Required = (*CreateTool)["inputSchema"]["required"];
				PF_CHECK(Tests, std::find(Required.begin(), Required.end(), "projectId") != Required.end());
				PF_CHECK(Tests, std::find(Required.begin(), Required.end(), "sceneId") != Required.end());
				PF_CHECK(Tests, std::find(Required.begin(), Required.end(), "expectedRevision") != Required.end());
				PF_CHECK(Tests, std::find(Required.begin(), Required.end(), "name") != Required.end());
			}
		}
		auto Project = Exchange({ { "jsonrpc", "2.0" }, { "id", 3 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "project.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, Project && (*Project)["result"]["isError"] == false);
		if (!Project) return;
		const Json ProjectInfo = (*Project)["result"]["structuredContent"];
		auto Imported = Exchange({ { "jsonrpc", "2.0" }, { "id", 14 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "assets.import_file" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sourcePath", ImportSourcePathText },
				{ "destinationPath", "Assets/MCP Imported.bin" } } } }) } });
		const bool ImportSucceeded = Imported && Imported->contains("result") &&
			(*Imported)["result"].contains("isError") && (*Imported)["result"]["isError"] == false;
		PF_CHECK(Tests, ImportSucceeded);
		if (!ImportSucceeded)
		{
			if (Imported) PF_INFO("MCP import regression response: {}", Imported->dump());
			return;
		}
		const Json ImportedAsset = (*Imported)["result"]["structuredContent"];
		PF_CHECK(Tests, ImportedAsset["assetId"].is_string());
		PF_CHECK(Tests, ImportedAsset["projectRelativePath"] == "Assets/MCP Imported.bin");
		auto AssetList = Exchange({ { "jsonrpc", "2.0" }, { "id", 15 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "assets.list" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, AssetList && (*AssetList)["result"]["isError"] == false);
		bool ImportedAssetListed = false;
		if (AssetList)
			for (const Json& Asset : (*AssetList)["result"]["structuredContent"]["assets"])
				ImportedAssetListed = ImportedAssetListed || Asset.value("assetId", std::string{}) ==
					ImportedAsset.value("assetId", std::string{});
		PF_CHECK(Tests, ImportedAssetListed);
		auto TraversalImport = Exchange({ { "jsonrpc", "2.0" }, { "id", 16 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "assets.import_file" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sourcePath", ImportSourcePathText },
				{ "destinationPath", "Assets/../MCP Escape.bin" } } } }) } });
		PF_CHECK(Tests, TraversalImport && (*TraversalImport)["result"]["isError"] == true);
		auto DuplicateImport = Exchange({ { "jsonrpc", "2.0" }, { "id", 17 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "assets.import_file" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sourcePath", ImportSourcePathText },
				{ "destinationPath", "Assets/MCP Imported.bin" } } } }) } });
		PF_CHECK(Tests, DuplicateImport && (*DuplicateImport)["result"]["isError"] == true);
		auto AssetsAfterRejectedImports = Exchange({ { "jsonrpc", "2.0" }, { "id", 18 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "assets.list" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, AssetsAfterRejectedImports && (*AssetsAfterRejectedImports)["result"]["structuredContent"]["total"] ==
			(*AssetList)["result"]["structuredContent"]["total"]);
		auto Scene = Exchange({ { "jsonrpc", "2.0" }, { "id", 4 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, Scene && (*Scene)["result"]["structuredContent"]["dirty"] == false);
		PF_CHECK(Tests, Scene && (*Scene)["result"]["structuredContent"]["revision"].is_number_unsigned());
		if (!Scene) return;
		const Json SceneInfo = (*Scene)["result"]["structuredContent"];
		auto Created = Exchange({ { "jsonrpc", "2.0" }, { "id", 5 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.create_entity" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sceneId", SceneInfo["sceneId"] },
				{ "expectedRevision", SceneInfo["revision"] }, { "name", "MCP runtime actor" } } } }) } });
		PF_CHECK(Tests, Created && (*Created)["result"]["isError"] == false);
		if (Created) PF_CHECK(Tests, (*Created)["result"]["structuredContent"]["created"] == true);
		if (!Created || (*Created)["result"]["isError"] != false) return;
		const Json CreatedState = (*Created)["result"]["structuredContent"];
		const std::string CreatedEntityID = CreatedState["entityId"].get<std::string>();
		const Json StaleRequest = { { "jsonrpc", "2.0" }, { "id", 6 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.create_entity" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sceneId", SceneInfo["sceneId"] },
				{ "expectedRevision", SceneInfo["revision"] }, { "name", "stale must not mutate" } } } }) } };
		auto Stale = Exchange(StaleRequest);
		PF_CHECK(Tests, Stale && (*Stale)["result"]["isError"] == true);
		PF_CHECK(Tests, Stale && (*Stale)["result"]["structuredContent"]["error"].get<std::string>().find("stale") != std::string::npos);
		auto SceneAfterStale = Exchange({ { "jsonrpc", "2.0" }, { "id", 21 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, SceneAfterStale && (*SceneAfterStale)["result"]["isError"] == false);
		PF_CHECK(Tests, SceneAfterStale &&
			(*SceneAfterStale)["result"]["structuredContent"]["revision"] ==
				(*Created)["result"]["structuredContent"]["revision"]);
		PF_CHECK(Tests, SceneAfterStale &&
			(*SceneAfterStale)["result"]["structuredContent"]["entityCount"] == SceneInfo["entityCount"].get<size_t>() + 1);
		PF_CHECK(Tests, SceneAfterStale && (*SceneAfterStale)["result"]["structuredContent"]["canUndo"] == true &&
			(*SceneAfterStale)["result"]["structuredContent"]["canRedo"] == false);
		auto SetActorTransform = Exchange({ { "jsonrpc", "2.0" }, { "id", 25 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "entity.set_transform" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sceneId", SceneInfo["sceneId"] },
				{ "expectedRevision", CreatedState["revision"] }, { "entityId", CreatedEntityID },
				{ "translation", { 2.0, 0.0, 1.0 } }, { "rotation", { 1.0, 0.0, 0.0, 0.0 } },
				{ "scale", { 1.0, 1.0, 1.0 } } } } }) } });
		PF_CHECK(Tests, SetActorTransform && (*SetActorTransform)["result"]["isError"] == false &&
			(*SetActorTransform)["result"]["structuredContent"]["changed"] == true);
		if (!SetActorTransform || (*SetActorTransform)["result"]["isError"] != false) return;
		const Json TransformedState = (*SetActorTransform)["result"]["structuredContent"];
		auto SaveScene = Exchange({ { "jsonrpc", "2.0" }, { "id", 26 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.save" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sceneId", SceneInfo["sceneId"] },
					{ "expectedRevision", TransformedState["revision"] } } } } ) } });
		PF_CHECK(Tests, SaveScene && (*SaveScene)["result"]["isError"] == false &&
			(*SaveScene)["result"]["structuredContent"]["dirty"] == false);
		auto SceneAfterSave = Exchange({ { "jsonrpc", "2.0" }, { "id", 33 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, SceneAfterSave && (*SceneAfterSave)["result"]["isError"] == false &&
			(*SceneAfterSave)["result"]["structuredContent"]["dirty"] == false);
		if (SceneAfterSave)
		{
			const Json& Entities = (*SceneAfterSave)["result"]["structuredContent"]["entities"];
			const auto SavedActor = std::find_if(Entities.begin(), Entities.end(), [&](const Json& Entity)
				{ return Entity.value("entityId", std::string{}) == CreatedEntityID; });
			PF_CHECK(Tests, SavedActor != Entities.end());
			if (SavedActor != Entities.end())
				PF_CHECK(Tests, (*SavedActor)["name"] == "MCP runtime actor" &&
					(*SavedActor)["transform"]["translation"] == Json::array({ 2.0, 0.0, 1.0 }));
		}
		auto Assets = Exchange({ { "jsonrpc", "2.0" }, { "id", 7 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "assets.list" }, { "arguments", { { "limit", 256 } } } }) } });
		PF_CHECK(Tests, Assets && (*Assets)["result"]["isError"] == false);
		if (!Assets) return;
		const auto UIRecord = std::find_if((*Assets)["result"]["structuredContent"]["assets"].begin(),
			(*Assets)["result"]["structuredContent"]["assets"].end(),
			[](const Json& Asset) { return Asset.value("extension", std::string{}) == ".pfui"; });
		PF_CHECK(Tests, UIRecord != (*Assets)["result"]["structuredContent"]["assets"].end());
		if (UIRecord == (*Assets)["result"]["structuredContent"]["assets"].end()) return;
		const std::string UIAssetID = (*UIRecord)["assetId"].get<std::string>();
		auto PlayBeforeStart = Exchange({ { "jsonrpc", "2.0" }, { "id", 14 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, PlayBeforeStart && (*PlayBeforeStart)["result"]["isError"] == false &&
			(*PlayBeforeStart)["result"]["structuredContent"]["running"] == false);
		auto StartPlay = Exchange({ { "jsonrpc", "2.0" }, { "id", 15 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.start" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, StartPlay && (*StartPlay)["result"]["isError"] == false &&
			(*StartPlay)["result"]["structuredContent"]["running"] == true);
		auto ActionCatalog = Exchange({ { "jsonrpc", "2.0" }, { "id", 25 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.actions.list" }, { "arguments", { { "offset", 0 }, { "limit", 128 } } } }) } });
		PF_CHECK(Tests, ActionCatalog && (*ActionCatalog)["result"]["isError"] == false &&
			(*ActionCatalog)["result"]["structuredContent"]["total"].get<size_t>() >= 2);
		const auto FindDiscoveredBinding = [](const Json& Catalog, std::string_view ActionID, std::string_view BindingID)
		{
			if (!Catalog.contains("result") || !Catalog["result"].contains("structuredContent") ||
				!Catalog["result"]["structuredContent"].contains("bindings")) return Json();
			for (const Json& Binding : Catalog["result"]["structuredContent"]["bindings"])
				if (Binding.value("actionId", std::string{}) == ActionID &&
					Binding.value("bindingId", std::string{}) == BindingID && Binding.value("pulseable", false))
					return Binding;
			return Json();
		};
		const Json DiscoveredStep = FindDiscoveredBinding(*ActionCatalog, "mcp.step", "space");
		const Json DiscoveredMove = FindDiscoveredBinding(*ActionCatalog, "mcp.move", "right");
		PF_CHECK(Tests, !DiscoveredStep.is_null() && DiscoveredStep["primaryControl"] == "Key.Space");
		PF_CHECK(Tests, !DiscoveredMove.is_null() && DiscoveredMove["primaryControl"] == "Key.D");
		auto InspectActor = [&](int ID)
		{
			return Exchange({ { "jsonrpc", "2.0" }, { "id", ID }, { "method", "tools/call" },
				{ "params", PlainParams({ { "name", "play.inspect" },
					{ "arguments", { { "entityId", CreatedEntityID } } } }) } });
		};
		auto PlayInitial = Exchange({ { "jsonrpc", "2.0" }, { "id", 16 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", { { "entityId", CreatedEntityID } } } }) } });
		PF_CHECK(Tests, PlayInitial && (*PlayInitial)["result"]["structuredContent"]["entityCount"] >= 1 &&
			(*PlayInitial)["result"]["structuredContent"]["entity"]["entityId"] == CreatedEntityID &&
			(*PlayInitial)["result"]["structuredContent"]["entity"]["name"] == "MCP runtime actor" &&
			(*PlayInitial)["result"]["structuredContent"]["entity"]["translation"] == Json::array({ 2.0, 0.0, 1.0 }) &&
			(*PlayInitial)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
		auto PlayAction = Exchange({ { "jsonrpc", "2.0" }, { "id", 17 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.send_action" }, { "arguments", {
				{ "actionId", DiscoveredStep.value("actionId", std::string{}) },
				{ "bindingId", DiscoveredStep.value("bindingId", std::string{}) }, { "frames", 1 } } } }) } });
		PF_CHECK(Tests, PlayAction && (*PlayAction)["result"]["isError"] == false &&
			(*PlayAction)["result"]["structuredContent"]["queued"] == true);
		auto PlayAfterAction = InspectActor(18);
		PF_CHECK(Tests, PlayAfterAction && (*PlayAfterAction)["result"]["structuredContent"]["running"] == true &&
			(*PlayAfterAction)["result"]["structuredContent"]["entity"]["entityId"].get<std::string>() ==
				CreatedEntityID &&
			(*PlayAfterAction)["result"]["structuredContent"]["entity"]["translation"][0] == 3.0 &&
			(*PlayAfterAction)["result"]["structuredContent"]["entity"]["translation"][2] == 1.0 &&
			(*PlayAfterAction)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
		auto MissingRuntimeEntity = Exchange({ { "jsonrpc", "2.0" }, { "id", 24 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" },
				{ "arguments", { { "entityId", "a7100000-0000-4000-8000-000000000098" } } } }) } });
		PF_CHECK(Tests, MissingRuntimeEntity && (*MissingRuntimeEntity)["result"]["isError"] == true);
		auto MoveAction = Exchange({ { "jsonrpc", "2.0" }, { "id", 22 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.send_action" }, { "arguments", {
				{ "actionId", DiscoveredMove.value("actionId", std::string{}) },
				{ "bindingId", DiscoveredMove.value("bindingId", std::string{}) }, { "frames", 3 } } } }) } });
		PF_CHECK(Tests, MoveAction && (*MoveAction)["result"]["isError"] == false &&
			(*MoveAction)["result"]["structuredContent"]["queued"] == true);
		auto PlayAfterMove = InspectActor(23);
		PF_CHECK(Tests, PlayAfterMove && (*PlayAfterMove)["result"]["structuredContent"]["running"] == true &&
			(*PlayAfterMove)["result"]["structuredContent"]["entity"]["translation"][0] == 6.0 &&
			(*PlayAfterMove)["result"]["structuredContent"]["entity"]["translation"][2] == 1.0 &&
			(*PlayAfterMove)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
		auto StopPlay = Exchange({ { "jsonrpc", "2.0" }, { "id", 19 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.stop" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, StopPlay && (*StopPlay)["result"]["isError"] == false &&
			(*StopPlay)["result"]["structuredContent"]["running"] == false);
		auto PlayAfterStop = Exchange({ { "jsonrpc", "2.0" }, { "id", 20 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, PlayAfterStop && (*PlayAfterStop)["result"]["structuredContent"]["running"] == false);
		if (SignalRelayProject)
		{
			auto RelayStart = Exchange({ { "jsonrpc", "2.0" }, { "id", 34 }, { "method", "tools/call" },
				{ "params", PlainParams({ { "name", "play.start" }, { "arguments", Json::object() } }) } });
			PF_CHECK(Tests, RelayStart && (*RelayStart)["result"]["isError"] == false &&
				(*RelayStart)["result"]["structuredContent"]["running"] == true);
			if (!RelayStart || (*RelayStart)["result"]["isError"] != false) return;
			auto InspectRelay = [&](int ID)
			{
				return Exchange({ { "jsonrpc", "2.0" }, { "id", ID }, { "method", "tools/call" },
					{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
			};
			auto RelayState = InspectRelay(35);
			const auto HudContains = [](const std::optional<Json>& State, std::string_view Text)
			{
				if (!State || !State->contains("result") || !(*State)["result"].contains("structuredContent")) return false;
				const Json& Content = (*State)["result"]["structuredContent"];
				return Content.contains("runtimeUiText") && Content["runtimeUiText"].is_string() &&
					Content["runtimeUiText"].get<std::string>().find(Text) != std::string::npos;
			};
			PF_CHECK(Tests, HudContains(RelayState, "POWER MODULES  0 / 2    SCORE 000"));
			const auto SendRelayAction = [&](int ID, std::string_view ActionID,
				std::string_view BindingID, uint32_t Frames)
			{
				return Exchange({ { "jsonrpc", "2.0" }, { "id", ID }, { "method", "tools/call" },
					{ "params", PlainParams({ { "name", "play.send_action" }, { "arguments", {
						{ "actionId", ActionID }, { "bindingId", BindingID }, { "frames", Frames } } } }) } });
			};
			auto FirstObjective = SendRelayAction(36, "relay.interact", "relay.interact.space", 1);
			PF_CHECK(Tests, FirstObjective && (*FirstObjective)["result"]["isError"] == false);
			RelayState = InspectRelay(37);
			PF_CHECK(Tests, HudContains(RelayState, "POWER MODULES  1 / 2    SCORE 050"));
			auto MoveRight = SendRelayAction(38, "relay.move", "relay.move.d", 75);
			PF_CHECK(Tests, MoveRight && (*MoveRight)["result"]["isError"] == false);
			auto RelayPlayer = Exchange({ { "jsonrpc", "2.0" }, { "id", 39 }, { "method", "tools/call" },
				{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", {
					{ "entityId", "a7110000-0000-4000-8000-000000000013" } } } }) } });
			if (RelayPlayer) PF_INFO("MCP Signal Relay player after move: {}", RelayPlayer->dump());
			PF_CHECK(Tests, RelayPlayer && (*RelayPlayer)["result"]["isError"] == false &&
				(*RelayPlayer)["result"]["structuredContent"]["entity"]["translation"].is_array() &&
				(*RelayPlayer)["result"]["structuredContent"]["entity"]["translation"].size() == 3 &&
				(*RelayPlayer)["result"]["structuredContent"]["entity"]["translation"][0].is_number() &&
				std::abs((*RelayPlayer)["result"]["structuredContent"]["entity"]["translation"][0].get<double>() - 2.0) < 0.01);
			auto SecondObjective = SendRelayAction(40, "relay.interact", "relay.interact.space", 1);
			PF_CHECK(Tests, SecondObjective && (*SecondObjective)["result"]["isError"] == false);
			RelayState = InspectRelay(41);
			PF_CHECK(Tests, HudContains(RelayState, "POWER MODULES  2 / 2    SCORE 100"));
			auto MoveToRelay = SendRelayAction(42, "relay.move", "relay.move.w", 30);
			PF_CHECK(Tests, MoveToRelay && (*MoveToRelay)["result"]["isError"] == false);
			auto CompleteRound = SendRelayAction(43, "relay.interact", "relay.interact.space", 1);
			PF_CHECK(Tests, CompleteRound && (*CompleteRound)["result"]["isError"] == false);
			RelayState = InspectRelay(44);
			PF_CHECK(Tests, HudContains(RelayState, "SIGNAL RESTORED  -  FINAL SCORE 200  -  PRESS R"));
			auto RetryRound = SendRelayAction(45, "relay.retry", "relay.retry.r", 1);
			PF_CHECK(Tests, RetryRound && (*RetryRound)["result"]["isError"] == false);
			RelayState = InspectRelay(46);
			PF_CHECK(Tests, HudContains(RelayState, "POWER MODULES  0 / 2    SCORE 000"));
			auto StopRelay = Exchange({ { "jsonrpc", "2.0" }, { "id", 47 }, { "method", "tools/call" },
				{ "params", PlainParams({ { "name", "play.stop" }, { "arguments", Json::object() } }) } });
			PF_CHECK(Tests, StopRelay && (*StopRelay)["result"]["isError"] == false &&
				(*StopRelay)["result"]["structuredContent"]["running"] == false);
		}
		auto OpenUI = Exchange({ { "jsonrpc", "2.0" }, { "id", 8 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "ui.open" }, { "arguments", { { "assetId", UIAssetID } } } }) } });
		PF_CHECK(Tests, OpenUI && (*OpenUI)["result"]["isError"] == false);
		if (!OpenUI) return;
		const Json UIInitial = (*OpenUI)["result"]["structuredContent"];
		PF_CHECK(Tests, UIInitial["dirty"] == false && UIInitial["canUndo"] == false && UIInitial["elementCount"] == 1);
		const std::string UIElementID = UIInitial["elements"][0]["elementId"].get<std::string>();
		auto UIEdit = Exchange({ { "jsonrpc", "2.0" }, { "id", 9 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "ui.set_text" }, { "arguments", {
				{ "assetId", UIAssetID }, { "elementId", UIElementID },
				{ "expectedRevision", UIInitial["revision"] }, { "text", "Edited through MCP stdio" } } } }) } });
		PF_CHECK(Tests, UIEdit && (*UIEdit)["result"]["isError"] == false);
		if (!UIEdit) return;
		const Json UIEdited = (*UIEdit)["result"]["structuredContent"];
		PF_CHECK(Tests, UIEdited["dirty"] == true && UIEdited["canUndo"] == true &&
			UIEdited["elements"][0]["text"] == "Edited through MCP stdio");
		auto UIStale = Exchange({ { "jsonrpc", "2.0" }, { "id", 10 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "ui.set_text" }, { "arguments", {
				{ "assetId", UIAssetID }, { "elementId", UIElementID },
				{ "expectedRevision", UIInitial["revision"] }, { "text", "stale UI edit" } } } }) } });
		PF_CHECK(Tests, UIStale && (*UIStale)["result"]["isError"] == true);
		auto UIUndo = Exchange({ { "jsonrpc", "2.0" }, { "id", 11 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "ui.undo" }, { "arguments", {
				{ "assetId", UIAssetID }, { "expectedRevision", UIEdited["revision"] } } } }) } });
		PF_CHECK(Tests, UIUndo && (*UIUndo)["result"]["isError"] == false);
		if (!UIUndo) return;
		const Json UIUndone = (*UIUndo)["result"]["structuredContent"];
		PF_CHECK(Tests, UIUndone["changed"] == true && UIUndone["canRedo"] == true &&
			UIUndone["elements"][0]["text"] == "Before MCP edit");
		auto UIRedo = Exchange({ { "jsonrpc", "2.0" }, { "id", 12 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "ui.redo" }, { "arguments", {
				{ "assetId", UIAssetID }, { "expectedRevision", UIUndone["revision"] } } } }) } });
		PF_CHECK(Tests, UIRedo && (*UIRedo)["result"]["isError"] == false);
		if (!UIRedo) return;
		const Json UIRedone = (*UIRedo)["result"]["structuredContent"];
		PF_CHECK(Tests, UIRedone["changed"] == true && UIRedone["elements"][0]["text"] == "Edited through MCP stdio");
		auto UISave = Exchange({ { "jsonrpc", "2.0" }, { "id", 13 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "ui.save" }, { "arguments", {
				{ "assetId", UIAssetID }, { "expectedRevision", UIRedone["revision"] } } } }) } });
		PF_CHECK(Tests, UISave && (*UISave)["result"]["isError"] == false);
		PF_CHECK(Tests, UISave && (*UISave)["result"]["structuredContent"]["dirty"] == false);
		const auto ChildExecutable = PulseForge::Platform::GetExecutablePath();
		PF_CHECK(Tests, ChildExecutable.has_value());
		if (!ChildExecutable) return;
#if defined(PF_EDITOR_MCP_PLAYER_TEMPLATE_DESCRIPTOR)
		const std::filesystem::path TemplateDescriptorPath(PF_EDITOR_MCP_PLAYER_TEMPLATE_DESCRIPTOR);
#else
		const auto TemplateDescriptorPath = ChildExecutable->parent_path() / "PulseForgePlayerTemplate.json";
#endif
		auto TemplateDescriptor = PulseForge::LoadExportTemplateDescriptor(TemplateDescriptorPath);
		PF_CHECK(Tests, TemplateDescriptor.has_value());
		if (!TemplateDescriptor)
		{
			PF_INFO("MCP workflow export requires the configured Player template beside the test executable: {}",
				TemplateDescriptorPath.generic_string());
			return;
		}
		auto CreateBuildProfile = Exchange({ { "jsonrpc", "2.0" }, { "id", 27 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "build.profile.create" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, CreateBuildProfile && (*CreateBuildProfile)["result"]["isError"] == false &&
			(*CreateBuildProfile)["result"]["structuredContent"]["profile"].is_object());
		if (!CreateBuildProfile || (*CreateBuildProfile)["result"]["isError"] != false) return;
		const char* TargetPlatform = TemplateDescriptor->TargetPlatform == PulseForge::ExportTargetPlatform::Windows ? "windows" :
			TemplateDescriptor->TargetPlatform == PulseForge::ExportTargetPlatform::Linux ? "linux" : "macos";
		const char* Architecture = TemplateDescriptor->TargetArchitecture == PulseForge::ExportTargetArchitecture::X64 ? "x64" : "arm64";
		const std::string Configuration(PulseForge::GetCookedBuildConfigurationName(TemplateDescriptor->Configuration));
		auto ConfigureBuildProfile = Exchange({ { "jsonrpc", "2.0" }, { "id", 28 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "build.profile.configure" }, { "arguments", {
				{ "displayName", "MCP stdio workflow" }, { "targetPlatform", TargetPlatform },
				{ "architecture", Architecture }, { "configuration", Configuration },
				{ "startupSceneId", ProjectInfo["startupSceneId"] },
				{ "dynamicRootIds", SignalRelayProject
					? Json::array({ "a7100000-0000-4000-8000-000000000021" }) : Json::array() },
				{ "defaultOutputPath", "Build/Exports/MCP stdio workflow" } } } }) } });
		PF_CHECK(Tests, ConfigureBuildProfile && (*ConfigureBuildProfile)["result"]["isError"] == false);
		if (!ConfigureBuildProfile || (*ConfigureBuildProfile)["result"]["isError"] != false) return;
		const Json SaveProfileArguments = { { "projectRelativePath", "MCP workflow.pfbuildprofile" } };
		const Json SaveProfileParams = { { "name", "build.profile.save" }, { "arguments", SaveProfileArguments } };
		auto SaveBuildProfile = Exchange({ { "jsonrpc", "2.0" }, { "id", 29 }, { "method", "tools/call" },
			{ "params", PlainParams(SaveProfileParams) } });
		PF_CHECK(Tests, SaveBuildProfile && (*SaveBuildProfile)["result"]["isError"] == false);
		if (!SaveBuildProfile || (*SaveBuildProfile)["result"]["isError"] != false) return;
		const Json SavedProfile = (*SaveBuildProfile)["result"]["structuredContent"];
		if (!SavedProfile["profile"].is_object() ||
			SavedProfile["profilePath"].get<std::string>().find("MCP workflow.pfbuildprofile") == std::string::npos)
			PF_INFO("MCP saved-profile response: {}", SavedProfile.dump());
		PF_CHECK(Tests, SavedProfile["profile"].is_object() &&
			SavedProfile["profilePath"].get<std::string>().find("MCP workflow.pfbuildprofile") != std::string::npos);
		PF_CHECK(Tests, std::filesystem::is_regular_file(std::filesystem::u8path(
			SavedProfile["profilePath"].get<std::string>())));
		auto SelectTemplate = Exchange({ { "jsonrpc", "2.0" }, { "id", 30 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "build.template.select" }, { "arguments", {
				{ "descriptorPath", TemplateDescriptorPath.generic_string() } } } }) } });
		PF_CHECK(Tests, SelectTemplate && (*SelectTemplate)["result"]["isError"] == false);
		auto ValidateBuild = Exchange({ { "jsonrpc", "2.0" }, { "id", 31 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "build.validate" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, ValidateBuild && (*ValidateBuild)["result"]["isError"] == false &&
			(*ValidateBuild)["result"]["structuredContent"]["valid"] == true &&
			(*ValidateBuild)["result"]["structuredContent"]["savedContentReady"] == true);
		auto StartExport = Exchange({ { "jsonrpc", "2.0" }, { "id", 32 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "build.export.start" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, StartExport && (*StartExport)["result"]["isError"] == false);
		if (!StartExport || (*StartExport)["result"]["isError"] != false) return;
		Json ExportState = (*StartExport)["result"]["structuredContent"]["export"];
		const auto ExportDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(75);
		int ExportStatusID = 33;
		while (ExportState.value("running", false) && std::chrono::steady_clock::now() < ExportDeadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(25));
			auto ExportStatus = Exchange({ { "jsonrpc", "2.0" }, { "id", ExportStatusID++ }, { "method", "tools/call" },
				{ "params", PlainParams({ { "name", "build.export.status" }, { "arguments", Json::object() } }) } });
			PF_CHECK(Tests, ExportStatus && (*ExportStatus)["result"]["isError"] == false);
			if (!ExportStatus || (*ExportStatus)["result"]["isError"] != false) return;
			ExportState = (*ExportStatus)["result"]["structuredContent"]["export"];
		}
		PF_CHECK(Tests, ExportState["running"] == false);
		if (ExportState["phase"] != "complete" || !ExportState["error"].is_null())
			PF_INFO("MCP export status response: {}", ExportState.dump());
		PF_CHECK(Tests, ExportState["phase"] == "complete" && ExportState["error"].is_null());
		PF_CHECK(Tests, ExportState["publishedOutput"].is_string());
		if (ExportState["publishedOutput"].is_string())
		{
			const std::filesystem::path PublishedOutput = std::filesystem::u8path(
				ExportState["publishedOutput"].get<std::string>());
			const std::filesystem::path Entrypoint = PublishedOutput / std::filesystem::u8path(TemplateDescriptor->Entrypoint);
			const std::filesystem::path EntrypointForIo = MakeFilesystemLongPathCompatible(Entrypoint);
			std::error_code EntrypointStatusError;
			const bool EntrypointIsRegularFile = std::filesystem::is_regular_file(EntrypointForIo, EntrypointStatusError);
			std::error_code EntrypointSizeError;
			const uintmax_t EntrypointSize = EntrypointIsRegularFile && !EntrypointStatusError
				? std::filesystem::file_size(EntrypointForIo, EntrypointSizeError) : 0;
			const bool EntrypointIsUsable = EntrypointIsRegularFile && !EntrypointStatusError &&
				EntrypointSize > 0 && !EntrypointSizeError;
			if (!EntrypointIsUsable)
				PF_INFO("MCP export entrypoint check failed: output={}, entrypoint={}, regular={}, size={}, statusError={}, sizeError={}",
					PublishedOutput.generic_string(), Entrypoint.generic_string(), EntrypointIsRegularFile, EntrypointSize,
					EntrypointStatusError.message(), EntrypointSizeError.message());
			PF_CHECK(Tests, EntrypointIsUsable);
		}
	}
}

void RunEditorMcpSceneToolsTests(TestRunner& Tests)
{
	TestMcpClientUsesAuthoritativeSceneHistory(Tests);
	TestMcpWorkflowDelegatesToEditorOwners(Tests);
	TestMcpStdioClientUsesRegisteredTransport(Tests, false);
	TestMcpStdioClientUsesRegisteredTransport(Tests, true);
	TestMcpStdioClientUsesRegisteredTransport(Tests, false, true);
}

int RunEditorMcpStdioTestChild(const char* ImportSourcePath, bool SignalRelayProject, bool FreshStarterProject)
{
	return ImportSourcePath ? RunMcpStdioTestChild(ImportSourcePath, SignalRelayProject, FreshStarterProject) : 30;
}
