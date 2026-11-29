#include "Editor/EditorMaterialGraphAdapter.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace PulseForgeEditor
{
	namespace
	{
		using namespace PulseForge;

		EditorGraphPinDefinition MakePin(std::string Key, std::string Label, EditorGraphPinDirection Direction,
			EditorGraphPinType Type, EditorGraphValue Value = {}, EditorGraphPinDefaultControl Control =
				EditorGraphPinDefaultControl::WhenDisconnected, bool Required = false)
		{
			if (std::holds_alternative<std::monostate>(Value))
			{
				switch (Type)
				{
				case EditorGraphPinType::Float: Value = 0.0; break;
				case EditorGraphPinType::Vector3:
				case EditorGraphPinType::Color: Value = EditorGraphVector3{}; break;
				case EditorGraphPinType::Boolean: Value = false; break;
				case EditorGraphPinType::String: Value = std::string{}; break;
				case EditorGraphPinType::Execution:
			case EditorGraphPinType::UV: break;
				}
			}
			return { std::move(Key), std::move(Label), Direction, Type,
				Direction == EditorGraphPinDirection::Input ? EditorGraphPinCardinality::Single :
					EditorGraphPinCardinality::Multiple,
				std::move(Value), Control, false, Required };
		}

		EditorGraphPinType ResolveNodeType(const MaterialGraphSource& Source, UUID NodeID,
			std::unordered_map<UUID, EditorGraphPinType, UUIDHash>& Cache,
			std::unordered_set<UUID, UUIDHash>& Visiting)
		{
			if (const auto Found = Cache.find(NodeID); Found != Cache.end()) return Found->second;
			const auto Node = std::find_if(Source.Nodes.begin(), Source.Nodes.end(),
				[NodeID](const auto& Candidate) { return Candidate.ID == NodeID; });
			if (Node == Source.Nodes.end() || !Visiting.insert(NodeID).second) return EditorGraphPinType::Float;
			EditorGraphPinType Result = EditorGraphPinType::Float;
			switch (Node->Kind)
			{
			case MaterialGraphNodeKind::ColorConstant:
			case MaterialGraphNodeKind::BaseColorTextureSample: Result = EditorGraphPinType::Color; break;
			case MaterialGraphNodeKind::UV0: Result = EditorGraphPinType::UV; break;
			case MaterialGraphNodeKind::Reroute:
				if (const auto Incoming = std::find_if(Source.Connections.begin(), Source.Connections.end(),
					[NodeID](const auto& Link) { return Link.InputNode == NodeID && Link.InputSlot == 0; });
					Incoming != Source.Connections.end())
					Result = ResolveNodeType(Source, Incoming->OutputNode, Cache, Visiting);
				break;
			case MaterialGraphNodeKind::FloatConstant:
			case MaterialGraphNodeKind::FloatParameter:
			case MaterialGraphNodeKind::Add:
			case MaterialGraphNodeKind::Multiply:
			case MaterialGraphNodeKind::PbrOutput: Result = EditorGraphPinType::Float; break;
			}
			Visiting.erase(NodeID);
			Cache.insert_or_assign(NodeID, Result);
			return Result;
		}

		std::string NodeTypeKey(const MaterialGraphNode& Node, EditorGraphPinType RerouteType)
		{
			switch (Node.Kind)
			{
			case MaterialGraphNodeKind::FloatConstant: return "pulseforge.material.float-constant";
			case MaterialGraphNodeKind::ColorConstant: return "pulseforge.material.color-constant";
			case MaterialGraphNodeKind::FloatParameter: return "pulseforge.material.float-parameter";
			case MaterialGraphNodeKind::Add: return "pulseforge.material.add";
			case MaterialGraphNodeKind::Multiply: return "pulseforge.material.multiply";
			case MaterialGraphNodeKind::Reroute:
				switch (RerouteType)
				{
				case EditorGraphPinType::Color: return "pulseforge.reroute.color";
				case EditorGraphPinType::UV: return "pulseforge.reroute.uv";
				default: return "pulseforge.reroute.float";
				}
			case MaterialGraphNodeKind::UV0: return "pulseforge.material.uv0";
			case MaterialGraphNodeKind::BaseColorTextureSample: return "pulseforge.material.base-color-sample";
			case MaterialGraphNodeKind::PbrOutput: return "pulseforge.material.pbr-output";
			}
			return {};
		}

		std::optional<MaterialGraphNodeKind> MaterialKind(std::string_view TypeKey)
		{
			if (TypeKey == "pulseforge.material.float-constant") return MaterialGraphNodeKind::FloatConstant;
			if (TypeKey == "pulseforge.material.color-constant") return MaterialGraphNodeKind::ColorConstant;
			if (TypeKey == "pulseforge.material.float-parameter") return MaterialGraphNodeKind::FloatParameter;
			if (TypeKey == "pulseforge.material.add") return MaterialGraphNodeKind::Add;
			if (TypeKey == "pulseforge.material.multiply") return MaterialGraphNodeKind::Multiply;
			if (TypeKey.starts_with("pulseforge.reroute.")) return MaterialGraphNodeKind::Reroute;
			if (TypeKey == "pulseforge.material.uv0") return MaterialGraphNodeKind::UV0;
			if (TypeKey == "pulseforge.material.base-color-sample") return MaterialGraphNodeKind::BaseColorTextureSample;
			if (TypeKey == "pulseforge.material.pbr-output") return MaterialGraphNodeKind::PbrOutput;
			return std::nullopt;
		}

		EditorGraphValue PinValue(const EditorGraphNode& Node, std::string_view Key)
		{
			const auto Pin = std::find_if(Node.Pins.begin(), Node.Pins.end(),
				[Key](const auto& Candidate) { return Candidate.Key == Key; });
			return Pin == Node.Pins.end() ? EditorGraphValue{} : Pin->DefaultValue;
		}

		std::expected<PulseForge::MaterialGraphSource, std::string> ToSourceUnchecked(const EditorGraph& Graph)
		{
			MaterialGraphSource Source;
			Source.GraphID = Graph.ID;
			Source.Nodes.reserve(Graph.Nodes.size());
			std::unordered_map<UUID, std::pair<UUID, uint8_t>, UUIDHash> InputPins;
			std::unordered_map<UUID, UUID, UUIDHash> OutputPins;
			for (const auto& Node : Graph.Nodes)
			{
				const auto Kind = MaterialKind(Node.TypeKey);
				if (!Kind) continue;
				MaterialGraphNode Record;
				Record.ID = Node.ID;
				Record.Kind = *Kind;
				Record.X = Node.X;
				Record.Y = Node.Y;
				if (*Kind == MaterialGraphNodeKind::FloatConstant || *Kind == MaterialGraphNodeKind::FloatParameter)
				{
					const auto Value = PinValue(Node, "value");
					if (std::holds_alternative<double>(Value))
					{
						const double Number = std::get<double>(Value);
						if (!std::isfinite(Number) || std::abs(Number) > std::numeric_limits<float>::max())
							return std::unexpected("Material scalar graph values must be finite and representable as float");
						Record.Value = static_cast<float>(Number);
					}
					if (*Kind == MaterialGraphNodeKind::FloatParameter)
						Record.ParameterName = Node.CustomData.empty() ? "Parameter_" + Node.ID.ToString().substr(0, 8) : Node.CustomData;
				}
				else if (*Kind == MaterialGraphNodeKind::ColorConstant)
				{
					const auto Value = PinValue(Node, "color");
					if (std::holds_alternative<EditorGraphVector3>(Value))
					{
						const auto Color = std::get<EditorGraphVector3>(Value);
						if (!std::isfinite(Color.X) || !std::isfinite(Color.Y) || !std::isfinite(Color.Z) ||
							std::abs(Color.X) > std::numeric_limits<float>::max() ||
							std::abs(Color.Y) > std::numeric_limits<float>::max() ||
							std::abs(Color.Z) > std::numeric_limits<float>::max())
							return std::unexpected("Material color graph values must be finite and representable as float");
						Record.Color = { static_cast<float>(Color.X), static_cast<float>(Color.Y), static_cast<float>(Color.Z) };
					}
				}
				Source.Nodes.push_back(std::move(Record));
				for (const auto& Pin : Node.Pins)
				{
					if (Pin.Direction == EditorGraphPinDirection::Output) OutputPins.emplace(Pin.ID, Node.ID);
					else
					{
						uint8_t Slot = 0;
						if (Node.TypeKey == "pulseforge.material.add" || Node.TypeKey == "pulseforge.material.multiply")
							Slot = Pin.Key == "b" ? 1 : 0;
						else if (Node.TypeKey == "pulseforge.material.pbr-output")
							Slot = Pin.Key == "metallic" ? 1 : Pin.Key == "roughness" ? 2 : 0;
						InputPins.emplace(Pin.ID, std::pair{ Node.ID, Slot });
					}
				}
			}
			Source.Connections.reserve(Graph.Connections.size());
			for (const auto& Connection : Graph.Connections)
			{
				const auto Output = OutputPins.find(Connection.OutputPin);
				const auto Input = InputPins.find(Connection.InputPin);
				if (Output == OutputPins.end() || Input == InputPins.end()) continue;
				Source.Connections.push_back({ Connection.ID, Output->second, Input->second.first, Input->second.second });
			}
			return Source;
		}
	}

	EditorGraphSchema MakeMaterialGraphEditorSchema()
	{
		EditorGraphSchema Schema;
		Schema.Key = "pulseforge.material-graph";
		Schema.Version = 1;
		Schema.ReplaceOccupiedInput = false;
		Schema.RerouteTypes = { EditorGraphPinType::Float, EditorGraphPinType::Color, EditorGraphPinType::UV };
		Schema.ReroutePolicyAware = true;
		Schema.PinIdentityPolicy = [](PulseForge::UUID NodeID, std::string_view, std::string_view PinKey,
			EditorGraphPinDirection Direction)
		{
			const uint8_t Slot = PinKey == "b" || PinKey == "metallic" ? 1 : PinKey == "roughness" ? 2 : 0;
			return PulseForge::GetMaterialGraphPinID(NodeID, Direction == EditorGraphPinDirection::Output, Slot);
		};
		Schema.PinTypeCompatibilityPolicy = [](EditorGraphPinType Output, EditorGraphPinType Input)
		{
			return Output == Input || (Output == EditorGraphPinType::Float && Input == EditorGraphPinType::Color);
		};
		Schema.NodeDeletionPolicy = [](const EditorGraph& Graph, std::span<const PulseForge::UUID> NodeIDs)
			-> std::optional<std::string>
		{
			for (const PulseForge::UUID ID : NodeIDs)
				if (std::any_of(Graph.Nodes.begin(), Graph.Nodes.end(), [ID](const auto& Node)
					{ return Node.ID == ID && Node.TypeKey == "pulseforge.material.pbr-output"; }))
					return "PBR Output is required and can't be deleted.";
			return std::nullopt;
		};
		Schema.PinDefaultValuePolicy = [](const EditorGraph&, const EditorGraphPin& Pin, const EditorGraphValue& Value)
			-> std::optional<std::string>
		{
			if (Pin.Key != "metallic" && Pin.Key != "roughness") return std::nullopt;
			if (!std::holds_alternative<double>(Value) || !std::isfinite(std::get<double>(Value)) ||
				std::get<double>(Value) < 0.0 || std::get<double>(Value) > 1.0)
				return "Metallic and Roughness defaults must be finite values in the range [0, 1].";
			return std::nullopt;
		};
		Schema.GraphValidationPolicy = [](const EditorGraph& Graph) -> std::optional<EditorGraphDiagnostic>
		{
			if (const auto Fallbacks = GetEditorMaterialGraphFallbackValues(Graph); !Fallbacks)
				return EditorGraphDiagnostic{ "material.fallback", Fallbacks.error(), Graph.ID };
			auto Source = ToSourceUnchecked(Graph);
			if (!Source) return EditorGraphDiagnostic{ "material.source", Source.error(), Graph.ID };
			const auto Validation = PulseForge::ValidateMaterialGraphSource(*Source);
			const auto Invalid = std::find_if(Validation.Diagnostics.begin(), Validation.Diagnostics.end(),
				[](const auto& Diagnostic) { return Diagnostic.Kind != MaterialGraphDiagnosticKind::IncompleteAuthoring; });
			if (Invalid == Validation.Diagnostics.end()) return std::nullopt;
			return EditorGraphDiagnostic{ "material.source", Invalid->Message,
				Invalid->Pin.IsNil() ? Invalid->Node : Invalid->Pin };
		};
		const auto Output = EditorGraphPinDirection::Output;
		const auto Input = EditorGraphPinDirection::Input;
		const auto Always = EditorGraphPinDefaultControl::Always;
		const EditorGraphNumericEditPolicy UnitIntervalEdit{ .Step = 0.01, .FastStep = 0.01,
			.Minimum = 0.0, .Maximum = 1.0 };
		Schema.Nodes = {
			{ "pulseforge.material.float-constant", "Scalar Constant",
				{ MakePin("value", "Value", Output, EditorGraphPinType::Float, 0.0, Always) } },
			{ "pulseforge.material.color-constant", "Color Constant",
				{ MakePin("color", "Color", Output, EditorGraphPinType::Color, EditorGraphVector3{ 1.0, 1.0, 1.0 }, Always) } },
			{ "pulseforge.material.float-parameter", "Scalar Parameter",
				{ MakePin("value", "Default", Output, EditorGraphPinType::Float, 0.0, Always) }, "Parameter", "" },
			{ "pulseforge.material.add", "Add",
				{ MakePin("a", "A", Input, EditorGraphPinType::Float, 0.0, EditorGraphPinDefaultControl::WhenDisconnected, true),
				  MakePin("b", "B", Input, EditorGraphPinType::Float, 0.0, EditorGraphPinDefaultControl::WhenDisconnected, true),
				  MakePin("result", "Result", Output, EditorGraphPinType::Float, 0.0, EditorGraphPinDefaultControl::Never) } },
			{ "pulseforge.material.multiply", "Multiply",
				{ MakePin("a", "A", Input, EditorGraphPinType::Float, 1.0, EditorGraphPinDefaultControl::WhenDisconnected, true),
				  MakePin("b", "B", Input, EditorGraphPinType::Float, 1.0, EditorGraphPinDefaultControl::WhenDisconnected, true),
				  MakePin("result", "Result", Output, EditorGraphPinType::Float, 0.0, EditorGraphPinDefaultControl::Never) } },
			{ "pulseforge.material.uv0", "UV0", { MakePin("uv", "UV", Output, EditorGraphPinType::UV, {}, EditorGraphPinDefaultControl::Never) } },
			{ "pulseforge.material.base-color-sample", "Base Color Texture Sample",
				{ MakePin("uv", "UV", Input, EditorGraphPinType::UV, {}, EditorGraphPinDefaultControl::Never, true),
				  MakePin("color", "Color", Output, EditorGraphPinType::Color, {}, EditorGraphPinDefaultControl::Never) } },
			{ "pulseforge.material.pbr-output", "PBR Output",
				{ MakePin("baseColor", "Base Color", Input, EditorGraphPinType::Color, EditorGraphVector3{ 1.0, 1.0, 1.0 },
					EditorGraphPinDefaultControl::WhenDisconnected, true),
				  MakePin("metallic", "Metallic", Input, EditorGraphPinType::Float, 0.0,
					EditorGraphPinDefaultControl::WhenDisconnected, true),
				  MakePin("roughness", "Roughness", Input, EditorGraphPinType::Float, 1.0,
					EditorGraphPinDefaultControl::WhenDisconnected, true) } }
		};
		auto OutputDefinition = std::find_if(Schema.Nodes.begin(), Schema.Nodes.end(), [](const auto& Node)
			{ return Node.TypeKey == "pulseforge.material.pbr-output"; });
		if (OutputDefinition != Schema.Nodes.end())
			for (auto& Pin : OutputDefinition->Pins)
				if (Pin.Key == "metallic" || Pin.Key == "roughness")
					Pin.NumericEdit = UnitIntervalEdit;
		auto ColorConstantDefinition = std::find_if(Schema.Nodes.begin(), Schema.Nodes.end(), [](const auto& Node)
			{ return Node.TypeKey == "pulseforge.material.color-constant"; });
		if (ColorConstantDefinition != Schema.Nodes.end())
			for (auto& Pin : ColorConstantDefinition->Pins)
				if (Pin.Key == "color")
					Pin.NumericEdit = UnitIntervalEdit;
		return Schema;
	}

	std::expected<EditorGraph, std::string> ToEditorMaterialGraph(const PulseForge::MaterialGraphSource& Source)
	{
		return ToEditorMaterialGraph(Source, {});
	}

	std::expected<EditorGraph, std::string> ToEditorMaterialGraph(
		const PulseForge::MaterialAssetDesc& Material)
	{
		if (!Material.Graph) return std::unexpected("The Material does not contain a graph source");
		return ToEditorMaterialGraph(*Material.Graph, { Material.MetallicFactor, Material.RoughnessFactor });
	}

	std::expected<EditorGraph, std::string> ToEditorMaterialGraph(
		const PulseForge::MaterialGraphSource& Source, EditorMaterialGraphFallbackValues Fallbacks)
	{
		if (Source.Version != PulseForge::MaterialGraphSource::CurrentVersion)
			return std::unexpected("The Material graph version is not supported by the editor adapter");
		if (!std::isfinite(Fallbacks.MetallicFactor) || Fallbacks.MetallicFactor < 0.0f || Fallbacks.MetallicFactor > 1.0f ||
			!std::isfinite(Fallbacks.RoughnessFactor) || Fallbacks.RoughnessFactor < 0.0f || Fallbacks.RoughnessFactor > 1.0f)
			return std::unexpected("Material Metallic and Roughness factors must be finite values in the range [0, 1]");
		const auto Schema = MakeMaterialGraphEditorSchema();
		std::unordered_map<PulseForge::UUID, EditorGraphPinType, PulseForge::UUIDHash> Types;
		std::unordered_set<PulseForge::UUID, PulseForge::UUIDHash> Visiting;
		EditorGraph Graph{ Source.GraphID, Schema.Key, Schema.Version, {}, {} };
		Graph.Nodes.reserve(Source.Nodes.size());
		for (const auto& SourceNode : Source.Nodes)
		{
			const auto Type = ResolveNodeType(Source, SourceNode.ID, Types, Visiting);
			const std::string Key = NodeTypeKey(SourceNode, Type);
			const auto Definition = std::find_if(Schema.Nodes.begin(), Schema.Nodes.end(),
				[&Key](const auto& Candidate) { return Candidate.TypeKey == Key; });
			const auto* Reroute = Key.starts_with("pulseforge.reroute.")
				? FindEditorGraphNodeDefinition(Schema, Key) : nullptr;
			const EditorGraphNodeDefinition* NodeDefinition = Definition != Schema.Nodes.end() ? &*Definition : Reroute;
			if (!NodeDefinition) return std::unexpected("The Material graph contains a node the shared editor schema does not support");
			EditorGraphNode Node{ SourceNode.ID, Key, SourceNode.X, SourceNode.Y, {} };
			Node.CustomData = SourceNode.ParameterName;
			Node.Pins.reserve(NodeDefinition->Pins.size());
			for (const auto& Pin : NodeDefinition->Pins)
			{
				const bool OutputPin = Pin.Direction == EditorGraphPinDirection::Output;
				const uint8_t Slot = Pin.Key == "b" ? 1 : Pin.Key == "metallic" ? 1 : Pin.Key == "roughness" ? 2 : 0;
				const UUID PinID = GetMaterialGraphPinID(SourceNode.ID, OutputPin, Slot);
				EditorGraphValue Value = Pin.DefaultValue;
				if (SourceNode.Kind == MaterialGraphNodeKind::FloatConstant ||
					SourceNode.Kind == MaterialGraphNodeKind::FloatParameter)
					if (OutputPin) Value = static_cast<double>(SourceNode.Value);
				if (SourceNode.Kind == MaterialGraphNodeKind::ColorConstant && OutputPin)
					Value = EditorGraphVector3{ SourceNode.Color[0], SourceNode.Color[1], SourceNode.Color[2] };
				if (SourceNode.Kind == MaterialGraphNodeKind::PbrOutput && Pin.Key == "metallic")
					Value = static_cast<double>(Fallbacks.MetallicFactor);
				if (SourceNode.Kind == MaterialGraphNodeKind::PbrOutput && Pin.Key == "roughness")
					Value = static_cast<double>(Fallbacks.RoughnessFactor);
				Node.Pins.push_back({ PinID, Pin.Key, Pin.Direction, Pin.Type, Pin.Cardinality, std::move(Value) });
			}
			Graph.Nodes.push_back(std::move(Node));
		}
		Graph.Connections.reserve(Source.Connections.size());
		for (const auto& Link : Source.Connections)
			Graph.Connections.push_back({ Link.ID, GetMaterialGraphPinID(Link.OutputNode, true, 0),
				GetMaterialGraphPinID(Link.InputNode, false, Link.InputSlot) });
		return Graph;
	}

	std::expected<EditorMaterialGraphFallbackValues, std::string> GetEditorMaterialGraphFallbackValues(
		const EditorGraph& Graph)
	{
		const auto Output = std::find_if(Graph.Nodes.begin(), Graph.Nodes.end(), [](const auto& Node)
			{ return Node.TypeKey == "pulseforge.material.pbr-output"; });
		if (Output == Graph.Nodes.end()) return std::unexpected("The Material graph has no PBR Output node");
		const auto FindValue = [Output](std::string_view Key) -> std::expected<float, std::string>
		{
			const auto Pin = std::find_if(Output->Pins.begin(), Output->Pins.end(), [Key](const auto& Candidate)
				{ return Candidate.Key == Key; });
			if (Pin == Output->Pins.end() || !std::holds_alternative<double>(Pin->DefaultValue))
				return std::unexpected("The PBR Output " + std::string(Key) + " fallback is missing or has the wrong type");
			const double Value = std::get<double>(Pin->DefaultValue);
			if (!std::isfinite(Value) || Value < 0.0 || Value > 1.0)
				return std::unexpected("The PBR Output " + std::string(Key) + " fallback must be finite and in the range [0, 1]");
			return static_cast<float>(Value);
		};
		auto Metallic = FindValue("metallic");
		if (!Metallic) return std::unexpected(Metallic.error());
		auto Roughness = FindValue("roughness");
		if (!Roughness) return std::unexpected(Roughness.error());
		return EditorMaterialGraphFallbackValues{ *Metallic, *Roughness };
	}

	std::expected<PulseForge::MaterialGraphSource, std::string> FromEditorMaterialGraph(const EditorGraph& Graph)
	{
		const auto Schema = MakeMaterialGraphEditorSchema();
		const auto Diagnostics = ValidateEditorGraph(Graph, Schema);
		if (!Diagnostics.empty()) return std::unexpected(Diagnostics.front().Message);
		auto Source = ToSourceUnchecked(Graph);
		if (!Source) return std::unexpected(Source.error());
		const auto Validation = PulseForge::ValidateMaterialGraphSource(*Source);
		const auto Invalid = std::find_if(Validation.Diagnostics.begin(), Validation.Diagnostics.end(),
			[](const auto& Diagnostic) { return Diagnostic.Kind != PulseForge::MaterialGraphDiagnosticKind::IncompleteAuthoring; });
		if (Invalid != Validation.Diagnostics.end()) return std::unexpected(Invalid->Message);
		return *Source;
	}
}
