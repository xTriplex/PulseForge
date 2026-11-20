#include "Assets/MaterialGraphCompiledCodeCache.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace PulseForge
{
	MaterialGraphCompiledCodeCache::MaterialGraphCompiledCodeCache(MaterialGraphCompiledCodeCacheLimits Limits)
		: m_Limits(Limits)
	{
	}

	std::shared_ptr<const MaterialGraphCompiledCode> MaterialGraphCompiledCodeCache::Find(std::string_view RecipeFingerprint)
	{
		const auto Found = m_Entries.find(RecipeFingerprint);
		if (Found == m_Entries.end()) return {};
		Found->second.LastUse = ++m_UseSequence;
		return Found->second.Code;
	}

	std::expected<std::shared_ptr<const MaterialGraphCompiledCode>, std::string> MaterialGraphCompiledCodeCache::Adopt(
		std::shared_ptr<const MaterialGraphCompiledCode> Code)
	{
		if (!Code || Code->RecipeFingerprint.empty())
			return std::unexpected("Compiled material code has no recipe identity");
		if (auto Existing = Find(Code->RecipeFingerprint)) return Existing;

		constexpr size_t Maximum = (std::numeric_limits<size_t>::max)();
		const size_t CodeCapacity = Code->GetRetainedCapacityBytes();
		const size_t KeyCapacity = Code->RecipeFingerprint.capacity() + 1;
		if (CodeCapacity == Maximum || KeyCapacity < Code->RecipeFingerprint.capacity() ||
			CodeCapacity > Maximum - KeyCapacity)
			return std::unexpected("Compiled material code retained-capacity accounting overflowed");
		const size_t AccountedCapacity = CodeCapacity + KeyCapacity;
		if (AccountedCapacity > m_Limits.MaximumRetainedCapacityBytes || m_Limits.MaximumEntries == 0)
			return std::unexpected("Compiled material code exceeds the renderer cache admission limit");
		std::string Key;
		try
		{
			Key = Code->RecipeFingerprint;
		}
		catch (const std::bad_alloc&)
		{
			return std::unexpected("Material code cache could not allocate its recipe key");
		}
		const std::string_view RecipeFingerprint = Code->RecipeFingerprint;

		while (m_Entries.size() >= m_Limits.MaximumEntries ||
			m_Stats.RetainedCapacityBytes > m_Limits.MaximumRetainedCapacityBytes - AccountedCapacity)
		{
			if (!EvictOneUnused())
				return std::unexpected("Renderer material code cache is full and all retained entries are leased");
		}

		try
		{
			auto [Inserted, WasInserted] = m_Entries.emplace(
				std::move(Key), Entry{ std::move(Code), AccountedCapacity, ++m_UseSequence });
			if (!WasInserted) return Inserted->second.Code;
		}
		catch (const std::bad_alloc&)
		{
			return std::unexpected("Material code cache could not allocate a retained entry");
		}
		m_Stats.Entries = m_Entries.size();
		m_Stats.RetainedCapacityBytes += AccountedCapacity;
		m_Stats.HighWaterEntries = (std::max)(m_Stats.HighWaterEntries, m_Stats.Entries);
		m_Stats.HighWaterRetainedCapacityBytes =
			(std::max)(m_Stats.HighWaterRetainedCapacityBytes, m_Stats.RetainedCapacityBytes);
		return m_Entries.find(RecipeFingerprint)->second.Code;
	}

	bool MaterialGraphCompiledCodeCache::EvictOneUnused() noexcept
	{
		auto Candidate = m_Entries.end();
		for (auto It = m_Entries.begin(); It != m_Entries.end(); ++It)
			if (It->second.Code.use_count() == 1 &&
				(Candidate == m_Entries.end() || It->second.LastUse < Candidate->second.LastUse))
				Candidate = It;
		if (Candidate == m_Entries.end()) return false;
		m_Stats.RetainedCapacityBytes -= Candidate->second.AccountedCapacityBytes;
		m_Entries.erase(Candidate);
		m_Stats.Entries = m_Entries.size();
		++m_Stats.Evictions;
		return true;
	}

	MaterialGraphCompiledCodeCacheStats MaterialGraphCompiledCodeCache::GetStats() const noexcept
	{
		MaterialGraphCompiledCodeCacheStats Stats = m_Stats;
		Stats.Entries = m_Entries.size();
		Stats.ActiveLeaseEntries = 0;
		for (const auto& [Key, Entry] : m_Entries)
		{
			(void)Key;
			if (Entry.Code.use_count() > 1) ++Stats.ActiveLeaseEntries;
		}
		return Stats;
	}

	void MaterialGraphCompiledCodeCache::Clear() noexcept
	{
		m_Entries.clear();
		m_Stats.Entries = 0;
		m_Stats.RetainedCapacityBytes = 0;
	}
}
