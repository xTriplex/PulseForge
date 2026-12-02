#include "Core/PlatformServices.h"
#include "Core/Platform/LogSink.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <Objbase.h>
#include <ShlObj.h>

#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace PulseForge::Platform
{
	namespace Detail
	{
		std::shared_ptr<spdlog::sinks::sink> CreateLogSink(bool LogToStandardError)
		{
			if (LogToStandardError) return std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
			const HANDLE StandardOutput = GetStdHandle(STD_OUTPUT_HANDLE);
			if (GetConsoleWindow() || (StandardOutput && StandardOutput != INVALID_HANDLE_VALUE))
				return std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
			return std::make_shared<spdlog::sinks::msvc_sink_mt>(false);
		}
	} // namespace Detail

	namespace
	{
		struct KnownFolderDeleter
		{
			void operator()(wchar_t* Path) const noexcept
			{
				if (Path) CoTaskMemFree(Path);
			}
		};
	} // namespace

	PathResult GetExecutablePath()
	{
		constexpr DWORD MaximumPathLength = 32768;
		std::vector<wchar_t> Buffer(512);
		while (Buffer.size() <= MaximumPathLength)
		{
			SetLastError(ERROR_SUCCESS);
			const DWORD Length = GetModuleFileNameW(nullptr, Buffer.data(), static_cast<DWORD>(Buffer.size()));
			if (Length == 0)
				return std::unexpected(
					PathError{ "Windows could not locate the current executable (error " + std::to_string(GetLastError()) + ")" });
			if (Length < Buffer.size() - 1) return std::filesystem::path(std::wstring(Buffer.data(), Length));
			if (Buffer.size() == MaximumPathLength) break;
			Buffer.resize((std::min)(Buffer.size() * 2, static_cast<size_t>(MaximumPathLength)));
		}

		return std::unexpected(PathError{ "The current executable path exceeds the Windows path limit" });
	}

	PathResult GetResourceDirectory()
	{
		auto ExecutablePath = GetExecutablePath();
		if (!ExecutablePath) return std::unexpected(ExecutablePath.error());

		const std::filesystem::path ResourceDirectory = ExecutablePath->parent_path();
		std::error_code Error;
		if (ResourceDirectory.empty() || !std::filesystem::is_directory(ResourceDirectory, Error) || Error)
			return std::unexpected(PathError{ "Could not resolve the executable's resource directory" });
		return ResourceDirectory;
	}

	PathResult GetUserDataDirectory()
	{
		constexpr DWORD MaximumPathLength = 32768;
		const DWORD OverrideLength = GetEnvironmentVariableW(L"PULSEFORGE_USER_DATA_DIR", nullptr, 0);
		if (OverrideLength > 0)
		{
			if (OverrideLength > MaximumPathLength)
				return std::unexpected(PathError{ "PULSEFORGE_USER_DATA_DIR exceeds the Windows path limit" });
			std::vector<wchar_t> Override(OverrideLength);
			const DWORD Written = GetEnvironmentVariableW(L"PULSEFORGE_USER_DATA_DIR", Override.data(), OverrideLength);
			if (Written == 0 || Written >= OverrideLength)
				return std::unexpected(PathError{ "Could not read PULSEFORGE_USER_DATA_DIR" });
			const std::filesystem::path Directory(std::wstring(Override.data(), Written));
			if (!Directory.is_absolute())
				return std::unexpected(PathError{ "PULSEFORGE_USER_DATA_DIR must be an absolute path" });
			return Directory;
		}

		PWSTR RawPath = nullptr;
		const HRESULT Result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &RawPath);
		std::unique_ptr<wchar_t, KnownFolderDeleter> Path(RawPath);
		if (FAILED(Result) || !Path)
			return std::unexpected(PathError{ "Windows could not resolve the user's Local AppData directory (HRESULT " +
											  std::to_string(static_cast<unsigned long>(Result)) + ")" });

		return std::filesystem::path(Path.get());
	}

	std::filesystem::path MakePathLongPathCompatible(const std::filesystem::path& Path)
	{
		if (Path.empty() || !Path.is_absolute()) return Path;
		std::filesystem::path Preferred = Path;
		Preferred.make_preferred();
		const std::wstring Value = Preferred.native();
		if (Value.starts_with(L"\\\\?\\") || Value.starts_with(L"\\\\.\\")) return Preferred;
		if (Value.starts_with(L"\\\\")) return std::filesystem::path(L"\\\\?\\UNC\\" + Value.substr(2));
		return std::filesystem::path(L"\\\\?\\" + Value);
	}

	std::filesystem::path MakePathDisplayable(const std::filesystem::path& Path)
	{
		const std::wstring Value = Path.native();
		if (Value.starts_with(L"\\\\?\\UNC\\")) return std::filesystem::path(L"\\\\" + Value.substr(8));
		if (Value.starts_with(L"\\\\?\\")) return std::filesystem::path(Value.substr(4));
		return Path;
	}

	std::expected<void, PathError> ReplaceFileAtomically(
		const std::filesystem::path& TemporaryPath,
		const std::filesystem::path& DestinationPath)
	{
		return PublishFileAtomically(TemporaryPath, DestinationPath, true);
	}

	std::expected<void, PathError> PublishFileAtomically(
		const std::filesystem::path& TemporaryPath,
		const std::filesystem::path& DestinationPath,
		bool ReplaceExisting)
	{
		const DWORD Flags = MOVEFILE_WRITE_THROUGH | (ReplaceExisting ? MOVEFILE_REPLACE_EXISTING : 0);
		const std::filesystem::path IoTemporaryPath = MakePathLongPathCompatible(TemporaryPath);
		const std::filesystem::path IoDestinationPath = MakePathLongPathCompatible(DestinationPath);
		if (!MoveFileExW(IoTemporaryPath.c_str(), IoDestinationPath.c_str(), Flags))
			return std::unexpected(PathError{ "Windows could not publish the temporary file (error " +
				std::to_string(GetLastError()) + ")" });
		return {};
	}

	void DebugBreak() noexcept
	{
		::DebugBreak();
	}
} // namespace PulseForge::Platform
