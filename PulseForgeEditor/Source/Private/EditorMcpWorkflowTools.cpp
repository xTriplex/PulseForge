#include "Editor/EditorMcpWorkflowTools.h"

#include "Assets/ExportBuildProfile.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>

namespace PulseForgeEditor
{
	namespace
	{
		using Json = nlohmann::json;
		constexpr size_t MaximumArguments = 64u * 1024u;
		constexpr size_t MaximumActionFrames = 600;
		constexpr size_t MaximumListedActionBindings = 128;
		constexpr size_t MaximumProfileDynamicRoots = PulseForge::ExportBuildProfileSerializer::MaximumDynamicRoots;

		[[nodiscard]] std::expected<Json, std::string> ParseArguments(std::string_view Text)
		{
			if (Text.size() > MaximumArguments) return std::unexpected("MCP workflow arguments exceed the 64 KiB limit.");
			try
			{
				Json Value = Json::parse(Text);
				if (!Value.is_object()) return std::unexpected("MCP workflow arguments must be a JSON object.");
				return Value;
			}
			catch (const Json::exception& Exception)
			{
				return std::unexpected(std::string("Invalid MCP workflow arguments: ") + Exception.what());
			}
		}

		[[nodiscard]] std::expected<std::string, std::string> Encode(Json Result)
		{
			try { return Result.dump(); }
			catch (const Json::exception& Exception)
			{
				return std::unexpected(std::string("Could not encode MCP workflow result: ") + Exception.what());
			}
		}

		[[nodiscard]] std::string_view PhaseName(PulseForge::AssetExportPhase Phase) noexcept
		{
			using PulseForge::AssetExportPhase;
			switch (Phase)
			{
			case AssetExportPhase::Idle: return "idle";
			case AssetExportPhase::Validate: return "validate";
			case AssetExportPhase::ResolveTemplate: return "resolve_template";
			case AssetExportPhase::Cook: return "cook";
			case AssetExportPhase::Stage: return "stage";
			case AssetExportPhase::Verify: return "verify";
			case AssetExportPhase::Publish: return "publish";
			case AssetExportPhase::Complete: return "complete";
			case AssetExportPhase::Failed: return "failed";
			case AssetExportPhase::Cancelled: return "cancelled";
			}
			return "unknown";
		}

		[[nodiscard]] Json ProfileJson(const PulseForge::ExportBuildProfile& Profile)
		{
			Json Roots = Json::array();
			for (const PulseForge::AssetID& Root : Profile.DynamicRoots) Roots.push_back(Root.ToString());
			return {
				{ "profileId", Profile.ProfileID.ToString() },
				{ "displayName", Profile.DisplayName },
				{ "targetPlatform", Profile.TargetPlatform == PulseForge::ExportTargetPlatform::Windows ? "windows" :
					Profile.TargetPlatform == PulseForge::ExportTargetPlatform::Linux ? "linux" : "macos" },
				{ "architecture", Profile.Architecture == PulseForge::ExportTargetArchitecture::X64 ? "x64" : "arm64" },
				{ "configuration", PulseForge::GetCookedBuildConfigurationName(Profile.Configuration) },
				{ "renderer", "vulkan" },
				{ "artifactRole", Profile.ArtifactRole == PulseForge::ExportArtifactRole::Player ? "player" : "dedicatedServer" },
				{ "startupSceneId", Profile.StartupScene.ToString() },
				{ "dynamicRootIds", std::move(Roots) },
				{ "defaultOutputPath", Profile.DefaultOutputPath.generic_string() },
				{ "window", Profile.Window ? Json({ { "width", Profile.Window->Width }, { "height", Profile.Window->Height } }) : Json(nullptr) }
			};
		}

