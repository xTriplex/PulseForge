#pragma once

#include "Core/Core.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace PulseForge
{
	namespace Detail
	{
		template <typename Writer, typename Flusher>
		[[nodiscard]] std::expected<void, std::string> WriteCompleteAndFlush(
			std::string_view Bytes, Writer&& Write, Flusher&& Flush)
		{
			size_t Offset = 0;
			while (Offset < Bytes.size())
			{
				auto Written = std::invoke(Write, Bytes.substr(Offset));
				if (!Written) return std::unexpected(std::move(Written.error()));
				if (*Written == 0 || *Written > Bytes.size() - Offset)
					return std::unexpected("Temporary file writer returned an invalid byte count");
				Offset += *Written;
			}
			return std::invoke(std::forward<Flusher>(Flush));
		}
	}

	enum class TemporaryFilePublishMode : uint8_t
	{
		ReplaceExisting,
		CreateOnly
	};

	// Owns one exclusively-created temporary file. Destruction removes only the file this instance created.
	class PULSEFORGE_API OwnedTemporaryFile final
	{
	public:
		OwnedTemporaryFile(const OwnedTemporaryFile&) = delete;
		OwnedTemporaryFile& operator=(const OwnedTemporaryFile&) = delete;
		OwnedTemporaryFile(OwnedTemporaryFile&& Other) noexcept;
		OwnedTemporaryFile& operator=(OwnedTemporaryFile&& Other) noexcept;
		~OwnedTemporaryFile() noexcept;

		[[nodiscard]] static std::expected<OwnedTemporaryFile, std::string> CreateInDirectory(
			const std::filesystem::path& Directory,
			std::string_view Prefix,
			std::string_view Suffix = ".tmp",
			size_t CollisionAttempts = 8);
		[[nodiscard]] static std::expected<OwnedTemporaryFile, std::string> CreateExact(
			const std::filesystem::path& Path);

		[[nodiscard]] const std::filesystem::path& GetPath() const noexcept { return m_Path; }
		[[nodiscard]] std::expected<void, std::string> WriteAndFlush(std::string_view Bytes);
		[[nodiscard]] std::expected<void, std::string> Publish(
			const std::filesystem::path& Destination,
			TemporaryFilePublishMode Mode = TemporaryFilePublishMode::ReplaceExisting);

	private:
		OwnedTemporaryFile(std::filesystem::path Path, intptr_t NativeHandle,
			uint64_t Device, uint64_t Inode) noexcept;
		void Reset() noexcept;

		std::filesystem::path m_Path;
		intptr_t m_NativeHandle = -1;
		uint64_t m_Device = 0;
		uint64_t m_Inode = 0;
		bool m_OwnsPath = false;
		bool m_Flushed = false;
	};
} // namespace PulseForge
