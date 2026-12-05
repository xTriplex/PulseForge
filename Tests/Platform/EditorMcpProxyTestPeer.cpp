#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <shellapi.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace
{
	LRESULT CALLBACK TestWindowProcedure(HWND Window, UINT Message, WPARAM WParam, LPARAM LParam)
	{
		return DefWindowProcW(Window, Message, WParam, LParam);
	}

	[[nodiscard]] bool GetDesktopName(std::wstring& Name)
	{
		const HDESK Desktop = GetThreadDesktop(GetCurrentThreadId());
		if (!Desktop) return false;
		std::array<wchar_t, 512> Buffer{};
		DWORD Required = 0;
		if (!GetUserObjectInformationW(Desktop, UOI_NAME, Buffer.data(), static_cast<DWORD>(sizeof(Buffer)), &Required))
			return false;
		Name = Buffer.data();
		return true;
	}

	[[nodiscard]] bool HasMcpArguments(std::wstring& ExpectedDesktopName)
	{
		int Count = 0;
		LPWSTR* Arguments = CommandLineToArgvW(GetCommandLineW(), &Count);
		if (!Arguments) return false;
		bool HasProject = false;
		bool HasMcpStdio = false;
		bool RequiresPrivateDesktop = false;
		for (int Index = 1; Index < Count; ++Index)
		{
			if (std::wstring_view(Arguments[Index]) == L"--project" && Index + 1 < Count)
			{
				HasProject = true;
				++Index;
			}
			else if (std::wstring_view(Arguments[Index]) == L"--mcp-stdio") HasMcpStdio = true;
			else if (std::wstring_view(Arguments[Index]) == L"--require-private-mcp-desktop") RequiresPrivateDesktop = true;
			else if (std::wstring_view(Arguments[Index]) == L"--private-mcp-desktop-name" && Index + 1 < Count)
				ExpectedDesktopName = Arguments[++Index];
		}
		LocalFree(Arguments);
		return HasProject && HasMcpStdio && RequiresPrivateDesktop && !ExpectedDesktopName.empty();
	}

	[[nodiscard]] bool WriteResponse(HANDLE Output, unsigned int ID, DWORD ProcessID, HWND Window,
		const std::wstring& DesktopName, const std::wstring& ExpectedDesktopName)
	{
		DWORD WindowProcess = 0;
		const DWORD WindowThread = GetWindowThreadProcessId(Window, &WindowProcess);
		const HDESK WindowDesktop = GetThreadDesktop(WindowThread);
		if (WindowProcess != ProcessID || !WindowDesktop) return false;
		std::array<wchar_t, 512> WindowDesktopBuffer{};
		DWORD Required = 0;
		if (!GetUserObjectInformationW(WindowDesktop, UOI_NAME, WindowDesktopBuffer.data(),
			static_cast<DWORD>(sizeof(WindowDesktopBuffer)), &Required)) return false;
		const bool SameDesktop = DesktopName == WindowDesktopBuffer.data();
		const std::wstring Line = L"{\"jsonrpc\":\"2.0\",\"id\":" + std::to_wstring(ID) +
			L",\"result\":{\"desktop\":\"" + DesktopName + L"\",\"requestedDesktop\":\"" +
			ExpectedDesktopName + L"\",\"windowDesktopSame\":" +
			(SameDesktop ? L"true" : L"false") + L",\"pid\":" + std::to_wstring(ProcessID) +
			L",\"hwnd\":" + std::to_wstring(reinterpret_cast<uintptr_t>(Window)) + L"}}\n";
		const int ByteCount = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, Line.data(),
			static_cast<int>(Line.size()), nullptr, 0, nullptr, nullptr);
		if (ByteCount <= 0) return false;
		std::string Bytes(static_cast<size_t>(ByteCount), '\0');
		if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, Line.data(), static_cast<int>(Line.size()),
			Bytes.data(), ByteCount, nullptr, nullptr) != ByteCount) return false;
		DWORD Written = 0;
		return WriteFile(Output, Bytes.data(), static_cast<DWORD>(Bytes.size()), &Written, nullptr) &&
			Written == static_cast<DWORD>(Bytes.size());
	}
}

int wmain()
{
	std::wstring ExpectedDesktopName;
	if (!HasMcpArguments(ExpectedDesktopName)) return 10;
	std::wstring DesktopName;
	if (!GetDesktopName(DesktopName)) return 11;
	const DWORD ProcessID = GetCurrentProcessId();
	const std::wstring ClassName = L"PulseForgeMcpProxyFixture";
	WNDCLASSW Class{};
	Class.lpfnWndProc = TestWindowProcedure;
	Class.hInstance = GetModuleHandleW(nullptr);
	Class.lpszClassName = ClassName.c_str();
	if (!RegisterClassW(&Class)) return 12;
	HWND Window = CreateWindowExW(0, ClassName.c_str(), L"PulseForge MCP proxy fixture", WS_OVERLAPPED,
		0, 0, 320, 200, nullptr, nullptr, Class.hInstance, nullptr);
	if (!Window) return 13;

	HANDLE Input = GetStdHandle(STD_INPUT_HANDLE);
	HANDLE Output = GetStdHandle(STD_OUTPUT_HANDLE);
	if (!Input || Input == INVALID_HANDLE_VALUE || !Output || Output == INVALID_HANDLE_VALUE) return 14;
	std::string Pending;
	std::array<char, 4096> Buffer{};
	unsigned int RequestID = 1;
	for (;;)
	{
		DWORD Read = 0;
		if (!ReadFile(Input, Buffer.data(), static_cast<DWORD>(Buffer.size()), &Read, nullptr))
		{
			DestroyWindow(Window);
			return 15;
		}
		if (Read == 0) break;
		Pending.append(Buffer.data(), Read);
		for (;;)
		{
			const size_t Newline = Pending.find('\n');
			if (Newline == std::string::npos) break;
			Pending.erase(0, Newline + 1);
			if (!WriteResponse(Output, RequestID++, ProcessID, Window, DesktopName, ExpectedDesktopName))
			{
				DestroyWindow(Window);
				return 16;
			}
		}
	}
	DestroyWindow(Window);
	return Pending.empty() ? 0 : 17;
}
