#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <objbase.h>

#include <array>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	class Handle final
	{
	public:
		Handle() = default;
		explicit Handle(HANDLE Value) noexcept : m_Value(Value) {}
		~Handle() { if (m_Value && m_Value != INVALID_HANDLE_VALUE) CloseHandle(m_Value); }
		Handle(const Handle&) = delete;
		Handle& operator=(const Handle&) = delete;
		Handle(Handle&& Other) noexcept : m_Value(Other.release()) {}
		Handle& operator=(Handle&& Other) noexcept
		{
			if (this != &Other)
			{
				if (m_Value && m_Value != INVALID_HANDLE_VALUE) CloseHandle(m_Value);
				m_Value = Other.release();
			}
			return *this;
		}
		[[nodiscard]] HANDLE get() const noexcept { return m_Value; }
		[[nodiscard]] HANDLE release() noexcept { return std::exchange(m_Value, nullptr); }
		void reset(HANDLE Value = nullptr) noexcept
		{
			if (m_Value && m_Value != INVALID_HANDLE_VALUE) CloseHandle(m_Value);
			m_Value = Value;
		}
	private:
		HANDLE m_Value = nullptr;
	};

	struct Pipe final
	{
		Handle Read;
		Handle Write;
	};

	class ScopedOwnedDirectory final
	{
	public:
		~ScopedOwnedDirectory()
		{
			if (m_Owned)
			{
				std::error_code Error;
				std::filesystem::remove_all(m_Path, Error);
			}
		}
		[[nodiscard]] bool CreateUnder(const std::filesystem::path& Parent, std::error_code& Error)
		{
			std::filesystem::create_directories(Parent, Error);
			if (Error) return false;
			GUID ID{};
			if (FAILED(CoCreateGuid(&ID)))
			{
				Error = std::make_error_code(std::errc::io_error);
				return false;
			}
			wchar_t Name[40]{};
			if (StringFromGUID2(ID, Name, static_cast<int>(std::size(Name))) == 0)
			{
				Error = std::make_error_code(std::errc::io_error);
				return false;
			}
			m_Path = Parent / (L"run-" + std::wstring(Name));
			if (!std::filesystem::create_directory(m_Path, Error)) return false;
			m_Owned = true;
			return true;
		}
		[[nodiscard]] const std::filesystem::path& Path() const noexcept { return m_Path; }
	private:
		std::filesystem::path m_Path;
		bool m_Owned = false;
	};

	[[nodiscard]] bool CreatePipePair(Pipe& Result, bool ParentWrites)
	{
		SECURITY_ATTRIBUTES Security{};
		Security.nLength = sizeof(Security);
		Security.bInheritHandle = TRUE;
		HANDLE Read = nullptr;
		HANDLE Write = nullptr;
		if (!CreatePipe(&Read, &Write, &Security, 0)) return false;
		Result.Read.reset(Read);
		Result.Write.reset(Write);
		const HANDLE ParentEnd = ParentWrites ? Result.Write.get() : Result.Read.get();
		return SetHandleInformation(ParentEnd, HANDLE_FLAG_INHERIT, 0) != FALSE;
	}

	[[nodiscard]] std::wstring Quote(std::wstring_view Value)
	{
		std::wstring Result = L"\"";
		for (const wchar_t Character : Value)
		{
			if (Character == L'\"') Result.push_back(L'\\');
			Result.push_back(Character);
		}
		Result.push_back(L'\"');
		return Result;
	}

	[[nodiscard]] bool ReadAll(HANDLE Source, std::string& Output)
	{
		std::array<char, 4096> Buffer{};
		for (;;)
		{
			DWORD Read = 0;
			if (!ReadFile(Source, Buffer.data(), static_cast<DWORD>(Buffer.size()), &Read, nullptr))
			{
				if (GetLastError() == ERROR_BROKEN_PIPE) return true;
				return false;
			}
			if (Read == 0) return true;
			if (Output.size() + Read > 64 * 1024) return false;
			Output.append(Buffer.data(), Read);
		}
	}

	[[nodiscard]] std::string_view ReadJsonString(std::string_view Line, std::string_view Property)
	{
		const std::string Key = "\"" + std::string(Property) + "\":\"";
		const size_t Start = Line.find(Key);
		if (Start == std::string_view::npos) return {};
		const size_t ValueStart = Start + Key.size();
		const size_t End = Line.find('"', ValueStart);
		if (End == std::string_view::npos) return {};
		return Line.substr(ValueStart, End - ValueStart);
	}

	[[nodiscard]] bool VerifyResponses(const std::string& Output, const std::string& Diagnostics)
	{
		constexpr std::string_view AttestationMarker = "attestation for ";
		const size_t ExpectedStart = Diagnostics.find(AttestationMarker);
		if (ExpectedStart == std::string::npos) return false;
		const size_t DesktopStart = ExpectedStart + AttestationMarker.size();
		const size_t DesktopEnd = Diagnostics.find_first_of(".\r\n", DesktopStart);
		if (DesktopEnd == std::string::npos || DesktopEnd == DesktopStart) return false;
		const std::string_view ExpectedDesktop(Diagnostics.data() + DesktopStart, DesktopEnd - DesktopStart);
		const std::array<std::string_view, 3> IDs = { "\"id\":1", "\"id\":2", "\"id\":3" };
		for (const std::string_view ID : IDs)
		{
			const size_t Start = Output.find(ID);
			if (Start == std::string::npos) return false;
			const size_t End = Output.find('\n', Start);
			if (End == std::string::npos) return false;
			const std::string_view Line(Output.data() + Start, End - Start);
			if (ReadJsonString(Line, "desktop") != ExpectedDesktop ||
				ReadJsonString(Line, "requestedDesktop") != ExpectedDesktop ||
				Line.find("\"windowDesktopSame\":true") == std::string_view::npos ||
				Line.find("\"pid\":") == std::string_view::npos ||
				Line.find("\"hwnd\":") == std::string_view::npos) return false;
		}
		return true;
	}

	[[nodiscard]] int RunTest(const std::filesystem::path& ProxyPath,
		const std::filesystem::path& PeerPath, const std::filesystem::path& WorkDirectory)
	{
		std::error_code Error;
		ScopedOwnedDirectory TestDirectory;
		if (!TestDirectory.CreateUnder(WorkDirectory, Error))
		{
			std::cerr << "Could not create test directory: " << Error.message() << '\n';
			return 1;
		}
		const std::filesystem::path RunDirectory = TestDirectory.Path();
		const std::filesystem::path ProjectPath = RunDirectory / L"Proxy Fixture.pfproj";
		{
			HANDLE File = CreateFileW(ProjectPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
				FILE_ATTRIBUTE_NORMAL, nullptr);
			if (File == INVALID_HANDLE_VALUE) return 2;
			constexpr char Project[] = "{}\n";
			DWORD Written = 0;
			const BOOL Saved = WriteFile(File, Project, sizeof(Project) - 1, &Written, nullptr);
			CloseHandle(File);
			if (!Saved || Written != sizeof(Project) - 1) return 3;
		}

		Pipe Input;
		Pipe Output;
		Pipe ErrorOutput;
		if (!CreatePipePair(Input, true) || !CreatePipePair(Output, false) || !CreatePipePair(ErrorOutput, false))
		{
			std::cerr << "Could not create MCP client pipes; Windows error " << GetLastError() << '\n';
			return 4;
		}
		std::wstring CommandLine = Quote(ProxyPath.native()) + L" --project " + Quote(ProjectPath.native()) +
			L" --editor " + Quote(PeerPath.native());
		STARTUPINFOW Startup{};
		Startup.cb = sizeof(Startup);
		Startup.dwFlags = STARTF_USESTDHANDLES;
		Startup.hStdInput = Input.Read.get();
		Startup.hStdOutput = Output.Write.get();
		Startup.hStdError = ErrorOutput.Write.get();
		PROCESS_INFORMATION ProcessInfo{};
		if (!CreateProcessW(ProxyPath.c_str(), CommandLine.data(), nullptr, nullptr, TRUE,
			CREATE_UNICODE_ENVIRONMENT, nullptr, RunDirectory.c_str(), &Startup, &ProcessInfo))
		{
			std::cerr << "Could not launch proxy test process; Windows error " << GetLastError() << '\n';
			return 5;
		}
		Handle Process(ProcessInfo.hProcess);
		Handle Thread(ProcessInfo.hThread);
		Input.Read.reset();
		Output.Write.reset();
		ErrorOutput.Write.reset();

		constexpr std::string_view Requests =
			"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\"}\n"
			"{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
			"{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\"}\n";
		DWORD Written = 0;
		if (!WriteFile(Input.Write.get(), Requests.data(), static_cast<DWORD>(Requests.size()), &Written, nullptr) ||
			Written != static_cast<DWORD>(Requests.size())) return 6;
		Input.Write.reset();

		std::string Response;
		std::string Diagnostics;
		if (!ReadAll(Output.Read.get(), Response) || !ReadAll(ErrorOutput.Read.get(), Diagnostics)) return 7;
		const DWORD Wait = WaitForSingleObject(Process.get(), 15000);
		if (Wait != WAIT_OBJECT_0)
		{
			(void)TerminateProcess(Process.get(), 1);
			(void)WaitForSingleObject(Process.get(), 5000);
			std::cerr << "Proxy did not shut down after client EOF. stderr=" << Diagnostics << '\n';
			return 8;
		}
		DWORD ExitCode = 1;
		if (!GetExitCodeProcess(Process.get(), &ExitCode) || ExitCode != 0)
		{
			std::cerr << "Proxy failed (exit " << ExitCode << "). stderr=" << Diagnostics << '\n';
			return 9;
		}
		if (!VerifyResponses(Response, Diagnostics))
		{
			std::cerr << "MCP bytes or private window identity were not forwarded correctly. stdout=" << Response
				<< " stderr=" << Diagnostics << '\n';
			return 10;
		}
		if (Diagnostics.find("Started PulseForge Editor PID ") == std::string::npos ||
			Diagnostics.find("CodexSandboxDesktop-") == std::string::npos)
		{
			std::cerr << "Private startup identity was not reported. stderr=" << Diagnostics << '\n';
			return 11;
		}
		std::cout << "Three MCP requests traversed the proxy. The fixture process and its HWND were verified on a unique private desktop.\n";
		return 0;
	}
}

int wmain(int ArgumentCount, wchar_t** Arguments)
{
	if (ArgumentCount != 4)
	{
		std::cerr << "Expected proxy, fixture peer, and work directory paths.\n";
		return 20;
	}
	return RunTest(Arguments[1], Arguments[2], Arguments[3]);
}
