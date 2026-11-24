#include "Core/OwnedTemporaryFile.h"

#include "Core/PlatformServices.h"
#include "Scene/UUID.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#define NOMINMAX
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace PulseForge
{
	OwnedTemporaryFile::OwnedTemporaryFile(
		std::filesystem::path Path, intptr_t NativeHandle, uint64_t Device, uint64_t Inode) noexcept
		: m_Path(std::move(Path)), m_NativeHandle(NativeHandle), m_Device(Device), m_Inode(Inode), m_OwnsPath(true)
	{
	}

	OwnedTemporaryFile::OwnedTemporaryFile(OwnedTemporaryFile&& Other) noexcept
		: m_Path(std::move(Other.m_Path)), m_NativeHandle(std::exchange(Other.m_NativeHandle, -1)),
		  m_Device(Other.m_Device), m_Inode(Other.m_Inode), m_OwnsPath(std::exchange(Other.m_OwnsPath, false)),
		  m_Flushed(Other.m_Flushed)
	{
	}

	OwnedTemporaryFile& OwnedTemporaryFile::operator=(OwnedTemporaryFile&& Other) noexcept
	{
		if (this == &Other) return *this;
		Reset();
		m_Path = std::move(Other.m_Path);
		m_NativeHandle = std::exchange(Other.m_NativeHandle, -1);
		m_Device = Other.m_Device;
		m_Inode = Other.m_Inode;
		m_OwnsPath = std::exchange(Other.m_OwnsPath, false);
		m_Flushed = Other.m_Flushed;
		return *this;
	}

	OwnedTemporaryFile::~OwnedTemporaryFile() noexcept
	{
		Reset();
	}

	std::expected<OwnedTemporaryFile, std::string> OwnedTemporaryFile::CreateInDirectory(
		const std::filesystem::path& Directory, std::string_view Prefix, std::string_view Suffix, size_t CollisionAttempts)
	{
		if (Prefix.empty() || CollisionAttempts == 0)
			return std::unexpected("Temporary file prefix and collision attempts must be valid");

		for (size_t Attempt = 0; Attempt < CollisionAttempts; ++Attempt)
		{
			auto ID = UUID::Generate();
			if (!ID) return std::unexpected("Could not generate a temporary file identity: " + ID.error().Message);
			const std::filesystem::path Path = Directory / std::filesystem::u8path(
				std::string(Prefix) + ID->ToString() + std::string(Suffix));
			auto Created = CreateExact(Path);
			if (Created) return std::move(Created);
			if (Created.error() != "already exists") return std::unexpected(Created.error());
		}
		return std::unexpected("Could not find an unused temporary filename after " + std::to_string(CollisionAttempts) + " attempts");
	}

	std::expected<OwnedTemporaryFile, std::string> OwnedTemporaryFile::CreateExact(const std::filesystem::path& Path)
	{
		if (Path.empty()) return std::unexpected("Temporary file path is empty");
#if defined(_WIN32)
		HANDLE Handle = CreateFileW(Path.c_str(), GENERIC_WRITE | DELETE,
			FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
		if (Handle == INVALID_HANDLE_VALUE)
		{
			const DWORD Code = GetLastError();
			if (Code == ERROR_FILE_EXISTS || Code == ERROR_ALREADY_EXISTS) return std::unexpected("already exists");
			return std::unexpected("Could not exclusively create temporary file: " +
				std::error_code(static_cast<int>(Code), std::system_category()).message());
		}
		return OwnedTemporaryFile(Path, reinterpret_cast<intptr_t>(Handle), 0, 0);
#else
		const int Descriptor = open(Path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (Descriptor < 0)
		{
			const int Code = errno;
			if (Code == EEXIST) return std::unexpected("already exists");
			return std::unexpected("Could not exclusively create temporary file: " +
				std::error_code(Code, std::generic_category()).message());
		}
		struct stat Created{};
		if (fstat(Descriptor, &Created) != 0)
		{
			const std::string Message = "Could not identify owned temporary file: " +
				std::error_code(errno, std::generic_category()).message();
			(void)close(Descriptor);
			// Without an inode identity, cleanup cannot prove the path still names our file.
			return std::unexpected(Message);
		}
		return OwnedTemporaryFile(Path, Descriptor, static_cast<uint64_t>(Created.st_dev), static_cast<uint64_t>(Created.st_ino));
#endif
	}

	std::expected<void, std::string> OwnedTemporaryFile::WriteAndFlush(std::string_view Bytes)
	{
		if (!m_OwnsPath || m_NativeHandle < 0 || m_Flushed)
			return std::unexpected("Temporary file is not writable or has already been flushed");
#if defined(_WIN32)
		HANDLE Handle = reinterpret_cast<HANDLE>(m_NativeHandle);
		const auto Write = [Handle](std::string_view Remaining) -> std::expected<size_t, std::string>
		{
			const DWORD Chunk = static_cast<DWORD>((std::min)(Remaining.size(),
				static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
			DWORD Written = 0;
			if (!WriteFile(Handle, Remaining.data(), Chunk, &Written, nullptr))
				return std::unexpected("Could not write the temporary file: " +
					std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
			return static_cast<size_t>(Written);
		};
		const auto Flush = [Handle]() -> std::expected<void, std::string>
		{
			if (!FlushFileBuffers(Handle))
				return std::unexpected("Could not flush temporary file: " +
					std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
			return {};
		};
		if (auto Result = Detail::WriteCompleteAndFlush(Bytes, Write, Flush); !Result) return Result;
#else
		const int Descriptor = static_cast<int>(m_NativeHandle);
		const auto Write = [Descriptor](std::string_view Remaining) -> std::expected<size_t, std::string>
		{
			for (;;)
			{
				const ssize_t Written = write(Descriptor, Remaining.data(), Remaining.size());
				if (Written < 0 && errno == EINTR) continue;
				if (Written < 0)
					return std::unexpected("Could not write the complete temporary file: " +
						std::error_code(errno, std::generic_category()).message());
				return static_cast<size_t>(Written);
			}
		};
		const auto Flush = [Descriptor]() -> std::expected<void, std::string>
		{
			if (fsync(Descriptor) != 0)
				return std::unexpected("Could not flush temporary file: " +
					std::error_code(errno, std::generic_category()).message());
			return {};
		};
		if (auto Result = Detail::WriteCompleteAndFlush(Bytes, Write, Flush); !Result) return Result;
#endif
		m_Flushed = true;
		return {};
	}

	std::expected<void, std::string> OwnedTemporaryFile::Publish(
		const std::filesystem::path& Destination, TemporaryFilePublishMode Mode)
	{
		if (!m_OwnsPath || !m_Flushed || Destination.empty())
			return std::unexpected("Temporary file must be written and flushed before publication");
		auto Result = Platform::PublishFileAtomically(m_Path, Destination, Mode == TemporaryFilePublishMode::ReplaceExisting);
		if (!Result) return std::unexpected(Result.error().Message);
		m_OwnsPath = false;
		if (m_NativeHandle >= 0)
		{
#if defined(_WIN32)
			(void)CloseHandle(reinterpret_cast<HANDLE>(m_NativeHandle));
#else
			(void)close(static_cast<int>(m_NativeHandle));
#endif
			m_NativeHandle = -1;
		}
		return {};
	}

	void OwnedTemporaryFile::Reset() noexcept
	{
#if defined(_WIN32)
		if (m_NativeHandle >= 0)
		{
			HANDLE Handle = reinterpret_cast<HANDLE>(m_NativeHandle);
			if (m_OwnsPath)
			{
				FILE_DISPOSITION_INFO DeleteFile{};
				DeleteFile.DeleteFile = TRUE;
				(void)SetFileInformationByHandle(Handle, FileDispositionInfo, &DeleteFile, sizeof(DeleteFile));
			}
			(void)CloseHandle(Handle);
		}
#else
		if (m_OwnsPath && !m_Path.empty())
		{
			struct stat Current{};
			if (fstatat(AT_FDCWD, m_Path.c_str(), &Current, AT_SYMLINK_NOFOLLOW) == 0 &&
				static_cast<uint64_t>(Current.st_dev) == m_Device && static_cast<uint64_t>(Current.st_ino) == m_Inode)
				(void)unlink(m_Path.c_str());
		}
		if (m_NativeHandle >= 0) (void)close(static_cast<int>(m_NativeHandle));
#endif
		m_NativeHandle = -1;
		m_OwnsPath = false;
	}
} // namespace PulseForge
