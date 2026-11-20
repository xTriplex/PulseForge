#include "Assets/AssetPreparationService.h"
#include "Assets/MaterialGraphCompiledCodeCache.h"
#include "Assets/MaterialGraphCompiler.h"
#include "TestSupport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace PulseForge;
using namespace std::chrono_literals;

	class FingerprintGate final
	{
	public:
		void Enter(std::stop_token StopToken)
		{
			std::unique_lock Lock(Mutex);
			Entered = true;
			Changed.notify_all();
			Changed.wait(Lock, StopToken, [this] { return Released; });
			Cancelled = StopToken.stop_requested();
			Changed.notify_all();
		}

		bool WaitForEntry()
		{
			std::unique_lock Lock(Mutex);
			return Changed.wait_for(Lock, 5s, [this] { return Entered; });
		}

		void Release()
		{
			std::scoped_lock Lock(Mutex);
			Released = true;
			Changed.notify_all();
		}

		bool WaitForCancellation()
		{
			std::unique_lock Lock(Mutex);
			return Changed.wait_for(Lock, 5s, [this] { return Cancelled; });
		}

		bool WasCancelled()
		{
			std::scoped_lock Lock(Mutex);
			return Cancelled;
		}

	private:
		std::mutex Mutex;
		std::condition_variable_any Changed;
		bool Entered = false;
		bool Released = false;
		bool Cancelled = false;
	};

	std::filesystem::path CreateCompilerFile(const std::filesystem::path& Root, std::string_view Name, std::byte Fill)
	{
		const auto Path = Root / Name;
		std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
		std::array<char, 4096> Buffer{};
		Buffer.fill(static_cast<char>(std::to_integer<unsigned char>(Fill)));
		for (size_t Index = 0; Index < 32; ++Index) Stream.write(Buffer.data(), static_cast<std::streamsize>(Buffer.size()));
		if (!Stream) return {};
		return Path;
	}

	template <typename Service>
	MaterialGraphToolchainIdentitySnapshot WaitForIdentity(Service& Toolchain)
	{
		const auto Deadline = std::chrono::steady_clock::now() + 5s;
		MaterialGraphToolchainIdentitySnapshot Snapshot;
		while (std::chrono::steady_clock::now() < Deadline)
		{
			Snapshot = Toolchain.Request();
			if (Snapshot.Status == MaterialGraphToolchainIdentityStatus::Ready ||
				Snapshot.Status == MaterialGraphToolchainIdentityStatus::Failed)
				return Snapshot;
			std::this_thread::sleep_for(1ms);
		}
		return Snapshot;
	}

	std::shared_ptr<const MaterialGraphCompiledCode> Code(std::string Recipe, size_t SpirVBytes, size_t SemanticBytes)
	{
		auto Value = std::make_shared<MaterialGraphCompiledCode>();
		Value->RecipeFingerprint = std::move(Recipe);
		Value->SpirV.resize(SpirVBytes);
		Value->SemanticRecipe.resize(SemanticBytes, 'x');
		return Value;
	}
}

