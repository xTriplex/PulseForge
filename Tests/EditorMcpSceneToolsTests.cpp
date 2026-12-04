#include "TestEditorSupport.h"

#include "Assets/AssetMetadata.h"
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
#include "Runtime/SceneRuntime.h"
#include "Scene/Components/ScriptComponent.h"
#include "UI/RuntimeUI.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <array>
#include <chrono>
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

		EditorSceneEditController History;
		EditorSceneWorkspaceState Workspace;
		History.Reset(SceneValue.get());
		History.MarkSaved(SceneValue.get());
		const EditorSceneEditController::RestoreCallback Restore = [&](std::string_view State)
			{ return History.Restore(State, *SceneValue, Workspace); };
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
		const Json ToolList = Exchange({ { "jsonrpc", "2.0" }, { "id", 2 }, { "method", "tools/list" },
			{ "params", { { "_meta", RequestMetadata } } } });
		PF_CHECK(Tests, ToolList["result"]["tools"].size() == Tools.size());

		const auto Call = [&](int ID, std::string_view Name, Json Arguments)
		{
			return Exchange({ { "jsonrpc", "2.0" }, { "id", ID }, { "method", "tools/call" },
				{ "params", { { "_meta", RequestMetadata }, { "name", Name }, { "arguments", std::move(Arguments) } } } });
		};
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

		Context.RuntimeActive = true;
		Json RuntimeBlockedArguments = MakeIdentity();
		RuntimeBlockedArguments["name"] = "Must not edit during Play";
		const Json RuntimeBlocked = Call(12, "scene.create_entity", RuntimeBlockedArguments);
		PF_CHECK(Tests, RuntimeBlocked["result"]["isError"] == true);
		PF_CHECK(Tests, SceneValue->GetEntityCount() == 1);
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
		Context.BuildProfileContext.SavedProjectFile = Root / "Project.pfproj";
		Context.BuildProfileContext.ProjectStartupScene = *SceneID;
		Context.BuildProfileContext.CurrentSceneAsset = *SceneID;
		bool RuntimeActive = false;
		std::string SentAction;
		Context.StartPlay = [&]() -> std::expected<void, std::string>
		{
			RuntimeActive = true;
			return {};
		};
		Context.StopPlay = [&] { RuntimeActive = false; };
		Context.InspectPlay = [&]() -> std::expected<std::string, std::string>
			{ return std::string(R"({"running":true,"score":0})"); };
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
		auto Started = Call("play.start");
		PF_CHECK(Tests, Started && (*Started)["running"] == true && RuntimeActive);
		Context.RuntimeActive = true;
		auto Action = Call("play.send_action", { { "actionId", "Interact" }, { "bindingId", "primary" }, { "frames", 3 } });
		PF_CHECK(Tests, Action && (*Action)["queued"] == true);
		PF_CHECK(Tests, SentAction == "Interact:primary:3");
		PF_CHECK(Tests, !Call("play.send_action", { { "actionId", "Interact" }, { "bindingId", "primary" }, { "frames", 601 } }));
		auto Inspected = Call("play.inspect");
		PF_CHECK(Tests, Inspected && (*Inspected)["score"] == 0);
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

	[[nodiscard]] std::optional<McpChildProject> MakeMcpChildProject()
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		auto Identifier = UUID::Generate();
		if (!Identifier) return std::nullopt;
		std::error_code Error;
		const auto TempRoot = std::filesystem::temp_directory_path(Error);
		if (Error) return std::nullopt;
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

	[[nodiscard]] int RunMcpStdioTestChild()
	{
		using namespace PulseForge;
		using namespace PulseForgeEditor;
		PulseForge::Log::Init(true);
		auto Fixture = MakeMcpChildProject();
		if (!Fixture) return 20;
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
		if (!GameplayInput.SetActionMap(std::move(PlayActionMap))) return 29;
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
		std::unique_ptr<AudioSession> PlayAudioSession;
		std::unique_ptr<Scene> PlayScene;
		std::unique_ptr<SceneRuntime> PlayRuntime;
		EditorBuildProfileController BuildProfiles;
		EditorMcpWorkflowToolContext WorkflowContext;
		WorkflowContext.BuildProfiles = &BuildProfiles;
		WorkflowContext.BuildProfileContext.SavedProjectFile = Fixture->ProjectValue.GetFilePath();
		WorkflowContext.BuildProfileContext.ProjectStartupScene = Fixture->SceneAsset;
		WorkflowContext.BuildProfileContext.CurrentSceneAsset = Fixture->SceneAsset;
		WorkflowContext.HandleUI = [&](std::string_view Name, std::string_view Arguments)
			{ return EditorMcpRuntimeUITools::Handle(UIContext, Name, Arguments); };
		WorkflowContext.StartPlay = [&]() -> std::expected<void, std::string>
		{
			if (PlayRuntime) return std::unexpected("Play is already running in the MCP fixture.");
			AudioSessionDesc AudioDescription;
			AudioDescription.Engine.OutputBackend = AudioOutputBackend::Null;
			AudioDescription.UserDataDirectory = Fixture->Root / "user-data";
			auto Audio = AudioSession::CreateForProject(Fixture->ProjectValue, std::move(AudioDescription));
			if (!Audio) return std::unexpected(Audio.error().Message);
			auto CandidateScene = std::make_unique<Scene>();
			auto Actor = CandidateScene->CreateEntity("MCP Play Actor");
			if (!Actor) return std::unexpected(Actor.error().Message);
			if (auto Attached = Actor->SetScript(ScriptComponent{ PlayScriptMetadata->ID }); !Attached)
				return std::unexpected(Attached.error().Message);
			SceneRuntimeServices RuntimeServices{ .GameplayInput = &GameplayInput, .AudioSessionState = Audio->get() };
			auto CandidateRuntime = std::make_unique<SceneRuntime>(Fixture->ProjectValue, SceneRuntimeDesc{}, RuntimeServices);
			if (auto Started = CandidateRuntime->Start(*CandidateScene); !Started)
				return std::unexpected(Started.error().Message);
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
		WorkflowContext.InspectPlay = [&]() -> std::expected<std::string, std::string>
		{
			Json Result = { { "running", PlayRuntime != nullptr } };
			if (PlayScene)
			{
				const auto Entities = PlayScene->GetEntities();
				Result["entityCount"] = Entities.size();
				if (!Entities.empty())
				{
					auto Tag = Entities.front().GetTag();
					auto Transform = Entities.front().GetTransform();
					if (!Tag || !Transform) return std::unexpected("MCP Play fixture entity state is unavailable.");
					Result["entityName"] = Tag->Name;
					Result["translation"] = { Transform->Translation.x, Transform->Translation.y, Transform->Translation.z };
				}
				Result["scriptDiagnostics"] = PlayRuntime->GetScriptDiagnostics().size();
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
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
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

	void TestMcpStdioClientUsesRegisteredTransport(TestRunner& Tests)
	{
		const auto Executable = PulseForge::Platform::GetExecutablePath();
		PF_CHECK(Tests, Executable.has_value());
		if (!Executable) return;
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
		std::wstring Command = L"\"" + Executable->native() + L"\" --mcp-test-stdio-child";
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
			execl(Executable->c_str(), Executable->c_str(), "--mcp-test-stdio-child", static_cast<char*>(nullptr));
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
		PF_CHECK(Tests, Tools && std::any_of((*Tools)["result"]["tools"].begin(), (*Tools)["result"]["tools"].end(),
			[](const Json& Tool) { return Tool.value("name", std::string{}) == "ui.set_text"; }));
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
		auto Scene = Exchange({ { "jsonrpc", "2.0" }, { "id", 4 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, Scene && (*Scene)["result"]["structuredContent"]["dirty"] == false);
		PF_CHECK(Tests, Scene && (*Scene)["result"]["structuredContent"]["revision"].is_number_unsigned());
		if (!Scene) return;
		const Json SceneInfo = (*Scene)["result"]["structuredContent"];
		auto Created = Exchange({ { "jsonrpc", "2.0" }, { "id", 5 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "scene.create_entity" }, { "arguments", {
				{ "projectId", ProjectInfo["projectId"] }, { "sceneId", SceneInfo["sceneId"] },
				{ "expectedRevision", SceneInfo["revision"] }, { "name", "MCP stdio entity" } } } }) } });
		PF_CHECK(Tests, Created && (*Created)["result"]["isError"] == false);
		if (Created) PF_CHECK(Tests, (*Created)["result"]["structuredContent"]["created"] == true);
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
		auto PlayInitial = Exchange({ { "jsonrpc", "2.0" }, { "id", 16 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, PlayInitial && (*PlayInitial)["result"]["structuredContent"]["entityName"] == "MCP Play Actor" &&
			(*PlayInitial)["result"]["structuredContent"]["translation"][0] == 0.0 &&
			(*PlayInitial)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
		auto PlayAction = Exchange({ { "jsonrpc", "2.0" }, { "id", 17 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.send_action" }, { "arguments", {
				{ "actionId", "mcp.step" }, { "bindingId", "space" }, { "frames", 1 } } } }) } });
		PF_CHECK(Tests, PlayAction && (*PlayAction)["result"]["isError"] == false &&
			(*PlayAction)["result"]["structuredContent"]["queued"] == true);
		auto PlayAfterAction = Exchange({ { "jsonrpc", "2.0" }, { "id", 18 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, PlayAfterAction && (*PlayAfterAction)["result"]["structuredContent"]["running"] == true &&
			(*PlayAfterAction)["result"]["structuredContent"]["translation"][0] == 1.0 &&
			(*PlayAfterAction)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
		auto MoveAction = Exchange({ { "jsonrpc", "2.0" }, { "id", 22 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.send_action" }, { "arguments", {
				{ "actionId", "mcp.move" }, { "bindingId", "right" }, { "frames", 3 } } } }) } });
		PF_CHECK(Tests, MoveAction && (*MoveAction)["result"]["isError"] == false &&
			(*MoveAction)["result"]["structuredContent"]["queued"] == true);
		auto PlayAfterMove = Exchange({ { "jsonrpc", "2.0" }, { "id", 23 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, PlayAfterMove && (*PlayAfterMove)["result"]["structuredContent"]["running"] == true &&
			(*PlayAfterMove)["result"]["structuredContent"]["translation"][0] == 4.0 &&
			(*PlayAfterMove)["result"]["structuredContent"]["translation"][2] == 0.0 &&
			(*PlayAfterMove)["result"]["structuredContent"]["scriptDiagnostics"] == 0);
		auto StopPlay = Exchange({ { "jsonrpc", "2.0" }, { "id", 19 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.stop" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, StopPlay && (*StopPlay)["result"]["isError"] == false &&
			(*StopPlay)["result"]["structuredContent"]["running"] == false);
		auto PlayAfterStop = Exchange({ { "jsonrpc", "2.0" }, { "id", 20 }, { "method", "tools/call" },
			{ "params", PlainParams({ { "name", "play.inspect" }, { "arguments", Json::object() } }) } });
		PF_CHECK(Tests, PlayAfterStop && (*PlayAfterStop)["result"]["structuredContent"]["running"] == false);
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
	}
}

void RunEditorMcpSceneToolsTests(TestRunner& Tests)
{
	TestMcpClientUsesAuthoritativeSceneHistory(Tests);
	TestMcpWorkflowDelegatesToEditorOwners(Tests);
	TestMcpStdioClientUsesRegisteredTransport(Tests);
}

int RunEditorMcpStdioTestChild()
{
	return RunMcpStdioTestChild();
}
