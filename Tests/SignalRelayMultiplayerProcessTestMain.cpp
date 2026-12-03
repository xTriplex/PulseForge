#include "Assets/AssetDependencyCatalog.h"
#include "Assets/AssetID.h"
#include "Assets/AssetCookService.h"
#include "Assets/Project.h"
#include "Core/Log.h"
#include "Runtime/CookedContentProvider.h"
#include "Scene/UUID.h"
#include "TestSupport.h"

#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
	using namespace PulseForge;

	struct ServerProcess final
	{
		pid_t PID = -1;
		int Output = -1;
		uint16_t Port = 0;
		std::string OutputText;
	};

	struct ClientProcess final
	{
		pid_t PID = -1;
		std::filesystem::path Log;
		int ExitCode = -1;
	};

	void StopServer(ServerProcess& Server)
	{
		if (Server.PID <= 0) return;
		(void)::kill(Server.PID, SIGTERM);
		int Status = 0;
		bool Finished = false;
		for (uint32_t Attempt = 0; Attempt < 300; ++Attempt)
		{
			const pid_t Result = ::waitpid(Server.PID, &Status, WNOHANG);
			if (Result == Server.PID)
			{
				Finished = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		if (!Finished)
		{
			(void)::kill(Server.PID, SIGKILL);
			(void)::waitpid(Server.PID, &Status, 0);
		}
		Server.PID = -1;
		if (Server.Output >= 0)
		{
			std::array<char, 1024> Buffer{};
			for (;;)
			{
				const ssize_t Count = ::read(Server.Output, Buffer.data(), Buffer.size());
				if (Count <= 0) break;
				Server.OutputText.append(Buffer.data(), static_cast<size_t>(Count));
			}
			::close(Server.Output);
			Server.Output = -1;
		}
	}

	bool StartServer(ServerProcess& Server, const std::filesystem::path& ContentRoot)
	{
		int OutputPipe[2]{};
		if (::pipe(OutputPipe) != 0) return false;
		Server.PID = ::fork();
		if (Server.PID == 0)
		{
			::close(OutputPipe[0]);
			(void)::dup2(OutputPipe[1], STDOUT_FILENO);
			(void)::dup2(OutputPipe[1], STDERR_FILENO);
			::close(OutputPipe[1]);
			const std::string Executable(PULSEFORGE_SIGNAL_RELAY_SERVER_EXE);
			const std::string Content = ContentRoot.string();
			std::array<char*, 6> Arguments{
				const_cast<char*>(Executable.c_str()), const_cast<char*>("--content-root"),
				const_cast<char*>(Content.c_str()), const_cast<char*>("--port"), const_cast<char*>("0"), nullptr };
			::execv(Executable.c_str(), Arguments.data());
			::_exit(127);
		}
		::close(OutputPipe[1]);
		if (Server.PID < 0)
		{
			::close(OutputPipe[0]);
			return false;
		}
		Server.Output = OutputPipe[0];
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			pollfd Descriptor{ .fd = Server.Output, .events = POLLIN };
			if (::poll(&Descriptor, 1, 100) <= 0) continue;
			std::array<char, 1024> Buffer{};
			const ssize_t Count = ::read(Server.Output, Buffer.data(), Buffer.size());
			if (Count <= 0) return false;
			Server.OutputText.append(Buffer.data(), static_cast<size_t>(Count));
			const size_t Marker = Server.OutputText.find("PULSEFORGE_SERVER_READY=1 port=");
			if (Marker == std::string::npos) continue;
			const size_t PortStart = Marker + std::string_view("PULSEFORGE_SERVER_READY=1 port=").size();
			const size_t PortEnd = Server.OutputText.find(' ', PortStart);
			if (PortEnd == std::string::npos) return false;
			uint32_t Port = 0;
			const char* Begin = Server.OutputText.data() + PortStart;
			const char* End = Server.OutputText.data() + PortEnd;
			const auto [ParsedEnd, Error] = std::from_chars(Begin, End, Port);
			if (Error != std::errc{} || ParsedEnd != End || Port == 0 || Port > 65535) return false;
			Server.Port = static_cast<uint16_t>(Port);
			return true;
		}
		return false;
	}

	ClientProcess StartClient(
		const std::filesystem::path& ContentRoot, uint16_t Port, std::string_view Role, const std::filesystem::path& Log)
	{
		ClientProcess Client;
		Client.Log = Log;
		Client.PID = ::fork();
		if (Client.PID == 0)
		{
			const int LogFile = ::open(Log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
			if (LogFile < 0) ::_exit(126);
			(void)::dup2(LogFile, STDOUT_FILENO);
			(void)::dup2(LogFile, STDERR_FILENO);
			::close(LogFile);
			const std::string Executable(PULSEFORGE_SIGNAL_RELAY_CLIENT_EXE);
			const std::string Content = ContentRoot.string();
			const std::string PortText = std::to_string(Port);
			const std::string RoleText(Role);
			std::array<char*, 8> Arguments{
				const_cast<char*>(Executable.c_str()), const_cast<char*>("--content-root"),
				const_cast<char*>(Content.c_str()), const_cast<char*>("--port"),
				const_cast<char*>(PortText.c_str()), const_cast<char*>("--role"), const_cast<char*>(RoleText.c_str()), nullptr };
			::execv(Executable.c_str(), Arguments.data());
			::_exit(127);
		}
		return Client;
	}

	bool WaitForClients(std::vector<ClientProcess>& Clients)
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			bool AllExited = true;
			for (ClientProcess& Client : Clients)
			{
				if (Client.PID <= 0) continue;
				int Status = 0;
				const pid_t Result = ::waitpid(Client.PID, &Status, WNOHANG);
				if (Result == 0)
				{
					AllExited = false;
					continue;
				}
				if (Result < 0) Client.ExitCode = 125;
				else if (WIFEXITED(Status)) Client.ExitCode = WEXITSTATUS(Status);
				else Client.ExitCode = 126;
				Client.PID = -1;
			}
			if (AllExited) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		for (ClientProcess& Client : Clients)
		{
			if (Client.PID <= 0) continue;
			(void)::kill(Client.PID, SIGKILL);
			int Status = 0;
			(void)::waitpid(Client.PID, &Status, 0);
			Client.PID = -1;
			Client.ExitCode = 124;
		}
		return false;
	}

	std::string ReadLog(const std::filesystem::path& Path)
	{
		std::ifstream Input(Path, std::ios::binary);
		return { std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>() };
	}

	void RunProcessAcceptance(TestRunner& Tests)
	{
		const auto Identifier = UUID::Generate();
		PF_CHECK(Tests, Identifier.has_value());
		if (!Identifier) return;
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error) /
			("PulseForge Signal Relay Process Test " + Identifier->ToString());
		PF_CHECK(Tests, !Error);
		if (Error) return;
		struct Cleanup final
		{
			std::filesystem::path Path;
			~Cleanup() { std::error_code Error; std::filesystem::remove_all(Path, Error); }
		} CleanupRoot{ Root };
		const auto SourceRoot = Root / "SourceProject";
		std::filesystem::create_directories(Root, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		std::filesystem::copy(std::filesystem::path(PULSEFORGE_TEST_SOURCE_DIR) / "Samples" / "SignalRelay",
			SourceRoot, std::filesystem::copy_options::recursive, Error);
		PF_CHECK(Tests, !Error);
		if (Error) return;
		auto ProjectValue = Project::Open(SourceRoot / "SignalRelay.pfproj");
		PF_CHECK(Tests, ProjectValue.has_value());
		if (!ProjectValue) return;
		const auto StartupScene = ProjectValue->GetDescription().StartScene;
		PF_CHECK(Tests, StartupScene.has_value());
		if (!StartupScene) return;
		auto Snapshot = AssetDependencyCatalogBuilder::Build(
			ProjectValue->GetRootPath(), ProjectValue->GetDescription().ID, 1);
		PF_CHECK(Tests, Snapshot.has_value());
		if (!Snapshot) return;
		const auto Configuration = ParseCookedBuildConfiguration(PF_BUILD_CONFIGURATION);
		PF_CHECK(Tests, Configuration.has_value());
		if (!Configuration) return;
		AssetCookRequest Request;
		Request.SourceSnapshot = *Snapshot;
		Request.SourceProjectFile = ProjectValue->GetFilePath();
		Request.StartupScene = *StartupScene;
		Request.DynamicRoots = { AssetID(0xa710000000004000ull, 0x8000000000000021ull) };
		Request.Compatibility = {
			"Linux", "Vulkan", std::string(CookedRuntimeABIIdentifier), *Configuration };
		Request.OutputRoot = Root / "Content";
		const auto Cooked = AssetCookService::Cook(Request);
		PF_CHECK(Tests, Cooked.has_value());
		if (!Cooked) return;

		ServerProcess Server;
		const bool Started = StartServer(Server, Request.OutputRoot);
		PF_CHECK(Tests, Started);
		if (!Started)
		{
			StopServer(Server);
			return;
		}
		std::vector<ClientProcess> Clients;
		Clients.push_back(StartClient(Request.OutputRoot, Server.Port, "driver", Root / "driver.log"));
		Clients.push_back(StartClient(Request.OutputRoot, Server.Port, "observer", Root / "observer.log"));
		const bool Finished = WaitForClients(Clients);
		PF_CHECK(Tests, Finished);
		for (const ClientProcess& Client : Clients)
		{
			PF_CHECK(Tests, Client.ExitCode == 0);
			if (Client.ExitCode != 0)
				std::cerr << "Signal Relay process client failed (exit " << Client.ExitCode << "): " << ReadLog(Client.Log) << '\n';
			else
			{
				const std::string Log = ReadLog(Client.Log);
				PF_CHECK(Tests, Log.find("PULSEFORGE_SIGNAL_RELAY_CLIENT=PASS") != std::string::npos);
				PF_CHECK(Tests, Log.find("completed_rounds=3") != std::string::npos);
			}
		}
		StopServer(Server);
		PF_CHECK(Tests, Server.OutputText.find("PULSEFORGE_SERVER_STOP=PASS") != std::string::npos);
		if (Server.OutputText.find("PULSEFORGE_SERVER_STOP=PASS") == std::string::npos)
			std::cerr << "Signal Relay dedicated server output: " << Server.OutputText << '\n';
	}
}

int main()
{
	PulseForge::Log::Init();
	TestRunner Tests;
	RunProcessAcceptance(Tests);
	return Tests.Finish();
}