		[[nodiscard]] std::expected<size_t, std::string> ReadActionListPageValue(
			const Json& Arguments, std::string_view Name, uint64_t Default, uint64_t Minimum, uint64_t Maximum)
		{
			if (!Arguments.contains(Name)) return static_cast<size_t>(Default);
			const Json& Value = Arguments[Name];
			if (!Value.is_number_integer())
				return std::unexpected(std::string(Name) + " must be an integer.");

			uint64_t Number = 0;
			if (Value.is_number_unsigned()) Number = Value.get<uint64_t>();
			else
			{
				const int64_t Signed = Value.get<int64_t>();
				if (Signed < 0) return std::unexpected(std::string(Name) + " cannot be negative.");
				Number = static_cast<uint64_t>(Signed);
			}
			if (Number < Minimum || Number > Maximum)
				return std::unexpected(std::string(Name) + " is outside the supported range.");
			return static_cast<size_t>(Number);
		}

		[[nodiscard]] std::string_view ActionTypeName(PulseForge::ActionValueType Type) noexcept
		{
			switch (Type)
			{
			case PulseForge::ActionValueType::Digital: return "Digital";
			case PulseForge::ActionValueType::Axis1D: return "Axis1D";
			case PulseForge::ActionValueType::Axis2D: return "Axis2D";
			}
			return "Unknown";
		}

		[[nodiscard]] std::string_view ActionContextName(PulseForge::InputContext Context) noexcept
		{
			switch (Context)
			{
			case PulseForge::InputContext::Gameplay: return "Gameplay";
			case PulseForge::InputContext::EditorShortcuts: return "EditorShortcuts";
			case PulseForge::InputContext::ViewportNavigation: return "ViewportNavigation";
			case PulseForge::InputContext::TextEntry: return "TextEntry";
			case PulseForge::InputContext::RuntimeUI: return "RuntimeUI";
			}
			return "Unknown";
		}

		[[nodiscard]] std::string_view BindingKindName(PulseForge::ActionBindingKind Kind) noexcept
		{
			switch (Kind)
			{
			case PulseForge::ActionBindingKind::Button: return "Button";
			case PulseForge::ActionBindingKind::Axis: return "Axis";
			case PulseForge::ActionBindingKind::Stick: return "Stick";
			}
			return "Unknown";
		}

		[[nodiscard]] Json ControlNameJson(PulseForge::InputControl Control)
		{
			const std::string_view Name = PulseForge::GetInputControlName(Control);
			return Name.empty() ? Json(nullptr) : Json(std::string(Name));
		}

		[[nodiscard]] std::expected<uint32_t, std::string> ReadDimension(const Json& Value, std::string_view Name)
		{
			if (!Value.is_number_integer()) return std::unexpected(std::string(Name) + " must be an integer.");
			uint64_t Number = 0;
			if (Value.is_number_unsigned()) Number = Value.get<uint64_t>();
			else
			{
				const int64_t Signed = Value.get<int64_t>();
				if (Signed < 1) return std::unexpected(std::string(Name) + " must be positive.");
				Number = static_cast<uint64_t>(Signed);
			}
			if (Number > PulseForge::ExportBuildProfileSerializer::MaximumWindowDimension)
				return std::unexpected(std::string(Name) + " exceeds the supported window dimension.");
			return static_cast<uint32_t>(Number);
		}

		[[nodiscard]] std::expected<std::string, std::string> BuildSnapshot(
			const EditorMcpWorkflowToolContext& Context)
		{
			if (!Context.BuildProfiles) return std::unexpected("The Build Profiles controller is unavailable.");
			const auto State = Context.BuildProfiles->GetPanelState(Context.BuildProfileContext);
			Json Profile = State.Profile ? ProfileJson(*State.Profile) : Json(nullptr);
			Json Export = {
				{ "requestId", State.Export.RequestID }, { "phase", PhaseName(State.Export.Phase) },
				{ "progress", State.Export.Progress }, { "running", State.Export.Running },
				{ "cancellationRequested", State.Export.CancellationRequested },
				{ "logTruncated", State.Export.LogTruncated },
				{ "logTail", State.Export.Log.size() > 4096 ? State.Export.Log.substr(State.Export.Log.size() - 4096) : State.Export.Log },
				{ "publishedOutput", State.Export.PublishedOutput.empty() ? Json(nullptr) : Json(State.Export.PublishedOutput.generic_string()) },
				{ "error", State.Export.Error ? Json(State.Export.Error->Message) : Json(nullptr) }
			};
			return Encode({ { "profile", std::move(Profile) }, { "profilePath", State.ProfilePath.generic_string() },
				{ "templateDescriptor", State.TemplateDescriptorPath.generic_string() },
				{ "projectOpen", State.ProjectOpen }, { "savedContentReady", State.SavedContentReady },
				{ "dirtyReason", Context.BuildProfileContext.DirtyReason }, { "status", State.StatusMessage },
				{ "export", std::move(Export) } });
		}

