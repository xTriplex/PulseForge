#pragma once

#include "Assets/MaterialGraphArtifact.h"
#include "Core/Core.h"

#include <expected>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace PulseForge
{
	struct MaterialGraphCodeRecipeHash final
	{
		using is_transparent = void;
		[[nodiscard]] size_t operator()(std::string_view Value) const noexcept
		{
			return std::hash<std::string_view>{}(Value);
		}
	};

	struct MaterialGraphCompiledCodeCacheLimits final
	{
		size_t MaximumEntries = 32;
		size_t MaximumRetainedCapacityBytes = 64ull * 1024ull * 1024ull;
	};

	struct MaterialGraphCompiledCodeCacheStats final
	{
		// Capacity-accounted payload bytes include code object/vector/string capacities and the owned recipe key.
		// Allocator bookkeeping, unordered-map buckets, process RSS, and device allocations are not measured here.
		size_t Entries = 0;
		size_t RetainedCapacityBytes = 0;
		size_t ActiveLeaseEntries = 0;
		size_t Evictions = 0;
		size_t HighWaterEntries = 0;
		size_t HighWaterRetainedCapacityBytes = 0;
	};

	// Renderer-owner-thread cache for immutable material graph code. Admission is bounded by entry count and
	// capacity-accounted bytes. A cache-owned entry with active renderer leases is not eligible for eviction.
	class PULSEFORGE_API MaterialGraphCompiledCodeCache final
	{
	public:
		explicit MaterialGraphCompiledCodeCache(MaterialGraphCompiledCodeCacheLimits Limits = {});

		[[nodiscard]] std::shared_ptr<const MaterialGraphCompiledCode> Find(std::string_view RecipeFingerprint);
		[[nodiscard]] std::expected<std::shared_ptr<const MaterialGraphCompiledCode>, std::string> Adopt(
			std::shared_ptr<const MaterialGraphCompiledCode> Code);
		[[nodiscard]] MaterialGraphCompiledCodeCacheStats GetStats() const noexcept;
		void Clear() noexcept;

	private:
		struct Entry final
		{
			std::shared_ptr<const MaterialGraphCompiledCode> Code;
			size_t AccountedCapacityBytes = 0;
			uint64_t LastUse = 0;
		};

		[[nodiscard]] bool EvictOneUnused() noexcept;
		MaterialGraphCompiledCodeCacheLimits m_Limits;
		std::unordered_map<std::string, Entry, MaterialGraphCodeRecipeHash, std::equal_to<>> m_Entries;
		MaterialGraphCompiledCodeCacheStats m_Stats;
		uint64_t m_UseSequence = 0;
	};
}