void RunMaterialGraphCompilerOwnershipTests(TestRunner& Tests)
{
	using namespace PulseForge;
	const auto TestID = UUID::Generate();
	PF_CHECK(Tests, TestID.has_value());
	if (!TestID) return;
	std::error_code Error;
	const auto TempRoot = std::filesystem::temp_directory_path(Error) / ("PF-MaterialToolchain-" + TestID->ToString());
	PF_CHECK(Tests, !Error && std::filesystem::create_directory(TempRoot, Error) && !Error);
	if (Error) return;
	struct TempCleanup final
	{
		std::filesystem::path Root;
		~TempCleanup() { std::error_code Ignored; std::filesystem::remove_all(Root, Ignored); }
	} Cleanup{ TempRoot };
	const auto CompilerA = CreateCompilerFile(TempRoot, "dxc-a.bin", std::byte{ 0x2a });
	const auto CompilerB = CreateCompilerFile(TempRoot, "dxc-b.bin", std::byte{ 0x7c });
	PF_CHECK(Tests, !CompilerA.empty() && !CompilerB.empty());

	AssetPreparationService Preparation(AssetPreparationServiceLimits{ .MaximumWorkers = 2 });
	MaterialGraphCompilerToolchainConfiguration ConfigA{ CompilerA, "test-dxc", "vulkan1.3/spirv" };
	MaterialGraphCompilerToolchainConfiguration ConfigB{ CompilerB, "test-dxc", "vulkan1.3/spirv" };
	MaterialGraphCompilerToolchainService First(Preparation, ConfigA);
	MaterialGraphCompilerToolchainService Second(Preparation, ConfigA);
	auto Gate = std::make_shared<FingerprintGate>();
	First.SetFingerprintGateForValidation([Gate](std::stop_token Token) { Gate->Enter(Token); });
	PF_CHECK(Tests, First.Request().Status == MaterialGraphToolchainIdentityStatus::Pending);
	PF_CHECK(Tests, Gate->WaitForEntry());
	PF_CHECK(Tests, Second.Request().Status == MaterialGraphToolchainIdentityStatus::Pending);
	PF_CHECK(Tests, Preparation.GetStats().ActiveJobs == 1);
	PF_CHECK(Tests, First.GetStats().FingerprintJobs == 1 && Second.GetStats().FingerprintJobs == 1);

	// Supersede one subscriber while the shared old generation remains needed by the other owner.
	First.SetFingerprintGateForValidation({});
	First.SetConfiguration(ConfigB);
	const auto NewGeneration = WaitForIdentity(First);
	PF_CHECK(Tests, NewGeneration.Status == MaterialGraphToolchainIdentityStatus::Ready);
	PF_CHECK(Tests, NewGeneration.Generation == 2 && NewGeneration.Identity &&
		NewGeneration.Identity->Configuration.CompilerExecutable == CompilerB);
	Gate->Release();
	const auto OldGeneration = WaitForIdentity(Second);
	PF_CHECK(Tests, OldGeneration.Status == MaterialGraphToolchainIdentityStatus::Ready);
	PF_CHECK(Tests, OldGeneration.Generation == 1 && OldGeneration.Identity &&
		OldGeneration.Identity->Configuration.CompilerExecutable == CompilerA);
	PF_CHECK(Tests, !Gate->WasCancelled());
	PF_CHECK(Tests, OldGeneration.Identity && NewGeneration.Identity &&
		OldGeneration.Identity->Fingerprint != NewGeneration.Identity->Fingerprint);
	MaterialGraphCompilerToolchainService AlternateABI(Preparation,
		MaterialGraphCompilerToolchainConfiguration{ CompilerA, "test-dxc", "vulkan1.2/spirv" });
	const auto AlternateABIIdentity = WaitForIdentity(AlternateABI);
	PF_CHECK(Tests, AlternateABIIdentity.Status == MaterialGraphToolchainIdentityStatus::Ready &&
		AlternateABIIdentity.Identity && OldGeneration.Identity &&
		AlternateABIIdentity.Identity->Fingerprint != OldGeneration.Identity->Fingerprint &&
		AlternateABIIdentity.Identity->Fingerprint.find("targetABI=vulkan1.2/spirv") != std::string::npos);
	PF_CHECK(Tests, OldGeneration.Identity && OldGeneration.Identity->FilesHashed == 1 &&
		OldGeneration.Identity->BytesHashed == 128 * 1024);
	const AssetPreparationServiceStats AfterIdentityAdoption = Preparation.GetStats();
	PF_CHECK(Tests, AfterIdentityAdoption.CpuReadyJobs == 0 && AfterIdentityAdoption.CompletedRetainedPayloadBytes == 0);
	if (std::getenv("PF_MEASURE_MATERIAL_GRAPH_OWNERSHIP"))
	{
		std::vector<double> ColdIdentityMilliseconds;
		for (size_t Sample = 0; Sample < 7; ++Sample)
		{
			First.Refresh();
			const auto Started = std::chrono::steady_clock::now();
			const auto Identity = WaitForIdentity(First);
			ColdIdentityMilliseconds.push_back(std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - Started).count());
			PF_CHECK(Tests, Identity.Status == MaterialGraphToolchainIdentityStatus::Ready &&
				Identity.Identity && Identity.Identity->FilesHashed == 1 && Identity.Identity->BytesHashed == 128 * 1024);
		}
		std::ranges::sort(ColdIdentityMilliseconds);
		const MaterialGraphToolchainIdentityStats BeforeRepeatedRequests = First.GetStats();
		const auto RepeatedStarted = std::chrono::steady_clock::now();
		bool RepeatedRequestsReady = true;
		for (size_t Request = 0; Request < 5000; ++Request)
			RepeatedRequestsReady &= First.Request().Status == MaterialGraphToolchainIdentityStatus::Ready;
		const double RepeatedRequestMicroseconds = std::chrono::duration<double, std::micro>(
			std::chrono::steady_clock::now() - RepeatedStarted).count() / 5000.0;
		const MaterialGraphToolchainIdentityStats AfterRepeatedRequests = First.GetStats();
		PF_CHECK(Tests, RepeatedRequestsReady &&
			AfterRepeatedRequests.FingerprintJobs == BeforeRepeatedRequests.FingerprintJobs &&
			AfterRepeatedRequests.FilesHashed == BeforeRepeatedRequests.FilesHashed &&
			AfterRepeatedRequests.BytesHashed == BeforeRepeatedRequests.BytesHashed);
		std::cout << "MATERIAL_TOOLCHAIN_RELEASE_MEASURE; fixture_bytes=131072; files=1; cold_samples=7; "
			"cold_ms_p50=" << ColdIdentityMilliseconds[3] << "; cold_ms_p95=" << ColdIdentityMilliseconds[6] <<
			"; repeat_requests=5000; repeat_us_per_request=" << RepeatedRequestMicroseconds <<
			"; fingerprint_jobs=" << AfterRepeatedRequests.FingerprintJobs << "; files_hashed=" <<
			AfterRepeatedRequests.FilesHashed << "; total_bytes_hashed=" << AfterRepeatedRequests.BytesHashed << '\n';

		MaterialGraphCompiledCodeCache MeasurementCache({ .MaximumEntries = 16, .MaximumRetainedCapacityBytes = 4 * 1024 * 1024 });
		auto SharedSeed = Code("shared-recipe", 64 * 1024, 4 * 1024);
		auto SharedLease = MeasurementCache.Adopt(SharedSeed);
		PF_CHECK(Tests, SharedLease.has_value());
		if (SharedLease)
		{
			const auto SharedCode = SharedLease->get();
			SharedLease->reset();
			std::vector<double> SharedBatchesMicroseconds;
			for (size_t Sample = 0; Sample < 7; ++Sample)
			{
				const auto Started = std::chrono::steady_clock::now();
				bool Shared = true;
				for (size_t Material = 0; Material < 100; ++Material)
				{
					auto Lease = MeasurementCache.Adopt(Code("shared-recipe", 64 * 1024, 4 * 1024));
					Shared &= Lease && Lease->get() == SharedCode;
				}
				SharedBatchesMicroseconds.push_back(std::chrono::duration<double, std::micro>(
					std::chrono::steady_clock::now() - Started).count());
				PF_CHECK(Tests, Shared);
			}
			std::ranges::sort(SharedBatchesMicroseconds);
			for (size_t Recipe = 0; Recipe < 8; ++Recipe)
			{
				auto Lease = MeasurementCache.Adopt(Code("distinct-recipe-" + std::to_string(Recipe), 64 * 1024, 4 * 1024));
				PF_CHECK(Tests, Lease.has_value());
				if (Lease) Lease->reset();
			}
			const auto CacheStats = MeasurementCache.GetStats();
			std::cout << "MATERIAL_CODE_CACHE_RELEASE_MEASURE; shared_materials_per_sample=100; "
				"shared_samples=7; shared_batch_us_p50=" << SharedBatchesMicroseconds[3] <<
				"; shared_batch_us_p95=" << SharedBatchesMicroseconds[6] << "; distinct_recipes=8; entries=" <<
				CacheStats.Entries << "; retained_capacity_bytes=" << CacheStats.RetainedCapacityBytes <<
				"; high_water_capacity_bytes=" << CacheStats.HighWaterRetainedCapacityBytes << '\n';
		}
	}

	const auto MissingCompiler = TempRoot / "missing-dxc.exe";
	MaterialGraphCompilerToolchainService Missing(Preparation,
		MaterialGraphCompilerToolchainConfiguration{ MissingCompiler, "test-dxc", "vulkan1.3/spirv" });
	const auto MissingResult = WaitForIdentity(Missing);
	PF_CHECK(Tests, MissingResult.Status == MaterialGraphToolchainIdentityStatus::Failed);
	PF_CHECK(Tests, !MissingResult.Error.empty() && Missing.GetStats().FingerprintJobs == 1);
	PF_CHECK(Tests, Preparation.GetStats().CpuReadyJobs == 0 &&
		Preparation.GetStats().CompletedRetainedPayloadBytes == 0);
	PF_CHECK(Tests, CreateCompilerFile(TempRoot, "missing-dxc.exe", std::byte{ 0x41 }) == MissingCompiler);
	PF_CHECK(Tests, Missing.Request().Status == MaterialGraphToolchainIdentityStatus::Failed);
	PF_CHECK(Tests, Missing.GetStats().FingerprintJobs == 1);
	Missing.Refresh();
	const auto Repaired = WaitForIdentity(Missing);
	PF_CHECK(Tests, Repaired.Status == MaterialGraphToolchainIdentityStatus::Ready &&
		Missing.GetStats().FingerprintJobs == 2);
	auto TeardownGate = std::make_shared<FingerprintGate>();
	{
		MaterialGraphCompilerToolchainService Teardown(Preparation,
			MaterialGraphCompilerToolchainConfiguration{ CompilerB, "teardown-dxc", "vulkan1.3/spirv" });
		Teardown.SetFingerprintGateForValidation([TeardownGate](std::stop_token Token) { TeardownGate->Enter(Token); });
		PF_CHECK(Tests, Teardown.Request().Status == MaterialGraphToolchainIdentityStatus::Pending);
		PF_CHECK(Tests, TeardownGate->WaitForEntry());
	}
	PF_CHECK(Tests, TeardownGate->WaitForCancellation());
	const auto TeardownDeadline = std::chrono::steady_clock::now() + 5s;
	while (Preparation.GetStats().ActiveJobs != 0 && std::chrono::steady_clock::now() < TeardownDeadline)
		std::this_thread::sleep_for(1ms);
	PF_CHECK(Tests, Preparation.GetStats().ActiveJobs == 0);

	MaterialGraphCompiledArtifact Artifact;
	Artifact.Code = Code("identity", 2048, 256);
	Artifact.Diagnostics.resize(1024, 'd');
	Artifact.SourceNodes.reserve(200);
	Artifact.SourceNodes.resize(180);
	Artifact.Parameters.reserve(8);
	Artifact.Parameters.push_back({ UUID(1, 1), std::string(4096, 'p'), 2.0f });
	const size_t RetainedBytes = Artifact.GetRetainedCapacityBytes();
	PF_CHECK(Tests, RetainedBytes >= sizeof(MaterialGraphCompiledArtifact) + 2048 + 256 + 1024 +
		Artifact.SourceNodes.capacity() * sizeof(UUID) + Artifact.Parameters.capacity() * sizeof(MaterialGraphCompiledArtifact::Parameter) +
		Artifact.Parameters.front().Name.capacity() + 1);
	MaterialGraphCompileIdentity PerMaterialIdentity;
	PerMaterialIdentity.RecipeFingerprint = std::string(256, 'r');
	PerMaterialIdentity.SourceNodes.reserve(64);
	PerMaterialIdentity.SourceNodes.resize(48);
	PerMaterialIdentity.Parameters.reserve(4);
	PerMaterialIdentity.Parameters.push_back({ UUID(1, 2), std::string(1024, 'n'), 0.5f });
	PF_CHECK(Tests, PerMaterialIdentity.GetRetainedCapacityBytes() >= sizeof(MaterialGraphCompileIdentity) +
		PerMaterialIdentity.RecipeFingerprint.capacity() + 1 + PerMaterialIdentity.SourceNodes.capacity() * sizeof(UUID) +
		PerMaterialIdentity.Parameters.capacity() * sizeof(MaterialGraphCompiledArtifact::Parameter) +
		PerMaterialIdentity.Parameters.front().Name.capacity() + 1);

	auto CodeA = Code("recipe-a", 1024, 128);
	auto CodeB = Code("recipe-b", 1024, 128);
	MaterialGraphCompiledCodeCache Cache({ .MaximumEntries = 1, .MaximumRetainedCapacityBytes = 8192 });
	auto LeaseA = Cache.Adopt(CodeA);
	PF_CHECK(Tests, LeaseA.has_value());
	if (!LeaseA) return;
	CodeA.reset();
	auto DuplicateA = Cache.Adopt(Code("recipe-a", 2048, 512));
	PF_CHECK(Tests, DuplicateA && DuplicateA->get() == LeaseA->get());
	if (DuplicateA) DuplicateA->reset();
	const auto FullWithActiveLease = Cache.Adopt(CodeB);
	PF_CHECK(Tests, !FullWithActiveLease && Cache.GetStats().Entries == 1 && Cache.GetStats().ActiveLeaseEntries == 1);
	LeaseA->reset();
	auto LeaseB = Cache.Adopt(CodeB);
	PF_CHECK(Tests, LeaseB && Cache.GetStats().Evictions == 1 && Cache.GetStats().Entries == 1);
	CodeB.reset();
	const auto Oversized = Cache.Adopt(Code("oversized", 16 * 1024, 128));
	PF_CHECK(Tests, !Oversized && Cache.GetStats().Entries == 1);
	PF_CHECK(Tests, Cache.GetStats().RetainedCapacityBytes <= 8192 &&
		Cache.GetStats().HighWaterRetainedCapacityBytes <= 8192);
	if (LeaseB) LeaseB->reset();
	Cache.Clear();
	PF_CHECK(Tests, Cache.GetStats().Entries == 0 && Cache.GetStats().RetainedCapacityBytes == 0);
}
