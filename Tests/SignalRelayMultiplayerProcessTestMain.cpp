#include "Assets/AssetDependencyCatalog.h"
#include "Assets/AssetID.h"
#include "Assets/AssetCookService.h"
#include "Assets/Project.h"
#include "Core/Log.h"
#include "Runtime/CookedContentProvider.h"
#include "Scene/UUID.h"
#include "TestSupport.h"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <algorithm>
#include <cstdint>
#include <limits>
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

	class SnapshotNetworkConditioner final
	{
	public:
		~SnapshotNetworkConditioner() { Stop(); }
		SnapshotNetworkConditioner() = default;
		SnapshotNetworkConditioner(const SnapshotNetworkConditioner&) = delete;
		SnapshotNetworkConditioner& operator=(const SnapshotNetworkConditioner&) = delete;

		bool Bind(uint16_t ServerPort)
		{
			m_Socket = ::socket(AF_INET, SOCK_DGRAM, 0);
			if (m_Socket < 0) return false;
			const int Flags = ::fcntl(m_Socket, F_GETFL, 0);
			if (Flags < 0 || ::fcntl(m_Socket, F_SETFL, Flags | O_NONBLOCK) != 0) return false;

			sockaddr_in LocalAddress{};
			LocalAddress.sin_family = AF_INET;
			LocalAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			LocalAddress.sin_port = 0;
			if (::bind(m_Socket, reinterpret_cast<const sockaddr*>(&LocalAddress), sizeof(LocalAddress)) != 0) return false;
			socklen_t AddressLength = sizeof(LocalAddress);
			if (::getsockname(m_Socket, reinterpret_cast<sockaddr*>(&LocalAddress), &AddressLength) != 0) return false;
			m_Port = ntohs(LocalAddress.sin_port);
			m_ServerAddress.sin_family = AF_INET;
			m_ServerAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			m_ServerAddress.sin_port = htons(ServerPort);
			return true;
		}

		bool Start()
		{
			if (m_Socket < 0 || m_Worker.joinable()) return false;
			m_Stop.store(false, std::memory_order_relaxed);
			m_Worker = std::thread([this] { Run(); });
			return true;
		}

		void Stop()
		{
			m_Stop.store(true, std::memory_order_relaxed);
			if (m_Worker.joinable()) m_Worker.join();
			if (m_Socket >= 0)
			{
				::close(m_Socket);
				m_Socket = -1;
			}
		}

		[[nodiscard]] uint16_t GetPort() const noexcept { return m_Port; }
		[[nodiscard]] uint64_t GetForwardedServerPackets() const noexcept
		{
			return m_ForwardedServerPackets.load(std::memory_order_relaxed);
		}
		[[nodiscard]] uint64_t GetDroppedServerPackets() const noexcept
		{
			return m_DroppedServerPackets.load(std::memory_order_relaxed);
		}

	private:
		struct DelayedPacket final
		{
			std::vector<uint8_t> Bytes;
			sockaddr_in Destination{};
			std::chrono::steady_clock::time_point Due;
		};

		void Run()
		{
			std::array<uint8_t, 65536> Buffer{};
			std::vector<DelayedPacket> Delayed;
			uint64_t ServerPacketSequence = 0;
			while (!m_Stop.load(std::memory_order_relaxed))
			{
				pollfd Descriptor{ .fd = m_Socket, .events = POLLIN };
				const int PollResult = ::poll(&Descriptor, 1, 5);
				if (PollResult > 0 && (Descriptor.revents & POLLIN) != 0)
				{
					for (;;)
					{
						sockaddr_in Source{};
						socklen_t SourceLength = sizeof(Source);
						const ssize_t ByteCount = ::recvfrom(m_Socket, Buffer.data(), Buffer.size(), 0,
							reinterpret_cast<sockaddr*>(&Source), &SourceLength);
						if (ByteCount < 0)
						{
							if (errno == EINTR) continue;
							break;
						}
						const bool FromServer = Source.sin_port == m_ServerAddress.sin_port &&
							Source.sin_addr.s_addr == m_ServerAddress.sin_addr.s_addr;
						if (!FromServer)
						{
							m_ClientAddress = Source;
							m_HasClient = true;
							(void)::sendto(m_Socket, Buffer.data(), static_cast<size_t>(ByteCount), 0,
								reinterpret_cast<const sockaddr*>(&m_ServerAddress), sizeof(m_ServerAddress));
							continue;
						}
						if (!m_HasClient) continue;
						const uint64_t Sequence = ++ServerPacketSequence;
						// Leave the initial handshake untouched; then drop a deterministic 1-in-23 downlink packet.
						if (Sequence > 12 && Sequence % 23 == 0)
						{
							m_DroppedServerPackets.fetch_add(1, std::memory_order_relaxed);
							continue;
						}
						if (Delayed.size() >= 512)
						{
							m_DroppedServerPackets.fetch_add(1, std::memory_order_relaxed);
							continue;
						}
						DelayedPacket Packet;
						Packet.Bytes.assign(Buffer.begin(), Buffer.begin() + ByteCount);
						Packet.Destination = m_ClientAddress;
						Packet.Due = std::chrono::steady_clock::now() + std::chrono::milliseconds(18 + (Sequence % 4) * 9);
						Delayed.push_back(std::move(Packet));
					}
				}

				const auto Now = std::chrono::steady_clock::now();
				for (auto It = Delayed.begin(); It != Delayed.end();)
				{
					if (It->Due > Now)
					{
						++It;
						continue;
					}
					if (::sendto(m_Socket, It->Bytes.data(), It->Bytes.size(), 0,
						reinterpret_cast<const sockaddr*>(&It->Destination), sizeof(It->Destination)) >= 0)
						m_ForwardedServerPackets.fetch_add(1, std::memory_order_relaxed);
					It = Delayed.erase(It);
				}
			}
		}

		int m_Socket = -1;
		uint16_t m_Port = 0;
		sockaddr_in m_ServerAddress{};
		sockaddr_in m_ClientAddress{};
		bool m_HasClient = false;
		std::atomic_bool m_Stop = false;
		std::atomic_uint64_t m_ForwardedServerPackets = 0;
		std::atomic_uint64_t m_DroppedServerPackets = 0;
		std::thread m_Worker;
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

	bool StartServer(ServerProcess& Server, const std::filesystem::path& ContentRoot, uint32_t TelemetryIntervalSeconds)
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
			std::vector<std::string> Arguments{ Executable, "--content-root", ContentRoot.string(), "--port", "0" };
			if (TelemetryIntervalSeconds != 0)
			{
				Arguments.emplace_back("--telemetry-interval-seconds");
				Arguments.push_back(std::to_string(TelemetryIntervalSeconds));
			}
			std::vector<char*> ArgumentValues;
			ArgumentValues.reserve(Arguments.size() + 1);
			for (std::string& Argument : Arguments) ArgumentValues.push_back(Argument.data());
			ArgumentValues.push_back(nullptr);
			::execv(Executable.c_str(), ArgumentValues.data());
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
		const std::filesystem::path& ContentRoot,
		uint16_t EndpointPort,
		std::string_view Role,
		const std::filesystem::path& Log,
		uint32_t SoakSeconds = 0)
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
			std::vector<std::string> Arguments{ Executable, "--content-root", ContentRoot.string(), "--port",
				std::to_string(EndpointPort), "--role", std::string(Role) };
			if (SoakSeconds != 0)
			{
				Arguments.emplace_back("--soak-seconds");
				Arguments.push_back(std::to_string(SoakSeconds));
			}
			std::vector<char*> ArgumentValues;
			ArgumentValues.reserve(Arguments.size() + 1);
			for (std::string& Argument : Arguments) ArgumentValues.push_back(Argument.data());
			ArgumentValues.push_back(nullptr);
			::execv(Executable.c_str(), ArgumentValues.data());
			::_exit(127);
		}
		return Client;
	}

	bool WaitForClients(std::vector<ClientProcess>& Clients, uint32_t TimeoutSeconds)
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(TimeoutSeconds);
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

	uint64_t ReadTelemetryMetric(std::string_view Line, std::string_view Name)
	{
		const std::string Key = std::string(Name) + "=";
		const size_t Start = Line.find(Key);
		if (Start == std::string_view::npos) return 0;
		const size_t ValueStart = Start + Key.size();
		const size_t ValueEnd = Line.find_first_not_of("0123456789", ValueStart);
		const char* Begin = Line.data() + ValueStart;
		const char* End = Line.data() + (ValueEnd == std::string_view::npos ? Line.size() : ValueEnd);
		uint64_t Value = 0;
		const auto [ParsedEnd, Error] = std::from_chars(Begin, End, Value);
		return Error == std::errc{} && ParsedEnd == End ? Value : 0;
	}

	void CheckSoakClient(TestRunner& Tests, const ClientProcess& Client, std::string_view Role, uint32_t SoakSeconds)
	{
		const std::string Output = ReadLog(Client.Log);
		const std::regex SamplePattern(
			R"(PULSEFORGE_SIGNAL_RELAY_SOAK_SAMPLE=PASS; elapsed_seconds=(\d+); tick=(\d+); players=(\d+); player_number=(\d+))");
		std::vector<std::array<uint64_t, 4>> Samples;
		for (std::sregex_iterator It(Output.begin(), Output.end(), SamplePattern), End; It != End; ++It)
			Samples.push_back({ std::stoull((*It)[1].str()), std::stoull((*It)[2].str()),
				std::stoull((*It)[3].str()), std::stoull((*It)[4].str()) });
		const std::string EscapedRole(Role);
		const std::regex CompletionPattern(
			"PULSEFORGE_SIGNAL_RELAY_SOAK_CLIENT=PASS; role=" + EscapedRole +
			R"(; seconds=(\d+); final_tick=(\d+); samples=(\d+))");
		std::smatch Completion;
		const bool HasCompletion = std::regex_search(Output, Completion, CompletionPattern);
		const size_t MinimumSamples = (std::max)(size_t{ 1 }, static_cast<size_t>(SoakSeconds / 60));
		PF_CHECK(Tests, HasCompletion && Client.ExitCode == 0);
		PF_CHECK(Tests, Samples.size() >= MinimumSamples);
		if (HasCompletion)
		{
			PF_CHECK(Tests, std::stoul(Completion[1].str()) == SoakSeconds);
			PF_CHECK(Tests, std::stoull(Completion[2].str()) >= static_cast<uint64_t>(SoakSeconds) * 30);
			PF_CHECK(Tests, std::stoul(Completion[3].str()) == Samples.size());
		}
		for (size_t Index = 0; Index < Samples.size(); ++Index)
		{
			PF_CHECK(Tests, Samples[Index][2] == 2 && Samples[Index][3] >= 1 && Samples[Index][3] <= 4);
			if (Index > 0)
				PF_CHECK(Tests, Samples[Index][0] > Samples[Index - 1][0] && Samples[Index][1] > Samples[Index - 1][1]);
		}
		if (!HasCompletion || Client.ExitCode != 0)
			std::cerr << "Signal Relay soak client failed (exit " << Client.ExitCode << "): " << Output << '\n';
	}

	void RunProcessAcceptance(TestRunner& Tests, uint32_t SoakSeconds)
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
		const bool Started = StartServer(Server, Request.OutputRoot, SoakSeconds == 0 ? 0 : 60);
		PF_CHECK(Tests, Started);
		if (!Started)
		{
			StopServer(Server);
			return;
		}
		SnapshotNetworkConditioner FirstConditioner;
		SnapshotNetworkConditioner SecondConditioner;
		const bool FirstBound = FirstConditioner.Bind(Server.Port);
		const bool SecondBound = SecondConditioner.Bind(Server.Port);
		PF_CHECK(Tests, FirstBound && SecondBound);
		if (!FirstBound || !SecondBound)
		{
			FirstConditioner.Stop();
			SecondConditioner.Stop();
			StopServer(Server);
			return;
		}
		std::vector<ClientProcess> Clients;
		const std::string_view DriverRole = SoakSeconds == 0 ? "driver" : "soak-driver";
		const std::string_view ObserverRole = SoakSeconds == 0 ? "observer" : "soak-observer";
		Clients.push_back(StartClient(Request.OutputRoot, FirstConditioner.GetPort(), DriverRole,
			Root / "driver.log", SoakSeconds));
		Clients.push_back(StartClient(Request.OutputRoot, SecondConditioner.GetPort(), ObserverRole,
			Root / "observer.log", SoakSeconds));
		const bool FirstConditioned = FirstConditioner.Start();
		const bool SecondConditioned = SecondConditioner.Start();
		PF_CHECK(Tests, FirstConditioned && SecondConditioned);
		const uint32_t ClientTimeout = SoakSeconds == 0 ? 60 : SoakSeconds + 120;
		const bool Finished = WaitForClients(Clients, ClientTimeout);
		PF_CHECK(Tests, Finished);
		for (const ClientProcess& Client : Clients)
		{
			PF_CHECK(Tests, Client.ExitCode == 0);
			if (Client.ExitCode != 0)
				std::cerr << "Signal Relay process client failed (exit " << Client.ExitCode << "): " << ReadLog(Client.Log) << '\n';
			else
			{
				const std::string Log = ReadLog(Client.Log);
				if (SoakSeconds == 0)
				{
					PF_CHECK(Tests, Log.find("PULSEFORGE_SIGNAL_RELAY_CLIENT=PASS") != std::string::npos);
					PF_CHECK(Tests, Log.find("completed_rounds=3") != std::string::npos);
				}
				else CheckSoakClient(Tests, Client, Client.Log.filename() == "driver.log" ? "driver" : "observer", SoakSeconds);
			}
		}
		PF_CHECK(Tests, FirstConditioner.GetForwardedServerPackets() > 0);
		PF_CHECK(Tests, SecondConditioner.GetForwardedServerPackets() > 0);
		PF_CHECK(Tests, FirstConditioner.GetDroppedServerPackets() > 0);
		PF_CHECK(Tests, SecondConditioner.GetDroppedServerPackets() > 0);
		std::cout << "Signal Relay downlink impairment: delay_ms=18..45 jitter_step_ms=9 drop=1/23 after handshake; first forwarded="
			<< FirstConditioner.GetForwardedServerPackets()
			<< " dropped=" << FirstConditioner.GetDroppedServerPackets()
			<< ", second forwarded=" << SecondConditioner.GetForwardedServerPackets()
			<< " dropped=" << SecondConditioner.GetDroppedServerPackets() << '\n';
		FirstConditioner.Stop();
		SecondConditioner.Stop();
		StopServer(Server);
		PF_CHECK(Tests, Server.OutputText.find("PULSEFORGE_SERVER_STOP=PASS") != std::string::npos);
		if (Server.OutputText.find("PULSEFORGE_SERVER_STOP=PASS") == std::string::npos)
			std::cerr << "Signal Relay dedicated server output: " << Server.OutputText << '\n';
		if (SoakSeconds != 0)
		{
			uint64_t MetricsSamples = 0;
			uint64_t TotalTicks = 0;
			uint64_t AcceptedInputs = 0;
			uint64_t SnapshotPacketsQueued = 0;
			uint64_t SnapshotSendFailures = 0;
			uint64_t BytesSent = 0;
			uint64_t BytesReceived = 0;
			uint64_t PeakPlayers = 0;
			uint64_t PeakQueueCommands = 0;
			uint64_t PeakQueueBytes = 0;
			uint64_t MaximumRttMilliseconds = 0;
			uint64_t MaximumPacketLossPartsPerMillion = 0;
			size_t Start = 0;
			while ((Start = Server.OutputText.find("PULSEFORGE_SERVER_TELEMETRY=1", Start)) != std::string::npos)
			{
				const size_t End = Server.OutputText.find('\n', Start);
				const std::string_view Line(Server.OutputText.data() + Start,
					(End == std::string::npos ? Server.OutputText.size() : End) - Start);
				++MetricsSamples;
				TotalTicks += ReadTelemetryMetric(Line, "ticks");
				AcceptedInputs += ReadTelemetryMetric(Line, "accepted_inputs");
				SnapshotPacketsQueued += ReadTelemetryMetric(Line, "snapshots_queued");
				SnapshotSendFailures += ReadTelemetryMetric(Line, "snapshot_send_failures");
				BytesSent += ReadTelemetryMetric(Line, "bytes_sent");
				BytesReceived += ReadTelemetryMetric(Line, "bytes_received");
				PeakPlayers = (std::max)(PeakPlayers, ReadTelemetryMetric(Line, "peak_players"));
				PeakQueueCommands = (std::max)(PeakQueueCommands,
					ReadTelemetryMetric(Line, "peak_outgoing_queue_commands"));
				PeakQueueBytes = (std::max)(PeakQueueBytes, ReadTelemetryMetric(Line, "peak_outgoing_queue_bytes"));
				MaximumRttMilliseconds = (std::max)(MaximumRttMilliseconds,
					ReadTelemetryMetric(Line, "max_rtt_ms"));
				MaximumPacketLossPartsPerMillion = (std::max)(MaximumPacketLossPartsPerMillion,
					ReadTelemetryMetric(Line, "max_packet_loss_ppm"));
				Start = End == std::string::npos ? Server.OutputText.size() : End + 1;
			}
			PF_CHECK(Tests, MetricsSamples >= (std::max)(uint64_t{ 1 }, static_cast<uint64_t>(SoakSeconds / 60)));
			PF_CHECK(Tests, TotalTicks >= static_cast<uint64_t>(SoakSeconds) * 30);
			PF_CHECK(Tests, AcceptedInputs > 0 && SnapshotPacketsQueued > 0 && SnapshotSendFailures == 0);
			PF_CHECK(Tests, BytesSent > 0 && BytesReceived > 0 && PeakPlayers == 2);
			std::cout << "SIGNAL_RELAY_PROCESS_SOAK_METRICS=PASS; samples=" << MetricsSamples
				<< "; ticks=" << TotalTicks << "; accepted_inputs=" << AcceptedInputs
				<< "; snapshots_queued=" << SnapshotPacketsQueued << "; bytes_sent=" << BytesSent
				<< "; bytes_received=" << BytesReceived << "; peak_queue_commands=" << PeakQueueCommands
				<< "; peak_queue_bytes=" << PeakQueueBytes << "; max_rtt_ms=" << MaximumRttMilliseconds
				<< "; max_packet_loss_ppm=" << MaximumPacketLossPartsPerMillion << '\n';
		}
	}
}

int main(int ArgumentCount, char** ArgumentValues)
{
	PulseForge::Log::Init();
	uint32_t SoakSeconds = 0;
	if (ArgumentCount == 3 && std::string_view(ArgumentValues[1]) == "--soak-seconds")
	{
		const std::string_view DurationText(ArgumentValues[2]);
		const auto [End, Error] = std::from_chars(DurationText.data(), DurationText.data() + DurationText.size(), SoakSeconds);
		if (Error != std::errc{} || End != DurationText.data() + DurationText.size() ||
			SoakSeconds == 0 || SoakSeconds > 86'400)
		{
			std::cerr << "Usage: PulseForgeSignalRelayMultiplayerProcessTests [--soak-seconds 1..86400]\n";
			return 2;
		}
	}
	else if (ArgumentCount != 1)
	{
		std::cerr << "Usage: PulseForgeSignalRelayMultiplayerProcessTests [--soak-seconds 1..86400]\n";
		return 2;
	}
	TestRunner Tests;
	RunProcessAcceptance(Tests, SoakSeconds);
	return Tests.Finish();
}
