#pragma once

#include "Assets/MaterialGraphSource.h"
#include "Editor/EditorGraphModel.h"

namespace PulseForgeEditor
{
	[[nodiscard]] EditorGraphSchema MakeMaterialGraphEditorSchema();
	[[nodiscard]] std::expected<EditorGraph, std::string> ToEditorMaterialGraph(
		const PulseForge::MaterialGraphSource& Source);
	[[nodiscard]] std::expected<PulseForge::MaterialGraphSource, std::string> FromEditorMaterialGraph(
		const EditorGraph& Graph);
}
