#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
	constexpr DWORD DesktopAccess = DESKTOP_CREATEWINDOW | DESKTOP_ENUMERATE | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS;
	constexpr size_t MaximumCommandLineLength = 32766;
	constexpr ULONGLONG ClientDisconnectGraceMilliseconds = 4000;

	class UniqueHandle final
	{
	public:
		UniqueHandle() = default;
		explicit UniqueHandle(HANDLE Value) noexcept : m_Value(Value) {}
		~UniqueHandle() { reset(); }
		UniqueHandle(const UniqueHandle&) = delete;
		UniqueHandle& operator=(const UniqueHandle&) = delete;
		UniqueHandle(UniqueHandle&& Other) noexcept : m_Value(Other.release()) {}
		UniqueHandle& operator=(UniqueHandle&& Other) noexcept
		{
			if (this != &Other) reset(Other.release());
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

	class UniqueDesktop final
	{
	public:
		explicit UniqueDesktop(HDESK Value = nullptr) noexcept : m_Value(Value) {}
		~UniqueDesktop() { if (m_Value) CloseDesktop(m_Value); }
		UniqueDesktop(const UniqueDesktop&) = delete;
		UniqueDesktop& operator=(const UniqueDesktop&) = delete;
		[[nodiscard]] HDESK get() const noexcept { return m_Value; }
		[[nodiscard]] HDESK release() noexcept { return std::exchange(m_Value, nullptr); }
		void reset(HDESK Value = nullptr) noexcept
		{
			if (m_Value) (void)CloseDesktop(m_Value);
			m_Value = Value;
		}
	private:
		HDESK m_Value = nullptr;
	};

	struct ProcessHandles final
	{
		UniqueHandle Job;
		UniqueHandle Process;
		UniqueHandle PrimaryThread;
		DWORD ProcessID = 0;
		DWORD PrimaryThreadID = 0;
	};

	[[nodiscard]] std::wstring Win32ErrorText(std::wstring_view Operation, DWORD Error)
	{
		std::wstring Text(Operation);
		Text.append(L" failed (Windows error ");
		Text.append(std::to_wstring(Error));
		Text.push_back(L')');
		return Text;
	}

	BOOL CALLBACK RequestWindowClose(HWND Window, LPARAM Parameter)
	{
		const DWORD ExpectedProcessID = static_cast<DWORD>(Parameter);
		DWORD WindowProcessID = 0;
		(void)GetWindowThreadProcessId(Window, &WindowProcessID);
		if (WindowProcessID == ExpectedProcessID) (void)PostMessageW(Window, WM_CLOSE, 0, 0);
		return TRUE;
	}

	void RequestPrivateEditorClose(HDESK Desktop, DWORD ProcessID)
	{
		(void)EnumDesktopWindows(Desktop, RequestWindowClose, static_cast<LPARAM>(ProcessID));
	}

	void WriteError(std::wstring_view Text)
	{
		HANDLE ErrorOutput = GetStdHandle(STD_ERROR_HANDLE);
		if (!ErrorOutput || ErrorOutput == INVALID_HANDLE_VALUE) return;
		std::wstring WideLine(Text);
		WideLine.append(L"\r\n");
		const int ByteCount = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, WideLine.data(),
			static_cast<int>(WideLine.size()), nullptr, 0, nullptr, nullptr);
		if (ByteCount <= 0) return;
		std::string Line(static_cast<size_t>(ByteCount), '\0');
		if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, WideLine.data(), static_cast<int>(WideLine.size()),
			Line.data(), ByteCount, nullptr, nullptr) != ByteCount) return;
		const char* Current = Line.data();
		size_t Remaining = Line.size();
		while (Remaining > 0)
		{
			const DWORD Chunk = static_cast<DWORD>((std::min)(Remaining, static_cast<size_t>(MAXDWORD)));
			DWORD Written = 0;
			if (!WriteFile(ErrorOutput, Current, Chunk, &Written, nullptr) || Written == 0) return;
			Current += Written;
			Remaining -= Written;
		}
	}

	[[nodiscard]] std::wstring QuoteArgument(std::wstring_view Argument)
	{
		std::wstring Result;
		Result.push_back(L'"');
		size_t BackslashCount = 0;
		for (const wchar_t Character : Argument)
		{
			if (Character == L'\\')
			{
				++BackslashCount;
				continue;
			}
			if (Character == L'"')
			{
				Result.append(BackslashCount * 2 + 1, L'\\');
				Result.push_back(L'"');
			}
			else
			{
				Result.append(BackslashCount, L'\\');
				Result.push_back(Character);
			}
			BackslashCount = 0;
		}
		Result.append(BackslashCount * 2, L'\\');
		Result.push_back(L'"');
		return Result;
	}

	[[nodiscard]] bool MakeEditorCommandLine(
		const std::filesystem::path& EditorPath,
		const std::filesystem::path& ProjectPath,
		std::wstring_view DesktopName,
		std::wstring& CommandLine)
	{
		CommandLine = QuoteArgument(EditorPath.native());
		CommandLine.append(L" --project ");
		CommandLine.append(QuoteArgument(ProjectPath.native()));
		CommandLine.append(L" --mcp-stdio --require-private-mcp-desktop --private-mcp-desktop-name ");
		CommandLine.append(QuoteArgument(DesktopName));
		return CommandLine.size() <= MaximumCommandLineLength;
	}

	[[nodiscard]] std::wstring NewDesktopName()
	{
		GUID ID{};
		if (FAILED(CoCreateGuid(&ID))) return {};
		wchar_t Buffer[40]{};
		if (StringFromGUID2(ID, Buffer, static_cast<int>(std::size(Buffer))) == 0) return {};
		std::wstring Name = L"CodexSandboxDesktop-";
		for (const wchar_t Character : std::wstring_view(Buffer))
		{
			if (Character == L'\0' || Character == L'{' || Character == L'}' || Character == L'-') continue;
			Name.push_back(Character);
		}
		return Name;
	}

	[[nodiscard]] bool GetUserObjectName(HANDLE Object, std::wstring& Name, DWORD& Error)
	{
		std::array<wchar_t, 512> Buffer{};
		DWORD Required = 0;
		if (!GetUserObjectInformationW(Object, UOI_NAME, Buffer.data(), static_cast<DWORD>(sizeof(Buffer)), &Required))
		{
			Error = GetLastError();
			return false;
		}
		Name = Buffer.data();
		return true;
	}

	[[nodiscard]] bool ReadCommandLinePaths(
		std::filesystem::path& ProjectPath,
		std::filesystem::path& EditorOverride,
		bool& HasEditorOverride)
	{
		int Count = 0;
		LPWSTR* Arguments = CommandLineToArgvW(GetCommandLineW(), &Count);
		if (!Arguments) return false;
		bool HasProject = false;
		bool Valid = true;
		for (int Index = 1; Index < Count; ++Index)
		{
			const std::wstring_view Option(Arguments[Index]);
			if (Option == L"--project" && Index + 1 < Count && !HasProject)
			{
				ProjectPath = Arguments[++Index];
				HasProject = true;
			}
			else if (Option == L"--editor" && Index + 1 < Count && !HasEditorOverride)
			{
				EditorOverride = Arguments[++Index];
				HasEditorOverride = true;
			}
			else Valid = false;
		}
		LocalFree(Arguments);
		return Valid && HasProject && !ProjectPath.empty() &&
			(ProjectPath.extension() == L".pfproj") && (!HasEditorOverride || !EditorOverride.empty());
	}

	[[nodiscard]] bool ResolvePaths(
		std::filesystem::path& EditorPath,
		std::filesystem::path& ProjectPath,
		const std::filesystem::path& EditorOverride,
		bool HasEditorOverride,
		std::wstring& Error)
	{
		std::error_code FileError;
		if (HasEditorOverride) EditorPath = EditorOverride;
		else
		{
			std::array<wchar_t, 32768> Buffer{};
			const DWORD Length = GetModuleFileNameW(nullptr, Buffer.data(), static_cast<DWORD>(Buffer.size()));
			if (Length == 0 || Length >= Buffer.size())
			{
				Error = Win32ErrorText(L"GetModuleFileNameW", GetLastError());
				return false;
			}
			EditorPath = std::filesystem::path(std::wstring_view(Buffer.data(), Length)).parent_path() / L"PulseForgeEditor.exe";
		}
		if (!EditorPath.is_absolute())
		{
			Error = L"The Editor path must be absolute.";
			return false;
		}
		EditorPath = std::filesystem::weakly_canonical(EditorPath, FileError);
		if (FileError || !std::filesystem::is_regular_file(EditorPath, FileError) || FileError)
		{
			Error = L"The PulseForge Editor executable is unavailable.";
			return false;
		}
		if (!ProjectPath.is_absolute())
		{
			Error = L"The selected .pfproj path must be absolute.";
			return false;
		}
		ProjectPath = std::filesystem::weakly_canonical(ProjectPath, FileError);
		if (FileError || !std::filesystem::is_regular_file(ProjectPath, FileError) || FileError ||
			ProjectPath.extension() != L".pfproj")
		{
			Error = L"The selected project must be an existing regular .pfproj file.";
			return false;
		}
		return true;
	}

	[[nodiscard]] bool LaunchEditor(
		const std::filesystem::path& EditorPath,
		const std::filesystem::path& ProjectPath,
		std::wstring& DesktopName,
		UniqueDesktop& Desktop,
		UniqueHandle& ChildInputWrite,
		UniqueHandle& ChildOutputRead,
		UniqueHandle& ChildErrorRead,
		ProcessHandles& Process,
		std::wstring& Error)
	{
		DesktopName = NewDesktopName();
		if (DesktopName.empty())
		{
			Error = L"Could not allocate a unique private desktop name.";
			return false;
		}
		Desktop.reset(CreateDesktopW(DesktopName.c_str(), nullptr, nullptr, 0, DesktopAccess, nullptr));
		if (!Desktop.get())
		{
			Error = Win32ErrorText(L"CreateDesktopW", GetLastError());
			return false;
		}

		UniqueHandle ChildInputRead;
		UniqueHandle ParentInputWrite;
		UniqueHandle ParentOutputRead;
		UniqueHandle ChildOutputWrite;
		UniqueHandle ParentErrorRead;
		UniqueHandle ChildErrorWrite;
		SECURITY_ATTRIBUTES PipeSecurity{};
		PipeSecurity.nLength = sizeof(PipeSecurity);
		PipeSecurity.bInheritHandle = TRUE;
		HANDLE RawRead = nullptr;
		HANDLE RawWrite = nullptr;
		if (!CreatePipe(&RawRead, &RawWrite, &PipeSecurity, 0))
		{
			Error = Win32ErrorText(L"CreatePipe(stdin)", GetLastError());
			return false;
		}
		ChildInputRead.reset(RawRead);
		ParentInputWrite.reset(RawWrite);
		if (!SetHandleInformation(ParentInputWrite.get(), HANDLE_FLAG_INHERIT, 0))
		{
			Error = Win32ErrorText(L"SetHandleInformation(stdin)", GetLastError());
			return false;
		}
		RawRead = nullptr;
		RawWrite = nullptr;
		if (!CreatePipe(&RawRead, &RawWrite, &PipeSecurity, 0))
		{
			Error = Win32ErrorText(L"CreatePipe(stdout)", GetLastError());
			return false;
		}
		ParentOutputRead.reset(RawRead);
		ChildOutputWrite.reset(RawWrite);
		if (!SetHandleInformation(ParentOutputRead.get(), HANDLE_FLAG_INHERIT, 0))
		{
			Error = Win32ErrorText(L"SetHandleInformation(stdout)", GetLastError());
			return false;
		}
		RawRead = nullptr;
		RawWrite = nullptr;
		if (!CreatePipe(&RawRead, &RawWrite, &PipeSecurity, 0))
		{
			Error = Win32ErrorText(L"CreatePipe(stderr)", GetLastError());
			return false;
		}
		ParentErrorRead.reset(RawRead);
		ChildErrorWrite.reset(RawWrite);
		if (!SetHandleInformation(ParentErrorRead.get(), HANDLE_FLAG_INHERIT, 0))
		{
			Error = Win32ErrorText(L"SetHandleInformation(stderr)", GetLastError());
			return false;
		}

		std::wstring CommandLine;
		if (!MakeEditorCommandLine(EditorPath, ProjectPath, DesktopName, CommandLine))
		{
			Error = L"The PulseForge MCP child command line exceeds the Windows process limit.";
			return false;
		}
		std::wstring DesktopPath = L"WinSta0\\" + DesktopName;
		std::vector<HANDLE> InheritedHandles{ ChildInputRead.get(), ChildOutputWrite.get(), ChildErrorWrite.get() };
		SIZE_T AttributeListSize = 0;
		(void)InitializeProcThreadAttributeList(nullptr, 1, 0, &AttributeListSize);
		std::vector<std::byte> AttributeStorage(AttributeListSize);
		auto* AttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(AttributeStorage.data());
		if (!InitializeProcThreadAttributeList(AttributeList, 1, 0, &AttributeListSize))
		{
			Error = Win32ErrorText(L"InitializeProcThreadAttributeList", GetLastError());
			return false;
		}
		const BOOL HandlesAdded = UpdateProcThreadAttribute(AttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
			InheritedHandles.data(), InheritedHandles.size() * sizeof(HANDLE), nullptr, nullptr);
		if (!HandlesAdded)
		{
			const DWORD LastError = GetLastError();
			DeleteProcThreadAttributeList(AttributeList);
			Error = Win32ErrorText(L"UpdateProcThreadAttribute(handle list)", LastError);
			return false;
		}

		STARTUPINFOEXW Startup{};
		Startup.StartupInfo.cb = sizeof(Startup);
		Startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		Startup.StartupInfo.lpDesktop = DesktopPath.data();
		Startup.StartupInfo.hStdInput = ChildInputRead.get();
		Startup.StartupInfo.hStdOutput = ChildOutputWrite.get();
		Startup.StartupInfo.hStdError = ChildErrorWrite.get();
		Startup.lpAttributeList = AttributeList;
		PROCESS_INFORMATION ProcessInfo{};
		UniqueHandle Job(CreateJobObjectW(nullptr, nullptr));
		if (!Job.get())
		{
			const DWORD LastError = GetLastError();
			DeleteProcThreadAttributeList(AttributeList);
			Error = Win32ErrorText(L"CreateJobObjectW", LastError);
			return false;
		}
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION JobLimits{};
		JobLimits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (!SetInformationJobObject(Job.get(), JobObjectExtendedLimitInformation, &JobLimits, sizeof(JobLimits)))
		{
			const DWORD LastError = GetLastError();
			DeleteProcThreadAttributeList(AttributeList);
			Error = Win32ErrorText(L"SetInformationJobObject", LastError);
			return false;
		}
		const BOOL Started = CreateProcessW(EditorPath.c_str(), CommandLine.data(), nullptr, nullptr, TRUE,
			EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, nullptr, EditorPath.parent_path().c_str(),
			&Startup.StartupInfo, &ProcessInfo);
		const DWORD StartError = Started ? ERROR_SUCCESS : GetLastError();
		DeleteProcThreadAttributeList(AttributeList);
		if (!Started)
		{
			Error = Win32ErrorText(L"CreateProcessW(Editor on private desktop)", StartError);
			return false;
		}
		UniqueHandle ChildProcess(ProcessInfo.hProcess);
		UniqueHandle ChildThread(ProcessInfo.hThread);
		if (!AssignProcessToJobObject(Job.get(), ChildProcess.get()))
		{
			const DWORD LastError = GetLastError();
			(void)TerminateProcess(ChildProcess.get(), 1);
			(void)WaitForSingleObject(ChildProcess.get(), 5000);
			Error = Win32ErrorText(L"AssignProcessToJobObject(Editor)", LastError);
			return false;
		}
		const DWORD ResumeResult = ResumeThread(ChildThread.get());
		if (ResumeResult == static_cast<DWORD>(-1))
		{
			const DWORD LastError = GetLastError();
			(void)TerminateProcess(ChildProcess.get(), 1);
			(void)WaitForSingleObject(ChildProcess.get(), 5000);
			Error = Win32ErrorText(L"ResumeThread(Editor)", LastError);
			return false;
		}

		ChildInputRead.reset();
		ChildOutputWrite.reset();
		ChildErrorWrite.reset();
		ChildInputWrite.reset(ParentInputWrite.release());
		ChildOutputRead.reset(ParentOutputRead.release());
		ChildErrorRead.reset(ParentErrorRead.release());
		Process.Job = std::move(Job);
		Process.Process = std::move(ChildProcess);
		Process.PrimaryThread = std::move(ChildThread);
		Process.ProcessID = ProcessInfo.dwProcessId;
		Process.PrimaryThreadID = ProcessInfo.dwThreadId;

		DWORD DesktopError = 0;
		std::wstring ActualDesktopName;
		if (!GetUserObjectName(Desktop.get(), ActualDesktopName, DesktopError) || ActualDesktopName != DesktopName)
		{
			if (DesktopError) Error = Win32ErrorText(L"GetUserObjectInformationW(private desktop)", DesktopError);
			else Error = L"The Editor process did not start on its requested private desktop.";
			TerminateProcess(Process.Process.get(), 1);
			WaitForSingleObject(Process.Process.get(), 5000);
			return false;
		}
		return true;
	}

	[[nodiscard]] bool WriteAll(HANDLE Destination, const std::byte* Data, DWORD Length)
	{
		DWORD Offset = 0;
		while (Offset < Length)
		{
			DWORD Written = 0;
			if (!WriteFile(Destination, Data + Offset, Length - Offset, &Written, nullptr) || Written == 0) return false;
			Offset += Written;
		}
		return true;
	}

	[[nodiscard]] bool ForwardPipeAvailable(
		HANDLE Source,
		HANDLE Destination,
		bool& Closed,
		bool& Forwarded,
		std::wstring_view StreamName,
		std::wstring& Error)
	{
		if (Closed) return true;
		DWORD Available = 0;
		if (!PeekNamedPipe(Source, nullptr, 0, nullptr, &Available, nullptr))
		{
			const DWORD LastError = GetLastError();
			if (LastError == ERROR_BROKEN_PIPE || LastError == ERROR_PIPE_NOT_CONNECTED)
			{
				Closed = true;
				return true;
			}
			Error = Win32ErrorText(StreamName, LastError);
			return false;
		}
		if (Available == 0) return true;
		std::array<std::byte, 16 * 1024> Buffer{};
		const DWORD Requested = (std::min)(Available, static_cast<DWORD>(Buffer.size()));
		DWORD Read = 0;
		if (!ReadFile(Source, Buffer.data(), Requested, &Read, nullptr))
		{
			const DWORD LastError = GetLastError();
			if (LastError == ERROR_BROKEN_PIPE || LastError == ERROR_PIPE_NOT_CONNECTED)
			{
				Closed = true;
				return true;
			}
			Error = Win32ErrorText(StreamName, LastError);
			return false;
		}
		if (Read == 0)
		{
			Closed = true;
			return true;
		}
		if (!WriteAll(Destination, Buffer.data(), Read))
		{
			Error = Win32ErrorText(L"WriteFile(forwarded MCP stream)", GetLastError());
			return false;
		}
		Forwarded = true;
		return true;
	}

	[[nodiscard]] bool ProxySession(
		HANDLE ParentInput,
		HANDLE ParentOutput,
		HANDLE ParentError,
		HDESK EditorDesktop,
		ProcessHandles& Process,
		UniqueHandle& EditorInput,
		UniqueHandle& EditorOutput,
		UniqueHandle& EditorError,
		std::wstring& Error,
		DWORD& ExitCode)
	{
		bool InputClosed = false;
		bool OutputClosed = false;
		bool ErrorClosed = false;
		bool DisconnectTimerStarted = false;
		bool ClientDisconnected = false;
		ULONGLONG DisconnectStart = 0;
		for (;;)
		{
			bool Forwarded = false;
			if (!ForwardPipeAvailable(EditorOutput.get(), ParentOutput, OutputClosed, Forwarded,
				L"PeekNamedPipe(Editor stdout)", Error)) return false;
			if (!ForwardPipeAvailable(EditorError.get(), ParentError, ErrorClosed, Forwarded,
				L"PeekNamedPipe(Editor stderr)", Error)) return false;

			if (!InputClosed)
			{
				bool InputForwarded = false;
				if (!ForwardPipeAvailable(ParentInput, EditorInput.get(), InputClosed, InputForwarded,
					L"PeekNamedPipe(MCP client stdin)", Error)) return false;
				if (InputClosed)
				{
					ClientDisconnected = true;
					EditorInput.reset();
					DisconnectTimerStarted = true;
					DisconnectStart = GetTickCount64();
					RequestPrivateEditorClose(EditorDesktop, Process.ProcessID);
				}
			}

			const DWORD Wait = WaitForSingleObject(Process.Process.get(), 0);
			if (Wait == WAIT_OBJECT_0)
			{
				if (!GetExitCodeProcess(Process.Process.get(), &ExitCode))
				{
					Error = Win32ErrorText(L"GetExitCodeProcess(Editor)", GetLastError());
					return false;
				}
				DWORD AvailableOut = 0;
				DWORD AvailableError = 0;
				const bool OutDrained = OutputClosed || !PeekNamedPipe(EditorOutput.get(), nullptr, 0, nullptr, &AvailableOut, nullptr) ||
					AvailableOut == 0;
				const bool ErrorDrained = ErrorClosed || !PeekNamedPipe(EditorError.get(), nullptr, 0, nullptr, &AvailableError, nullptr) ||
					AvailableError == 0;
				if (OutDrained && ErrorDrained)
				{
					if (DisconnectTimerStarted) ExitCode = 0;
					return true;
				}
			}
			else if (Wait != WAIT_TIMEOUT)
			{
				Error = Win32ErrorText(L"WaitForSingleObject(Editor)", GetLastError());
				return false;
			}
			if (ClientDisconnected && DisconnectTimerStarted && GetTickCount64() - DisconnectStart >= ClientDisconnectGraceMilliseconds &&
				WaitForSingleObject(Process.Process.get(), 0) == WAIT_TIMEOUT)
			{
				WriteError(L"MCP client disconnected; stopping the private Editor process.");
				if (!TerminateProcess(Process.Process.get(), 1))
				{
					Error = Win32ErrorText(L"TerminateProcess(Editor after MCP disconnect)", GetLastError());
					return false;
				}
				WaitForSingleObject(Process.Process.get(), 5000);
			}
			if (!Forwarded) Sleep(2);
		}
	}

	[[nodiscard]] bool RunProxy()
	{
		std::filesystem::path ProjectPath;
		std::filesystem::path EditorOverride;
		bool HasEditorOverride = false;
		if (!ReadCommandLinePaths(ProjectPath, EditorOverride, HasEditorOverride))
		{
			WriteError(L"Usage: PulseForgeMcpPrivateProxy.exe --project <absolute .pfproj> [--editor <absolute PulseForgeEditor.exe>]");
			return false;
		}
		std::filesystem::path EditorPath;
		std::wstring Error;
		if (!ResolvePaths(EditorPath, ProjectPath, EditorOverride, HasEditorOverride, Error))
		{
			WriteError(Error);
			return false;
		}
		HANDLE ParentInput = GetStdHandle(STD_INPUT_HANDLE);
		HANDLE ParentOutput = GetStdHandle(STD_OUTPUT_HANDLE);
		HANDLE ParentError = GetStdHandle(STD_ERROR_HANDLE);
		if (!ParentInput || ParentInput == INVALID_HANDLE_VALUE || GetFileType(ParentInput) != FILE_TYPE_PIPE ||
			!ParentOutput || ParentOutput == INVALID_HANDLE_VALUE || GetFileType(ParentOutput) != FILE_TYPE_PIPE ||
			!ParentError || ParentError == INVALID_HANDLE_VALUE)
		{
			WriteError(L"PulseForge MCP requires redirected client stdin/stdout pipes and an available stderr handle.");
			return false;
		}
		UniqueDesktop Desktop;
		UniqueHandle EditorInput;
		UniqueHandle EditorOutput;
		UniqueHandle EditorError;
		ProcessHandles Process;
		std::wstring DesktopName;
		if (!LaunchEditor(EditorPath, ProjectPath, DesktopName, Desktop, EditorInput, EditorOutput, EditorError, Process, Error))
		{
			WriteError(Error);
			return false;
		}
		const std::wstring Startup = L"Started PulseForge Editor PID " + std::to_wstring(Process.ProcessID) +
			L" with a required private-desktop attestation for " + DesktopName + L".";
		WriteError(Startup);
		DWORD ExitCode = 1;
		if (!ProxySession(ParentInput, ParentOutput, ParentError, Desktop.get(), Process, EditorInput, EditorOutput,
			EditorError, Error, ExitCode))
		{
			WriteError(Error);
			if (WaitForSingleObject(Process.Process.get(), 0) == WAIT_TIMEOUT)
			{
				(void)TerminateProcess(Process.Process.get(), 1);
				(void)WaitForSingleObject(Process.Process.get(), 5000);
			}
			return false;
		}
		return ExitCode == 0;
	}
} // namespace

int wmain(int ArgumentCount, wchar_t**)
{
	(void)ArgumentCount;
	return RunProxy() ? 0 : 1;
}
