#pragma once

#include "Assets/MaterialAsset.h"
#include "Assets/MaterialGraphSource.h"
#include "Editor/EditorGraphModel.h"

namespace PulseForgeEditor
{
	struct EditorMaterialGraphFallbackValues final
	{
		float MetallicFactor = 0.0f;
		float RoughnessFactor = 1.0f;
		friend bool operator==(const EditorMaterialGraphFallbackValues&, const EditorMaterialGraphFallbackValues&) = default;
	};

	[[nodiscard]] EditorGraphSchema MakeMaterialGraphEditorSchema();
	[[nodiscard]] std::expected<EditorGraph, std::string> ToEditorMaterialGraph(
		const PulseForge::MaterialGraphSource& Source);
	[[nodiscard]] std::expected<EditorGraph, std::string> ToEditorMaterialGraph(
		const PulseForge::MaterialGraphSource& Source, EditorMaterialGraphFallbackValues Fallbacks);
	[[nodiscard]] std::expected<EditorGraph, std::string> ToEditorMaterialGraph(
		const PulseForge::MaterialAssetDesc& Material);
	[[nodiscard]] std::expected<EditorMaterialGraphFallbackValues, std::string> GetEditorMaterialGraphFallbackValues(
		const EditorGraph& Graph);
	[[nodiscard]] std::expected<PulseForge::MaterialGraphSource, std::string> FromEditorMaterialGraph(
		const EditorGraph& Graph);
}
