#include "Core/Utf8.h"

#include <cstddef>
#include <cstdint>

namespace PulseForge
{
	bool IsValidUtf8(std::string_view Text) noexcept
	{
		const auto Continuation = [&Text](std::size_t Index) noexcept
		{
			return Index < Text.size() && (static_cast<std::uint8_t>(Text[Index]) & 0xC0u) == 0x80u;
		};

		for (std::size_t Index = 0; Index < Text.size();)
		{
			const auto First = static_cast<std::uint8_t>(Text[Index]);
			if (First <= 0x7Fu)
			{
				++Index;
				continue;
			}
			if (First >= 0xC2u && First <= 0xDFu)
			{
				if (!Continuation(Index + 1)) return false;
				Index += 2;
				continue;
			}
			if (First >= 0xE0u && First <= 0xEFu)
			{
				if (Index + 2 >= Text.size() || !Continuation(Index + 2)) return false;
				const auto Second = static_cast<std::uint8_t>(Text[Index + 1]);
				if ((First == 0xE0u && (Second < 0xA0u || Second > 0xBFu)) ||
					(First == 0xEDu && (Second < 0x80u || Second > 0x9Fu)) ||
					((First != 0xE0u && First != 0xEDu) && (Second < 0x80u || Second > 0xBFu))) return false;
				Index += 3;
				continue;
			}
			if (First >= 0xF0u && First <= 0xF4u)
			{
				if (Index + 3 >= Text.size() || !Continuation(Index + 2) || !Continuation(Index + 3)) return false;
				const auto Second = static_cast<std::uint8_t>(Text[Index + 1]);
				if ((First == 0xF0u && (Second < 0x90u || Second > 0xBFu)) ||
					(First == 0xF4u && (Second < 0x80u || Second > 0x8Fu)) ||
					((First != 0xF0u && First != 0xF4u) && (Second < 0x80u || Second > 0xBFu))) return false;
				Index += 4;
				continue;
			}
			return false;
		}
		return true;
	}
}
