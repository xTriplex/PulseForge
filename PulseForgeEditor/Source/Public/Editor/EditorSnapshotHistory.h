#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace PulseForgeEditor
{
	template<typename Snapshot>
	class EditorSnapshotHistory final
	{
	public:
		void Reset(const Snapshot& SavedState)
		{
			m_States.assign(1, SavedState);
			m_Cursor = 0;
			m_SavedCursor = 0;
		}

		void Record(const Snapshot& State, size_t MaximumStates = 129)
		{
			static_assert(std::is_nothrow_move_constructible_v<Snapshot> && std::is_nothrow_move_assignable_v<Snapshot>,
				"Snapshot history requires non-throwing moves after capacity is prepared");
			if (m_States.empty())
			{
				Reset(State);
				return;
			}

			Snapshot Candidate(State);
			m_States.reserve(m_Cursor + 2);
			if (m_Cursor + 1 < m_States.size())
			{
				m_States.resize(m_Cursor + 1);
			}
			m_States.push_back(std::move(Candidate));
			if (m_SavedCursor && *m_SavedCursor > m_Cursor) m_SavedCursor.reset();
			m_Cursor = m_States.size() - 1;
			const size_t StateLimit = (std::max)(MaximumStates, size_t{ 1 });
			while (m_States.size() > StateLimit)
			{
				m_States.erase(m_States.begin());
				--m_Cursor;
				if (m_SavedCursor)
				{
					if (*m_SavedCursor == 0) m_SavedCursor.reset();
					else --*m_SavedCursor;
				}
			}
		}

		[[nodiscard]] bool RecordSequence(std::span<const Snapshot> States, size_t MaximumStates = 129)
		{
			if (States.empty()) return true;
			try
			{
				EditorSnapshotHistory Next = *this;
				for (const Snapshot& State : States) Next.Record(State, MaximumStates);
				*this = std::move(Next);
				return true;
			}
			catch (const std::bad_alloc&)
			{
				return false;
			}
		}

		template<typename Estimate>
		[[nodiscard]] bool RecordBounded(const Snapshot& State, size_t MaximumStates, size_t MaximumBytes,
			size_t MaximumPreparationBytes, Estimate&& EstimateSnapshot)
		{
			return RecordBoundedSequence(std::span<const Snapshot>(&State, 1), MaximumStates, MaximumBytes,
				MaximumPreparationBytes, std::forward<Estimate>(EstimateSnapshot));
		}

		template<typename Estimate>
		[[nodiscard]] bool RecordBoundedSequence(std::span<const Snapshot> States, size_t MaximumStates,
			size_t MaximumBytes, size_t MaximumPreparationBytes, Estimate&& EstimateSnapshot)
		{
			if (States.empty()) return true;
			if (m_States.empty() || States.size() >= MaximumStates) return false;
			try
			{
				const size_t ExistingBytes = GetRetainedBytes(EstimateSnapshot);
				size_t InputBytes = 0;
				for (const Snapshot& State : States)
					if (!AddBytes(InputBytes, EstimateSnapshot(State))) return false;
				if (ExistingBytes > MaximumPreparationBytes ||
					InputBytes > MaximumPreparationBytes - ExistingBytes) return false;

				const size_t RequiredStateCount = States.size() + 1;
				const size_t StateStorageBytes = RequiredStateCount >
					(std::numeric_limits<size_t>::max)() / sizeof(Snapshot)
					? (std::numeric_limits<size_t>::max)() : RequiredStateCount * sizeof(Snapshot);
				size_t RequiredBytes = StateStorageBytes;
				if (!AddBytes(RequiredBytes, EstimateSnapshot(m_States[m_Cursor])) ||
					!AddBytes(RequiredBytes, InputBytes) || RequiredBytes > MaximumBytes) return false;

				// Keep every state in the submitted route. Only older history before the
				// current baseline may be pruned to admit the complete sequence.
				size_t RetainedStart = m_Cursor;
				size_t RetainedCount = RequiredStateCount;
				while (RetainedStart > 0 && RetainedCount < MaximumStates)
				{
					size_t PreviousBytes = sizeof(Snapshot);
					if (!AddBytes(PreviousBytes, EstimateSnapshot(m_States[RetainedStart - 1]))) return false;
					if (PreviousBytes > MaximumBytes - RequiredBytes) break;
					RequiredBytes += PreviousBytes;
					--RetainedStart;
					++RetainedCount;
				}

				EditorSnapshotHistory Next;
				Next.m_States.reserve(RetainedCount);
				for (size_t Index = RetainedStart; Index <= m_Cursor; ++Index)
					Next.m_States.push_back(m_States[Index]);
				for (const Snapshot& State : States) Next.m_States.push_back(State);
				Next.m_Cursor = Next.m_States.size() - 1;
				if (m_SavedCursor && *m_SavedCursor >= RetainedStart && *m_SavedCursor <= m_Cursor)
					Next.m_SavedCursor = *m_SavedCursor - RetainedStart;
				else Next.m_SavedCursor.reset();

				const size_t StagedBytes = Next.GetRetainedBytes(EstimateSnapshot);
				const size_t PreparationBytes = MaximumPreparationBytes - ExistingBytes - InputBytes;
				if (StagedBytes > MaximumBytes || StagedBytes > PreparationBytes) return false;
				*this = std::move(Next);
				return true;
			}
			catch (const std::bad_alloc&)
			{
				return false;
			}
		}

		[[nodiscard]] bool Undo() noexcept
		{
			if (!CanUndo())
				return false;
			--m_Cursor;
			return true;
		}

		[[nodiscard]] bool Redo() noexcept
		{
			if (!CanRedo())
				return false;
			++m_Cursor;
			return true;
		}

		void MarkSaved() noexcept { m_SavedCursor = m_Cursor; }

		[[nodiscard]] bool IsEmpty() const noexcept { return m_States.empty(); }
		[[nodiscard]] bool CanUndo() const noexcept { return !m_States.empty() && m_Cursor > 0; }
		[[nodiscard]] bool CanRedo() const noexcept { return m_Cursor + 1 < m_States.size(); }
		[[nodiscard]] bool IsDirty() const noexcept
		{
			return !m_SavedCursor || m_Cursor != *m_SavedCursor;
		}
		[[nodiscard]] size_t GetCursor() const noexcept { return m_Cursor; }
		[[nodiscard]] size_t GetStateCount() const noexcept { return m_States.size(); }
		[[nodiscard]] const Snapshot& GetCurrent() const { return m_States.at(m_Cursor); }

		template<typename Estimate>
		[[nodiscard]] size_t GetRetainedBytes(Estimate&& EstimateSnapshot) const
		{
			size_t Total = 0;
			if (m_States.capacity() > (std::numeric_limits<size_t>::max)() / sizeof(Snapshot))
				return (std::numeric_limits<size_t>::max)();
			Total = m_States.capacity() * sizeof(Snapshot);
			for (const Snapshot& State : m_States)
				if (!AddBytes(Total, EstimateSnapshot(State))) return (std::numeric_limits<size_t>::max)();
			return Total;
		}

	private:
		static bool AddBytes(size_t& Total, size_t Amount) noexcept
		{
			if (Amount > (std::numeric_limits<size_t>::max)() - Total) return false;
			Total += Amount;
			return true;
		}

		std::vector<Snapshot> m_States;
		size_t m_Cursor = 0;
		std::optional<size_t> m_SavedCursor = 0;
	};
}
