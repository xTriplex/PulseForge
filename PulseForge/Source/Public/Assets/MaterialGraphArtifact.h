#pragma once

#include "Assets/MaterialGraphSource.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace PulseForge
{
	// Immutable shader/code payload shared by recipe. Material parameters, node attribution, and diagnostics stay
	// on the per-source compile artifact and are never used as shared-code identity.
	struct MaterialGraphCompiledCode final
	{
		std::vector<std::byte> SpirV;
		std::string SemanticRecipe;
		std::string RecipeFingerprint;

		[[nodiscard]] size_t GetRetainedCapacityBytes() const noexcept
		{
			const size_t Maximum = (std::numeric_limits<size_t>::max)();
			const size_t StringCapacity = SemanticRecipe.capacity() + 1;
			const size_t FingerprintCapacity = RecipeFingerprint.capacity() + 1;
			if (StringCapacity < SemanticRecipe.capacity() || FingerprintCapacity < RecipeFingerprint.capacity() ||
				StringCapacity > Maximum - FingerprintCapacity ||
				SpirV.capacity() > Maximum - StringCapacity - FingerprintCapacity ||
				sizeof(MaterialGraphCompiledCode) > Maximum - StringCapacity - FingerprintCapacity - SpirV.capacity())
				return Maximum;
			return sizeof(MaterialGraphCompiledCode) + SpirV.capacity() + StringCapacity + FingerprintCapacity;
		}
	};

	struct MaterialGraphCompiledArtifact final
	{
		struct Parameter final
		{
			UUID ID;
			std::string Name;
			float DefaultValue = 0.0f;
		};

		std::shared_ptr<const MaterialGraphCompiledCode> Code;
		std::string Diagnostics;
		std::vector<UUID> SourceNodes;
		std::vector<Parameter> Parameters;
		uint64_t Generation = 0;

		[[nodiscard]] size_t GetRetainedCapacityBytes() const noexcept
		{
			constexpr size_t Maximum = (std::numeric_limits<size_t>::max)();
			size_t Bytes = sizeof(MaterialGraphCompiledArtifact);
			const auto Add = [&Bytes](size_t Amount)
			{
				if (Amount > (std::numeric_limits<size_t>::max)() - Bytes)
					Bytes = (std::numeric_limits<size_t>::max)();
				else Bytes += Amount;
			};
			if (Code) Add(Code->GetRetainedCapacityBytes());
			if (SourceNodes.capacity() > Maximum / sizeof(UUID)) return Maximum;
			Add(SourceNodes.capacity() * sizeof(UUID));
			if (Parameters.capacity() > Maximum / sizeof(Parameter)) return Maximum;
			Add(Parameters.capacity() * sizeof(Parameter));
			if (Diagnostics.capacity() == Maximum) return Maximum;
			Add(Diagnostics.capacity() + 1);
			for (const Parameter& Value : Parameters)
			{
				if (Value.Name.capacity() == Maximum) return Maximum;
				Add(Value.Name.capacity() + 1);
			}
			return Bytes;
		}
	};

	struct MaterialGraphCompileIdentity final
	{
		std::string RecipeFingerprint;
		std::vector<MaterialGraphCompiledArtifact::Parameter> Parameters;
		std::vector<UUID> SourceNodes;

		[[nodiscard]] size_t GetRetainedCapacityBytes() const noexcept;
	};
}