		[[nodiscard]] std::expected<PulseForge::ExportBuildProfile, std::string> ConfigureProfile(
			PulseForge::ExportBuildProfile Profile, const Json& Arguments)
		{
			if (!Arguments.is_object()) return std::unexpected("Profile configuration must be an object.");
			if (Arguments.contains("displayName"))
			{
				if (!Arguments["displayName"].is_string()) return std::unexpected("displayName must be a string.");
				Profile.DisplayName = Arguments["displayName"].get<std::string>();
			}
			if (Arguments.contains("targetPlatform"))
			{
				if (!Arguments["targetPlatform"].is_string()) return std::unexpected("targetPlatform must be windows, linux or macos.");
				const std::string Value = Arguments["targetPlatform"].get<std::string>();
				if (Value == "windows") Profile.TargetPlatform = PulseForge::ExportTargetPlatform::Windows;
				else if (Value == "linux") Profile.TargetPlatform = PulseForge::ExportTargetPlatform::Linux;
				else if (Value == "macos") Profile.TargetPlatform = PulseForge::ExportTargetPlatform::MacOS;
				else return std::unexpected("targetPlatform must be windows, linux or macos.");
			}
			if (Arguments.contains("architecture"))
			{
				if (!Arguments["architecture"].is_string()) return std::unexpected("architecture must be x64 or arm64.");
				const std::string Value = Arguments["architecture"].get<std::string>();
				if (Value == "x64") Profile.Architecture = PulseForge::ExportTargetArchitecture::X64;
				else if (Value == "arm64") Profile.Architecture = PulseForge::ExportTargetArchitecture::Arm64;
				else return std::unexpected("architecture must be x64 or arm64.");
			}
			if (Arguments.contains("configuration"))
			{
				if (!Arguments["configuration"].is_string()) return std::unexpected("configuration must be Debug, Release or Dist.");
				auto Parsed = PulseForge::ParseCookedBuildConfiguration(Arguments["configuration"].get<std::string>());
				if (!Parsed) return std::unexpected(Parsed.error());
				Profile.Configuration = *Parsed;
			}
			if (Arguments.contains("artifactRole"))
			{
				if (!Arguments["artifactRole"].is_string())
					return std::unexpected("artifactRole must be player or dedicatedServer.");
				const std::string Value = Arguments["artifactRole"].get<std::string>();
				if (Value == "player") Profile.ArtifactRole = PulseForge::ExportArtifactRole::Player;
				else if (Value == "dedicatedServer") Profile.ArtifactRole = PulseForge::ExportArtifactRole::DedicatedServer;
				else return std::unexpected("artifactRole must be player or dedicatedServer.");
			}
			if (Arguments.contains("startupSceneId"))
			{
				if (!Arguments["startupSceneId"].is_string()) return std::unexpected("startupSceneId must be a scene UUID string.");
				auto Parsed = PulseForge::AssetID::Parse(Arguments["startupSceneId"].get<std::string>());
				if (!Parsed) return std::unexpected(Parsed.error().Message);
				Profile.StartupScene = *Parsed;
			}
			if (Arguments.contains("dynamicRootIds"))
			{
				const Json& Roots = Arguments["dynamicRootIds"];
				if (!Roots.is_array() || Roots.size() > MaximumProfileDynamicRoots)
					return std::unexpected("dynamicRootIds must be an array within the profile root limit.");
				Profile.DynamicRoots.clear();
				std::set<PulseForge::AssetID> Unique;
				for (const Json& Root : Roots)
				{
					if (!Root.is_string()) return std::unexpected("dynamicRootIds must contain scene UUID strings.");
					auto Parsed = PulseForge::AssetID::Parse(Root.get<std::string>());
					if (!Parsed) return std::unexpected(Parsed.error().Message);
					if (!Unique.insert(*Parsed).second) return std::unexpected("dynamicRootIds cannot contain duplicates.");
					Profile.DynamicRoots.push_back(*Parsed);
				}
			}
			if (Arguments.contains("defaultOutputPath"))
			{
				if (!Arguments["defaultOutputPath"].is_string()) return std::unexpected("defaultOutputPath must be a project-relative path.");
				const std::string Value = Arguments["defaultOutputPath"].get<std::string>();
				if (Value.empty() || Value.find('\0') != std::string::npos) return std::unexpected("defaultOutputPath cannot be empty.");
				const std::filesystem::path Path = std::filesystem::u8path(Value);
				if (Path.is_absolute() || Path.has_root_name() || Path.has_root_directory())
					return std::unexpected("defaultOutputPath must be project-relative.");
				for (const auto& Part : Path) if (Part == "..") return std::unexpected("defaultOutputPath cannot escape the project root.");
				Profile.DefaultOutputPath = Path.lexically_normal();
			}
			if (Arguments.contains("window"))
			{
				if (Arguments["window"].is_null()) Profile.Window.reset();
				else
				{
					const Json& Window = Arguments["window"];
					if (!Window.is_object() || !Window.contains("width") || !Window.contains("height"))
						return std::unexpected("window must be null or contain integer width and height.");
					auto Width = ReadDimension(Window["width"], "window.width");
					auto Height = ReadDimension(Window["height"], "window.height");
					if (!Width) return std::unexpected(Width.error());
					if (!Height) return std::unexpected(Height.error());
					Profile.Window = PulseForge::ExportWindowSettings{ *Width, *Height };
				}
			}
			if (Profile.ArtifactRole == PulseForge::ExportArtifactRole::DedicatedServer)
			{
				Profile.TargetPlatform = PulseForge::ExportTargetPlatform::Linux;
				Profile.Architecture = PulseForge::ExportTargetArchitecture::X64;
				Profile.Window.reset();
			}
			auto Valid = PulseForge::ExportBuildProfileSerializer::Serialize(Profile);
			if (!Valid) return std::unexpected(Valid.error().Message);
			return Profile;
		}
	} // namespace

