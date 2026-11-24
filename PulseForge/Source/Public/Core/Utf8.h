#pragma once

#include "Core/Core.h"

#include <string_view>

namespace PulseForge
{
	// Validates Unicode scalar encodings only. Callers retain their own size, NUL, path, and schema policies.
	[[nodiscard]] PULSEFORGE_API bool IsValidUtf8(std::string_view Text) noexcept;
}