	std::vector<EditorMcpToolDefinition> EditorMcpWorkflowTools::GetDefinitions()
	{
		return {
			{ "play.start", "Start Play", "Start the selected scene through the Editor's normal isolated Play transition.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "play.stop", "Stop Play", "Stop the active Editor Play session through its owning lifecycle.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "play.inspect", "Inspect Play", "Read runtime state, visible Runtime UI text, action-pulse delivery state, and diagnostics; optionally inspect one live entity by UUID.",
				R"({"type":"object","properties":{"entityId":{"type":"string","minLength":36,"maxLength":36}},"additionalProperties":false})" },
			{ "play.actions.list", "List gameplay actions", "Discover the selected project's actions and bindings, including which bindings play.send_action can pulse.",
				R"({"type":"object","properties":{"offset":{"type":"integer","minimum":0,"maximum":16384},"limit":{"type":"integer","minimum":1,"maximum":128}},"additionalProperties":false})" },
			{ "play.send_action", "Send named game action", "Pulse one mapped keyboard Button binding for a bounded number of Editor frames.",
				R"({"type":"object","properties":{"actionId":{"type":"string"},"bindingId":{"type":"string"},"frames":{"type":"integer","minimum":1,"maximum":600}},"required":["actionId","bindingId","frames"],"additionalProperties":false})" },
			{ "ui.open", "Open Runtime UI document", "Open a managed Runtime UI asset through the registered document editor.",
				R"({"type":"object","properties":{"assetId":{"type":"string"}},"required":["assetId"],"additionalProperties":false})" },
			{ "ui.inspect", "Inspect Runtime UI document", "Read supported Runtime UI layout properties and its current document revision.",
				R"({"type":"object","properties":{"assetId":{"type":"string"}},"required":["assetId"],"additionalProperties":false})" },
			{ "ui.set_text", "Edit Runtime UI text", "Edit a Text or Button label through the registered draft editor and document history.",
				R"({"type":"object","properties":{"assetId":{"type":"string"},"elementId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0},"text":{"type":"string","maxLength":16384}},"required":["assetId","elementId","expectedRevision","text"],"additionalProperties":false})" },
			{ "ui.save", "Save Runtime UI document", "Save the managed Runtime UI draft through its registered editor adapter.",
				R"({"type":"object","properties":{"assetId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0}},"required":["assetId","expectedRevision"],"additionalProperties":false})" },
			{ "ui.undo", "Undo Runtime UI edit", "Undo one Runtime UI edit through the document editor's history.",
				R"({"type":"object","properties":{"assetId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0}},"required":["assetId","expectedRevision"],"additionalProperties":false})" },
			{ "ui.redo", "Redo Runtime UI edit", "Redo one Runtime UI edit through the document editor's history.",
				R"({"type":"object","properties":{"assetId":{"type":"string"},"expectedRevision":{"type":"integer","minimum":0}},"required":["assetId","expectedRevision"],"additionalProperties":false})" },
			{ "build.profile.inspect", "Inspect Build Profile", "Read current profile, template and export status.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "build.profile.create", "Create Build Profile", "Create a profile through the existing Build Profiles controller.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "build.profile.configure", "Configure Build Profile", "Edit target, artifact role, startup scene, dynamic roots and output through the Build Profiles owner. Dedicated servers select Linux x64 and clear window settings.",
				R"({"type":"object","properties":{"displayName":{"type":"string"},"targetPlatform":{"enum":["windows","linux","macos"]},"architecture":{"enum":["x64","arm64"]},"configuration":{"enum":["Debug","Release","Dist"]},"artifactRole":{"enum":["player","dedicatedServer"]},"startupSceneId":{"type":"string"},"dynamicRootIds":{"type":"array","maxItems":4096,"items":{"type":"string"}},"defaultOutputPath":{"type":"string"},"window":{"type":["object","null"]}},"additionalProperties":false})" },
			{ "build.template.select", "Select Export Template", "Select a validated local player or dedicated-server template compatible with the profile.",
				R"({"type":"object","properties":{"descriptorPath":{"type":"string"}},"required":["descriptorPath"],"additionalProperties":false})" },
			{ "build.profile.save", "Save Build Profile", "Persist the profile under the selected project using the existing versioned serializer.",
				R"({"type":"object","properties":{"projectRelativePath":{"type":"string"}},"required":["projectRelativePath"],"additionalProperties":false})" },
			{ "build.validate", "Validate Export Request", "Check saved content, profile and compatible local export template before export.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "build.export.start", "Start Build Export", "Run the existing asynchronous cook/export service from saved project content.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "build.export.status", "Inspect Export Status", "Read bounded progress and diagnostics for the active export.",
				R"({"type":"object","properties":{},"additionalProperties":false})" },
			{ "build.export.cancel", "Cancel Build Export", "Request cancellation at the export service's supported boundary.",
				R"({"type":"object","properties":{},"additionalProperties":false})" }
		};
	}

	std::expected<EditorMcpActionPulseTarget, std::string> EditorMcpWorkflowTools::ResolveActionPulseTarget(
		const PulseForge::GameplayActionMap& ActionMap, std::string_view ActionID, std::string_view BindingID)
	{
		const auto Action = std::find_if(ActionMap.Actions.begin(), ActionMap.Actions.end(),
			[ActionID](const PulseForge::GameplayActionDefinition& Candidate) { return Candidate.Id == ActionID; });
		if (Action == ActionMap.Actions.end()) return std::unexpected("Unknown Gameplay action.");
		if (Action->Context != PulseForge::InputContext::Gameplay)
			return std::unexpected("The requested action is not in the Gameplay context.");
		switch (Action->Type)
		{
		case PulseForge::ActionValueType::Digital:
		case PulseForge::ActionValueType::Axis1D:
		case PulseForge::ActionValueType::Axis2D:
			break;
		default:
			return std::unexpected("The requested Gameplay action type is unsupported.");
		}
		const auto Binding = std::find_if(Action->Bindings.begin(), Action->Bindings.end(),
			[BindingID](const PulseForge::ActionBinding& Candidate) { return Candidate.Id == BindingID; });
		if (Binding == Action->Bindings.end()) return std::unexpected("Unknown binding for the requested Gameplay action.");
		if (Binding->Kind != PulseForge::ActionBindingKind::Button ||
			Binding->Primary.Device != PulseForge::InputDevice::Keyboard || Binding->ModifierCount != 0)
			return std::unexpected("The requested binding must be a modifier-free keyboard Button binding.");
		return EditorMcpActionPulseTarget{ .Action = &*Action, .Binding = &*Binding };
	}

	bool EditorMcpWorkflowTools::Owns(std::string_view ToolName) noexcept
	{
		return ToolName.starts_with("play.") || ToolName.starts_with("build.") || ToolName.starts_with("ui.");
	}

	std::expected<std::string, std::string> EditorMcpWorkflowTools::Handle(
		const EditorMcpWorkflowToolContext& Context, std::string_view ToolName, std::string_view ArgumentsJson)
	{
		auto Parsed = ParseArguments(ArgumentsJson);
		if (!Parsed) return std::unexpected(Parsed.error());
		const Json& Arguments = *Parsed;
		if (ToolName.starts_with("ui."))
		{
			if (!Context.HandleUI) return std::unexpected("The registered Runtime UI document tools are unavailable.");
			return Context.HandleUI(ToolName, ArgumentsJson);
		}
		if (ToolName == "play.start")
		{
			if (Context.RuntimeActive) return std::unexpected("Play is already active.");
			if (!Context.StartPlay) return std::unexpected("The Editor Play service is unavailable.");
			auto Started = Context.StartPlay();
			if (!Started) return std::unexpected(Started.error());
			return Encode({ { "running", true } });
		}
		if (ToolName == "play.stop")
		{
			if (Context.RuntimeActive)
			{
				if (!Context.StopPlay) return std::unexpected("The Editor Play stop service is unavailable.");
				Context.StopPlay();
			}
			return Encode({ { "running", false } });
		}
		if (ToolName == "play.inspect")
		{
			if (!Context.InspectPlay) return std::unexpected("The Editor runtime inspection service is unavailable.");
			std::string_view EntityID;
			if (Arguments.contains("entityId"))
			{
				if (!Arguments["entityId"].is_string() || Arguments["entityId"].get_ref<const std::string&>().size() != 36)
					return std::unexpected("entityId must be a 36-character runtime entity UUID.");
				EntityID = Arguments["entityId"].get_ref<const std::string&>();
			}
			auto Result = Context.InspectPlay(EntityID);
			if (!Result) return std::unexpected(Result.error());
			try { (void)Json::parse(*Result); }
			catch (const Json::exception&) { return std::unexpected("The Editor runtime inspection returned invalid JSON."); }
			return *Result;
		}
		if (ToolName == "play.actions.list")
		{
			if (!Context.GameplayActions)
				return std::unexpected("The selected project's Gameplay action map is unavailable.");
			const PulseForge::GameplayActionMap& ActionMap = *Context.GameplayActions;
			if (ActionMap.Actions.size() > PulseForge::GameplayInputService::MaximumActions)
				return std::unexpected("The selected project's Gameplay action map exceeds the supported action limit.");

			auto Offset = ReadActionListPageValue(Arguments, "offset", 0, 0, 16384);
			auto Limit = ReadActionListPageValue(Arguments, "limit", 100, 1, MaximumListedActionBindings);
			if (!Offset) return std::unexpected(Offset.error());
			if (!Limit) return std::unexpected(Limit.error());

			Json Bindings = Json::array();
			size_t EntryIndex = 0;
			for (const PulseForge::GameplayActionDefinition& Action : ActionMap.Actions)
			{
				if (Action.Bindings.size() > 64)
					return std::unexpected("The selected project's action map contains an oversized binding list.");
				const auto AppendBinding = [&](const PulseForge::ActionBinding* Binding)
				{
					const size_t CurrentIndex = EntryIndex++;
					if (CurrentIndex < *Offset || CurrentIndex - *Offset >= *Limit) return;

					Json Modifiers = Json::array();
					bool Pulseable = false;
					Json PulseabilityReason = "The action has no bindings.";
					if (Binding)
					{
						const size_t ModifierCount = std::min<size_t>(Binding->ModifierCount, Binding->Modifiers.size());
						for (size_t Index = 0; Index < ModifierCount; ++Index)
							Modifiers.push_back(ControlNameJson(Binding->Modifiers[Index]));
						auto PulseTarget = ResolveActionPulseTarget(ActionMap, Action.Id, Binding->Id);
						Pulseable = PulseTarget.has_value();
						PulseabilityReason = PulseTarget ? Json(nullptr) : Json(PulseTarget.error());
					}
					Bindings.push_back({
						{ "actionId", Action.Id },
						{ "context", ActionContextName(Action.Context) },
						{ "actionType", ActionTypeName(Action.Type) },
						{ "bindingId", Binding ? Json(Binding->Id) : Json(nullptr) },
						{ "bindingKind", Binding ? Json(BindingKindName(Binding->Kind)) : Json(nullptr) },
						{ "primaryControl", Binding ? ControlNameJson(Binding->Primary) : Json(nullptr) },
						{ "secondaryControl", Binding && Binding->Kind != PulseForge::ActionBindingKind::Button ?
							ControlNameJson(Binding->Secondary) : Json(nullptr) },
						{ "modifiers", std::move(Modifiers) },
						{ "pulseable", Pulseable },
						{ "pulseabilityReason", std::move(PulseabilityReason) }
					});
				};

				if (Action.Bindings.empty()) AppendBinding(nullptr);
				else for (const PulseForge::ActionBinding& Binding : Action.Bindings) AppendBinding(&Binding);
			}
			return Encode({
				{ "bindings", std::move(Bindings) },
				{ "offset", *Offset },
				{ "limit", *Limit },
				{ "total", EntryIndex },
				{ "hasMore", *Offset < EntryIndex && EntryIndex - *Offset > *Limit }
			});
		}
		if (ToolName == "play.send_action")
		{
			if (!Context.RuntimeActive) return std::unexpected("Start Play before sending a game action.");
			if (!Arguments.contains("actionId") || !Arguments["actionId"].is_string() ||
				!Arguments.contains("bindingId") || !Arguments["bindingId"].is_string() ||
				!Arguments.contains("frames") || !Arguments["frames"].is_number_integer())
				return std::unexpected("play.send_action requires actionId, bindingId and integer frames.");
			uint64_t Frames = 0;
			if (Arguments["frames"].is_number_unsigned()) Frames = Arguments["frames"].get<uint64_t>();
			else
			{
				const int64_t SignedFrames = Arguments["frames"].get<int64_t>();
				if (SignedFrames > 0) Frames = static_cast<uint64_t>(SignedFrames);
			}
			if (Frames == 0 || Frames > MaximumActionFrames) return std::unexpected("frames must be between 1 and 600.");
			if (!Context.SendAction) return std::unexpected("The Editor named-action input service is unavailable.");
			return Context.SendAction(Arguments["actionId"].get<std::string>(),
				Arguments["bindingId"].get<std::string>(), static_cast<size_t>(Frames));
		}

		if (!Context.BuildProfiles) return std::unexpected("The Build Profiles controller is unavailable.");
		using ActionKind = EditorBuildProfileActionKind;
		if (ToolName == "build.profile.create")
		{
			(void)Context.BuildProfiles->HandleAction({ ActionKind::NewProfile }, Context.BuildProfileContext);
			return BuildSnapshot(Context);
		}
		if (ToolName == "build.profile.inspect" || ToolName == "build.export.status") return BuildSnapshot(Context);
		if (ToolName == "build.profile.configure")
		{
			const auto State = Context.BuildProfiles->GetPanelState(Context.BuildProfileContext);
			if (!State.Profile) return std::unexpected("Create or load a build profile before configuring it.");
			auto Configured = ConfigureProfile(*State.Profile, Arguments);
			if (!Configured) return std::unexpected(Configured.error());
			Context.BuildProfiles->ApplyProfileEdit(std::move(*Configured));
			return BuildSnapshot(Context);
		}
		if (ToolName == "build.template.select")
		{
			if (!Arguments.contains("descriptorPath") || !Arguments["descriptorPath"].is_string())
				return std::unexpected("descriptorPath must be a local export template path.");
			const auto State = Context.BuildProfiles->GetPanelState(Context.BuildProfileContext);
			if (!State.Profile) return std::unexpected("Create or load a build profile before selecting its template.");
			const std::filesystem::path Descriptor = std::filesystem::u8path(Arguments["descriptorPath"].get<std::string>());
			auto Loaded = PulseForge::LoadExportTemplateDescriptor(Descriptor);
			if (!Loaded) return std::unexpected(Loaded.error().Message);
			if (Loaded->TargetPlatform != State.Profile->TargetPlatform || Loaded->TargetArchitecture != State.Profile->Architecture ||
				Loaded->Configuration != State.Profile->Configuration || Loaded->ArtifactRole != State.Profile->ArtifactRole)
				return std::unexpected("The selected export template does not match the profile target, architecture, configuration and artifact role.");
			auto Root = PulseForge::ResolveExportTemplateRoot(Descriptor);
			if (!Root) return std::unexpected(Root.error().Message);
			Context.BuildProfiles->ResolveDialogResult({ EditorBuildProfileDialogKind::SelectTemplate, {}, {} }, Descriptor);
			return BuildSnapshot(Context);
		}
		if (ToolName == "build.profile.save")
		{
			if (!Arguments.contains("projectRelativePath") || !Arguments["projectRelativePath"].is_string() || !Context.ResolveProfilePath)
				return std::unexpected("projectRelativePath and the selected project's profile resolver are required.");
			auto Destination = Context.ResolveProfilePath(Arguments["projectRelativePath"].get<std::string>());
			if (!Destination) return std::unexpected(Destination.error());
			Context.BuildProfiles->ResolveDialogResult({ EditorBuildProfileDialogKind::SaveProfileAs, {}, {} }, *Destination);
			return BuildSnapshot(Context);
		}
		if (ToolName == "build.validate")
		{
			const auto State = Context.BuildProfiles->GetPanelState(Context.BuildProfileContext);
			if (!Context.BuildProfileContext.DirtyReason.empty()) return std::unexpected(Context.BuildProfileContext.DirtyReason);
			if (!State.Profile) return std::unexpected("Create or load a build profile before validation.");
			auto Serialized = PulseForge::ExportBuildProfileSerializer::Serialize(*State.Profile);
			if (!Serialized) return std::unexpected(Serialized.error().Message);
			if (State.TemplateDescriptorPath.empty()) return std::unexpected("Select a compatible local export template before validation.");
			auto Descriptor = PulseForge::LoadExportTemplateDescriptor(State.TemplateDescriptorPath);
			if (!Descriptor) return std::unexpected(Descriptor.error().Message);
			if (Descriptor->TargetPlatform != State.Profile->TargetPlatform || Descriptor->TargetArchitecture != State.Profile->Architecture ||
				Descriptor->Configuration != State.Profile->Configuration || Descriptor->ArtifactRole != State.Profile->ArtifactRole)
				return std::unexpected("The selected export template does not match the profile target, architecture, configuration and artifact role.");
			auto Root = PulseForge::ResolveExportTemplateRoot(State.TemplateDescriptorPath);
			if (!Root) return std::unexpected(Root.error().Message);
			return Encode({ { "valid", true }, { "savedContentReady", State.SavedContentReady },
				{ "targetPlatform", static_cast<uint8_t>(State.Profile->TargetPlatform) },
				{ "configuration", PulseForge::GetCookedBuildConfigurationName(State.Profile->Configuration) } });
		}
		if (ToolName == "build.export.start")
		{
			(void)Context.BuildProfiles->HandleAction({ ActionKind::StartExport }, Context.BuildProfileContext);
			return BuildSnapshot(Context);
		}
		if (ToolName == "build.export.cancel")
		{
			(void)Context.BuildProfiles->HandleAction({ ActionKind::CancelExport }, Context.BuildProfileContext);
			return BuildSnapshot(Context);
		}
		return std::unexpected("Unknown PulseForge workflow tool: " + std::string(ToolName));
	}
} // namespace PulseForgeEditor
