#include "Assets/MaterialGraphCompiler.h"

#include "Assets/AssetPreparationService.h"
#include "Assets/AssetImportProvenance.h"
#include "Assets/DerivedDataArtifactStore.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <Windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace PulseForge
{
	size_t MaterialGraphCompileIdentity::GetRetainedCapacityBytes() const noexcept
	{
		constexpr size_t Maximum = (std::numeric_limits<size_t>::max)();
		size_t Bytes = sizeof(MaterialGraphCompileIdentity);
		const auto Add = [&Bytes](size_t Amount)
		{
			if (Amount > (std::numeric_limits<size_t>::max)() - Bytes)
				Bytes = (std::numeric_limits<size_t>::max)();
			else Bytes += Amount;
		};
		if (RecipeFingerprint.capacity() == Maximum) return Maximum;
		Add(RecipeFingerprint.capacity() + 1);
		if (Parameters.capacity() > Maximum / sizeof(MaterialGraphCompiledArtifact::Parameter)) return Maximum;
		Add(Parameters.capacity() * sizeof(MaterialGraphCompiledArtifact::Parameter));
		if (SourceNodes.capacity() > Maximum / sizeof(UUID)) return Maximum;
		Add(SourceNodes.capacity() * sizeof(UUID));
		for (const MaterialGraphCompiledArtifact::Parameter& Parameter : Parameters)
		{
			if (Parameter.Name.capacity() == Maximum) return Maximum;
			Add(Parameter.Name.capacity() + 1);
		}
		return Bytes;
	}

	std::string MaterialGraphCompilerToolchainConfiguration::GetRequestKey() const
	{
		std::string Key;
		const auto Append = [&Key](std::string_view Value)
		{
			Key += std::to_string(Value.size());
			Key += ':';
			Key.append(Value);
		};
		const std::string Executable = CompilerExecutable.lexically_normal().generic_string();
		Append(Executable);
		Append(CompilerVersion);
		Append(TargetABI);
		return Key;
	}

	namespace
	{
		std::expected<MaterialGraphCompilerToolchainIdentity, std::string> FingerprintToolchain(
			const MaterialGraphCompilerToolchainConfiguration& Configuration,
			uint64_t Generation,
			std::stop_token CancellationToken)
		{
			if (Configuration.CompilerExecutable.empty() || Configuration.CompilerVersion.empty())
				return std::unexpected("No host DXC executable/version is configured for this build");
			MaterialGraphCompilerToolchainIdentity Identity;
			Identity.Configuration = Configuration;
			Identity.Generation = Generation;
			std::error_code Error;

			const auto FingerprintFile = [&](const std::filesystem::path& Path) -> std::optional<AssetContentFingerprint>
			{
				if (CancellationToken.stop_requested()) return std::nullopt;
				std::error_code FileError;
				const uintmax_t Size = std::filesystem::file_size(Path, FileError);
				if (FileError || Size == 0 || Size > 256ull * 1024ull * 1024ull) return std::nullopt;
				std::ifstream Stream(Path, std::ios::binary);
				if (!Stream) return std::nullopt;
				AssetFingerprintBuilder Builder("PulseForge.AssetInputBytes.v1");
				std::array<char, 32> LengthBuffer{};
				const auto [LengthEnd, LengthError] = std::to_chars(
					LengthBuffer.data(), LengthBuffer.data() + LengthBuffer.size(), Size);
				if (LengthError != std::errc{}) return std::nullopt;
				Builder.UpdateText("byteLength", std::string_view(LengthBuffer.data(),
					static_cast<size_t>(LengthEnd - LengthBuffer.data())));
				std::array<std::byte, 64 * 1024> Buffer{};
				uintmax_t Remaining = Size;
				while (Remaining != 0)
				{
					if (CancellationToken.stop_requested()) return std::nullopt;
					const auto Chunk = static_cast<std::streamsize>((std::min)(Remaining, static_cast<uintmax_t>(Buffer.size())));
					Stream.read(reinterpret_cast<char*>(Buffer.data()), Chunk);
					if (Stream.gcount() != Chunk) return std::nullopt;
					Builder.UpdateBytes("chunk", std::span<const std::byte>(Buffer.data(), static_cast<size_t>(Chunk)));
					Remaining -= static_cast<uintmax_t>(Chunk);
					Identity.BytesHashed += static_cast<size_t>(Chunk);
				}
				++Identity.FilesHashed;
				return Builder.Finish();
			};

			const std::filesystem::path Executable = Configuration.CompilerExecutable;
			AssetFingerprintBuilder Toolchain("PulseForge.DXC.Toolchain.v1");
			std::vector<std::filesystem::path> ToolFiles{ Executable };
#if defined(_WIN32)
		ToolFiles.emplace_back(Executable.parent_path() / "dxcompiler.dll");
		ToolFiles.emplace_back(Executable.parent_path() / "dxil.dll");
#elif defined(__APPLE__)
		ToolFiles.emplace_back(Executable.parent_path() / "libdxcompiler.dylib");
		ToolFiles.emplace_back(Executable.parent_path() / "libdxil.dylib");
#else
		ToolFiles.emplace_back(Executable.parent_path() / "libdxcompiler.so");
		ToolFiles.emplace_back(Executable.parent_path() / "libdxil.so");
#endif
		for (const auto& Path : ToolFiles)
		{
			if (CancellationToken.stop_requested())
				return std::unexpected("Compiler identity acquisition was cancelled");
			const auto Fingerprint = FingerprintFile(Path);
			if (!Fingerprint)
			{
				if (CancellationToken.stop_requested())
					return std::unexpected("Compiler identity acquisition was cancelled");
				std::error_code ExistsError;
				if (Path == Executable || std::filesystem::exists(Path, ExistsError))
					return std::unexpected("Could not read configured compiler toolchain file '" + Path.string() + "'");
				continue;
			}
			Toolchain.UpdateText(Path.filename().string(), Fingerprint->Algorithm + ":" + Fingerprint->DigestHex);
		}
		Toolchain.UpdateText("targetABI", Configuration.TargetABI);
		const auto Fingerprint = Toolchain.Finish();
		Identity.Fingerprint = "dxc-" + Configuration.CompilerVersion + ";" + Fingerprint.Algorithm + ":" +
			Fingerprint.DigestHex + ";targetABI=" + Configuration.TargetABI;
		return Identity;
	}
	}

	MaterialGraphCompilerToolchainConfiguration GetMaterialGraphCompilerToolchainConfiguration(
		std::filesystem::path CompilerOverride)
	{
		MaterialGraphCompilerToolchainConfiguration Configuration;
#if defined(PF_HOST_DXC_EXECUTABLE) && defined(PF_HOST_DXC_VERSION)
		Configuration.CompilerExecutable = PF_HOST_DXC_EXECUTABLE;
		Configuration.CompilerVersion = PF_HOST_DXC_VERSION;
#endif
		if (!CompilerOverride.empty()) Configuration.CompilerExecutable = std::move(CompilerOverride);
		return Configuration;
	}

	std::string GetMaterialGraphCompilerToolchainFingerprint()
	{
		const auto Identity = FingerprintToolchain(GetMaterialGraphCompilerToolchainConfiguration(), 1, {});
		return Identity ? Identity->Fingerprint : std::string{};
	}

	struct MaterialGraphCompilerToolchainService::Impl final
	{
		explicit Impl(AssetPreparationService& InPreparation, MaterialGraphCompilerToolchainConfiguration InConfiguration)
			: Preparation(InPreparation), Configuration(std::move(InConfiguration))
		{
		}

		AssetPreparationService& Preparation;
		mutable std::mutex Mutex;
		MaterialGraphCompilerToolchainConfiguration Configuration;
		uint64_t Generation = 1;
		AssetPreparationService::Subscription Subscription;
		std::shared_ptr<const MaterialGraphCompilerToolchainIdentity> Identity;
		std::string Error;
		std::function<void(std::stop_token)> FingerprintGate;
		MaterialGraphToolchainIdentityStats Stats{ .Generation = 1 };
		bool Requested = false;

		void SupersedeLocked() noexcept
		{
			Subscription.Cancel();
			Subscription = {};
			Identity.reset();
			Error.clear();
			Requested = false;
			if (Generation != (std::numeric_limits<uint64_t>::max)()) ++Generation;
			Stats.Generation = Generation;
		}
	};

	MaterialGraphCompilerToolchainService::MaterialGraphCompilerToolchainService(AssetPreparationService& Preparation)
		: MaterialGraphCompilerToolchainService(Preparation, GetMaterialGraphCompilerToolchainConfiguration())
	{
	}

	MaterialGraphCompilerToolchainService::MaterialGraphCompilerToolchainService(
		AssetPreparationService& Preparation, MaterialGraphCompilerToolchainConfiguration Configuration)
		: m_Impl(std::make_unique<Impl>(Preparation, std::move(Configuration)))
	{
	}

	MaterialGraphCompilerToolchainService::~MaterialGraphCompilerToolchainService() = default;

	MaterialGraphToolchainIdentitySnapshot MaterialGraphCompilerToolchainService::Request()
	{
		std::scoped_lock Lock(m_Impl->Mutex);
		++m_Impl->Stats.Requests;
		if (!m_Impl->Requested)
		{
			const uint64_t Generation = m_Impl->Generation;
			const auto Configuration = m_Impl->Configuration;
			auto Gate = m_Impl->FingerprintGate;
			const std::string RequestKey = Configuration.GetRequestKey() + "#generation=" + std::to_string(Generation);
			auto Processor = [Configuration, Generation, Gate = std::move(Gate)](std::stop_token StopToken)
				-> std::expected<AssetPreparationService::CpuPayload, AssetPreparationError>
			{
				if (Gate) Gate(StopToken);
				if (StopToken.stop_requested())
					return std::unexpected(AssetPreparationError{ AssetPreparationErrorCode::ProcessingFailed,
						"Compiler identity acquisition was cancelled" });
				auto Identity = FingerprintToolchain(Configuration, Generation, StopToken);
				if (!Identity)
					return std::unexpected(AssetPreparationError{ AssetPreparationErrorCode::ProcessingFailed, Identity.error() });
				const size_t RetainedBytes = Identity->Fingerprint.capacity() + Identity->Configuration.CompilerVersion.capacity() +
					Identity->Configuration.TargetABI.capacity() + Identity->Configuration.CompilerExecutable.native().capacity();
				return AssetPreparationService::CpuPayload(MakeAssetPreparationValue(std::move(*Identity), RetainedBytes));
			};
			auto Requested = m_Impl->Preparation.Request(
				{ "material-graph-host-toolchain", RequestKey }, AssetPreparationPriority::Background, 1024 * 1024,
				std::move(Processor));
			m_Impl->Requested = true;
			++m_Impl->Stats.FingerprintJobs;
			if (!Requested)
			{
				m_Impl->Error = Requested.error().Message;
				return { MaterialGraphToolchainIdentityStatus::Failed, {}, m_Impl->Error, m_Impl->Generation };
			}
			m_Impl->Subscription = std::move(*Requested);
		}
		if (!m_Impl->Error.empty())
			return { MaterialGraphToolchainIdentityStatus::Failed, {}, m_Impl->Error, m_Impl->Generation };
		if (m_Impl->Identity)
			return { MaterialGraphToolchainIdentityStatus::Ready, m_Impl->Identity, {}, m_Impl->Generation };

		const AssetPreparationSnapshot Prepared = m_Impl->Subscription.Poll();
		if (Prepared.Status == AssetPreparationStatus::CpuReady)
		{
			auto Payload = std::dynamic_pointer_cast<const AssetPreparationValue<MaterialGraphCompilerToolchainIdentity>>(
				Prepared.CpuPayload);
			if (!Payload || Payload->Get().Generation != m_Impl->Generation ||
				Payload->Get().Configuration != m_Impl->Configuration)
			{
				m_Impl->Error = "Compiler identity result belongs to a superseded toolchain generation";
				m_Impl->Subscription.Cancel();
				m_Impl->Subscription = {};
				return { MaterialGraphToolchainIdentityStatus::Failed, {}, m_Impl->Error, m_Impl->Generation };
			}
			if (!m_Impl->Identity)
			{
				try
				{
					m_Impl->Identity = std::make_shared<const MaterialGraphCompilerToolchainIdentity>(Payload->Get());
					m_Impl->Stats.FilesHashed += m_Impl->Identity->FilesHashed;
					m_Impl->Stats.BytesHashed += m_Impl->Identity->BytesHashed;
				}
				catch (const std::exception& Exception)
				{
					m_Impl->Error = std::string("Could not retain compiler toolchain identity: ") + Exception.what();
				}
			}
			// The immutable identity is now owned by this host service. Release the completed job
			// payload so the shared executor does not report terminal identity work as scene preparation.
			m_Impl->Subscription.Cancel();
			m_Impl->Subscription = {};
			if (!m_Impl->Error.empty())
				return { MaterialGraphToolchainIdentityStatus::Failed, {}, m_Impl->Error, m_Impl->Generation };
			return { MaterialGraphToolchainIdentityStatus::Ready, m_Impl->Identity, {}, m_Impl->Generation };
		}
		if (Prepared.Status == AssetPreparationStatus::Failed || Prepared.Status == AssetPreparationStatus::Cancelled)
		{
			m_Impl->Error = Prepared.Error ? Prepared.Error->Message : "Compiler identity acquisition was cancelled";
			m_Impl->Subscription.Cancel();
			m_Impl->Subscription = {};
			return { MaterialGraphToolchainIdentityStatus::Failed, {}, m_Impl->Error, m_Impl->Generation };
		}
		return { MaterialGraphToolchainIdentityStatus::Pending, {}, {}, m_Impl->Generation };
	}

	void MaterialGraphCompilerToolchainService::SetConfiguration(MaterialGraphCompilerToolchainConfiguration Configuration)
	{
		std::scoped_lock Lock(m_Impl->Mutex);
		if (m_Impl->Configuration == Configuration) return;
		m_Impl->Configuration = std::move(Configuration);
		m_Impl->SupersedeLocked();
	}

	void MaterialGraphCompilerToolchainService::Refresh()
	{
		std::scoped_lock Lock(m_Impl->Mutex);
		m_Impl->SupersedeLocked();
	}

	MaterialGraphToolchainIdentityStats MaterialGraphCompilerToolchainService::GetStats() const noexcept
	{
		std::scoped_lock Lock(m_Impl->Mutex);
		return m_Impl->Stats;
	}

	void MaterialGraphCompilerToolchainService::SetFingerprintGateForValidation(
		std::function<void(std::stop_token)> Gate)
	{
		std::scoped_lock Lock(m_Impl->Mutex);
		m_Impl->FingerprintGate = std::move(Gate);
	}

	namespace
	{
		MaterialGraphCompileError Failure(MaterialGraphCompileErrorCode Code, std::string Message)
		{
			return { Code, {}, std::move(Message) };
		}

		std::string FloatLiteral(float Value)
		{
			char Buffer[64]{};
			auto [End, Error] = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value, std::chars_format::general, 9);
			if (Error != std::errc{}) return "0.0";
			std::string Result(Buffer, End);
			if (Result.find_first_of(".eE") == std::string::npos) Result += ".0";
			return Result;
		}

		std::wstring QuoteWindowsArgument(std::wstring_view Value)
		{
			std::wstring Result = L"\"";
			size_t Slashes = 0;
			for (wchar_t Character : Value)
			{
				if (Character == L'\\') { ++Slashes; continue; }
				if (Character == L'\"') Result.append(Slashes * 2 + 1, L'\\');
				else Result.append(Slashes, L'\\');
				Result += Character;
				Slashes = 0;
			}
			Result.append(Slashes * 2, L'\\');
			Result += L'\"';
			return Result;
		}

		struct GeneratedMaterialShader final
		{
			std::string Hlsl;
			MaterialGraphIR IR;
			std::vector<MaterialGraphCompiledArtifact::Parameter> Parameters;
		};

		std::expected<GeneratedMaterialShader, MaterialGraphCompileError> BuildSource(const MaterialGraphSource& Graph)
		{
			auto Lowered = LowerMaterialGraphToIR(Graph);
			if (!Lowered)
			{
				auto Error = Failure(MaterialGraphCompileErrorCode::InvalidGraph, "Material graph validation or lowering failed");
				Error.Diagnostics = Lowered.error().Diagnostics;
				return std::unexpected(std::move(Error));
			}
			GeneratedMaterialShader Generated;
			Generated.IR = std::move(*Lowered);
			std::map<std::string, float, std::less<>> Parameters;
			for (const auto& Expression : Generated.IR.Expressions)
				if (Expression.Op == MaterialGraphExpressionOp::FloatParameter)
				{
					Parameters.emplace(Expression.ParameterName, Expression.Value);
					Generated.Parameters.push_back({ Expression.SourceNode, Expression.ParameterName, Expression.Value });
				}
			if (!Parameters.empty())
			{
				Generated.Hlsl = "cbuffer MaterialGraphParameters : register(b0, space3) {\n";
				for (const auto& [Name, Value] : Parameters)
				{
					(void)Value;
					Generated.Hlsl += "  float g_" + Name + ";\n";
				}
				Generated.Hlsl += "};\n";
			}
			const bool SamplesBaseColorTexture = std::ranges::any_of(Generated.IR.Expressions, [](const auto& Expression)
				{ return Expression.Op == MaterialGraphExpressionOp::BaseColorTextureSample; });
			if (SamplesBaseColorTexture) Generated.Hlsl += "#define PULSEFORGE_GRAPH_SAMPLES_BASE_COLOR_TEXTURE 1\n";
			if (Generated.IR.MetallicExpression) Generated.Hlsl += "#define PULSEFORGE_GRAPH_OVERRIDES_METALLIC 1\n";
			if (Generated.IR.RoughnessExpression) Generated.Hlsl += "#define PULSEFORGE_GRAPH_OVERRIDES_ROUGHNESS 1\n";
			const auto EmitOutputFunction = [&](std::string_view Name, uint32_t OutputExpression,
				bool FunctionReturnsColor, bool ExpressionIsColor)
			{
				Generated.Hlsl += FunctionReturnsColor ? "float3 " : "float ";
				Generated.Hlsl += Name;
				Generated.Hlsl += "(float2 GraphUV0) {\n";
				for (size_t Index = 0; Index < Generated.IR.Expressions.size(); ++Index)
				{
					const auto& Expression = Generated.IR.Expressions[Index];
					if (Expression.Op == MaterialGraphExpressionOp::ColorConstant ||
						Expression.Op == MaterialGraphExpressionOp::BaseColorTextureSample)
						Generated.Hlsl += "  float3 e";
					else if (Expression.Op == MaterialGraphExpressionOp::UV0)
						Generated.Hlsl += "  float2 e";
					else Generated.Hlsl += "  float e";
					Generated.Hlsl += std::to_string(Index) + " = ";
					switch (Expression.Op)
					{
					case MaterialGraphExpressionOp::FloatConstant:
						Generated.Hlsl += FloatLiteral(Expression.Value);
						break;
					case MaterialGraphExpressionOp::ColorConstant:
						Generated.Hlsl += "float3(" + FloatLiteral(Expression.Color[0]) + ", " +
							FloatLiteral(Expression.Color[1]) + ", " + FloatLiteral(Expression.Color[2]) + ")";
						break;
					case MaterialGraphExpressionOp::FloatParameter:
						Generated.Hlsl += "g_" + Expression.ParameterName;
						break;
					case MaterialGraphExpressionOp::UV0:
						Generated.Hlsl += "GraphUV0";
						break;
					case MaterialGraphExpressionOp::BaseColorTextureSample:
						Generated.Hlsl += "DiffuseTexture.Sample(DiffuseSampler, e" + std::to_string(Expression.Left) + ").rgb";
						break;
					case MaterialGraphExpressionOp::Add:
						Generated.Hlsl += "e" + std::to_string(Expression.Left) + " + e" + std::to_string(Expression.Right);
						break;
					case MaterialGraphExpressionOp::Multiply:
						Generated.Hlsl += "e" + std::to_string(Expression.Left) + " * e" + std::to_string(Expression.Right);
						break;
					}
					Generated.Hlsl += ";\n";
				}
				Generated.Hlsl += "  return saturate(e" + std::to_string(OutputExpression) + ")";
				if (FunctionReturnsColor && !ExpressionIsColor) Generated.Hlsl += ".xxx";
				Generated.Hlsl += "; }\n";
			};
			const auto& BaseColor = Generated.IR.Expressions[Generated.IR.OutputExpression];
			const bool ColorOutput = BaseColor.Op == MaterialGraphExpressionOp::ColorConstant ||
				BaseColor.Op == MaterialGraphExpressionOp::BaseColorTextureSample;
			EmitOutputFunction("GraphMaterialBaseColor", Generated.IR.OutputExpression, true, ColorOutput);
			if (Generated.IR.MetallicExpression)
				EmitOutputFunction("GraphMaterialMetallic", *Generated.IR.MetallicExpression, false, false);
			if (Generated.IR.RoughnessExpression)
				EmitOutputFunction("GraphMaterialRoughness", *Generated.IR.RoughnessExpression, false, false);
			return Generated;
		}

		AssetContentFingerprint SemanticRecipe(
			const MaterialGraphSource& Graph, std::string_view Hlsl, std::string_view TemplateFingerprint, std::string_view Toolchain)
		{
			AssetFingerprintBuilder Builder("PulseForge.MaterialGraphRecipe.v3");
			Builder.UpdateText("semantic-hlsl", Hlsl);
			Builder.UpdateText("pbr-template", TemplateFingerprint);
			Builder.UpdateText("backend", "vulkan1.3/spirv");
			Builder.UpdateText("stage", "ps_6_0:PSMain");
				Builder.UpdateText("compiler-flags", "-spirv;-T;ps_6_0;-E;PSMain;-D;PULSEFORGE_MATERIAL_GRAPH=1;"
				"-fvk-b-shift;256;0;-fvk-t-shift;0;0;-fvk-s-shift;128;0;"
				"-fvk-b-shift;256;1;-fvk-t-shift;0;1;-fvk-s-shift;128;1;"
				"-fvk-b-shift;256;2;-fvk-t-shift;0;2;-fvk-s-shift;128;2;"
				"-fvk-b-shift;256;3;-fvk-t-shift;0;3;-fvk-s-shift;128;3;"
				"-fspv-target-env=vulkan1.3;-O3;-WX");
			Builder.UpdateText("graph-schema", std::to_string(Graph.Version));
			Builder.UpdateText("toolchain", Toolchain);
			return Builder.Finish();
		}

		uint32_t ReadSpirVWord(std::span<const std::byte> Bytes, size_t WordIndex)
		{
			uint32_t Word = 0;
			std::memcpy(&Word, Bytes.data() + WordIndex * sizeof(Word), sizeof(Word));
			return Word;
		}

		bool IsSpirV(std::span<const std::byte> Bytes, size_t MaximumBytes, bool RequiresGraphParameterBinding)
		{
			if (Bytes.size() < 20 || Bytes.size() > MaximumBytes || Bytes.size() % 4 != 0) return false;
			const size_t WordCount = Bytes.size() / sizeof(uint32_t);
			const uint32_t Version = ReadSpirVWord(Bytes, 1);
			const uint32_t IDBound = ReadSpirVWord(Bytes, 3);
			if (ReadSpirVWord(Bytes, 0) != 0x07230203 || (Version >> 16) != 1 || (Version & 0xff) > 6 ||
				IDBound == 0 || IDBound > 16 * 1024 * 1024 || ReadSpirVWord(Bytes, 4) != 0)
				return false;

			constexpr uint16_t OpMemoryModel = 14;
			constexpr uint16_t OpEntryPoint = 15;
			constexpr uint16_t OpVariable = 59;
			constexpr uint16_t OpDecorate = 71;
			constexpr uint32_t DecorationBinding = 33;
			constexpr uint32_t DecorationDescriptorSet = 34;
			constexpr uint32_t StorageClassUniform = 2;
			std::unordered_map<uint32_t, std::pair<std::optional<uint32_t>, std::optional<uint32_t>>> DecorationsByID;
			std::unordered_map<uint32_t, uint32_t> StorageClassByID;
			bool HasMemoryModel = false;
			bool HasFragmentEntryPoint = false;
			for (size_t Offset = 5; Offset < WordCount;)
			{
				const uint32_t Instruction = ReadSpirVWord(Bytes, Offset);
				const uint16_t InstructionWords = static_cast<uint16_t>(Instruction >> 16);
				const uint16_t Opcode = static_cast<uint16_t>(Instruction & 0xffff);
				if (InstructionWords == 0 || InstructionWords > WordCount - Offset) return false;
				if (Opcode == OpMemoryModel)
				{
					if (InstructionWords != 3 || HasMemoryModel) return false;
					HasMemoryModel = true;
				}
				else if (Opcode == OpEntryPoint)
				{
					if (InstructionWords < 4) return false;
					if (ReadSpirVWord(Bytes, Offset + 1) == 4) HasFragmentEntryPoint = true;
				}
				else if (Opcode == OpVariable)
				{
					if (InstructionWords < 4) return false;
					const uint32_t ResultID = ReadSpirVWord(Bytes, Offset + 2);
					const uint32_t StorageClass = ReadSpirVWord(Bytes, Offset + 3);
					if (ResultID == 0 || ResultID >= IDBound || !StorageClassByID.emplace(ResultID, StorageClass).second)
						return false;
				}
				else if (Opcode == OpDecorate)
				{
					if (InstructionWords < 3) return false;
					const uint32_t TargetID = ReadSpirVWord(Bytes, Offset + 1);
					const uint32_t Decoration = ReadSpirVWord(Bytes, Offset + 2);
					if (TargetID == 0 || TargetID >= IDBound) return false;
					if (Decoration == DecorationBinding || Decoration == DecorationDescriptorSet)
					{
						if (InstructionWords != 4) return false;
						auto& Pair = DecorationsByID[TargetID];
						auto& Value = Decoration == DecorationBinding ? Pair.first : Pair.second;
						if (Value) return false;
						Value = ReadSpirVWord(Bytes, Offset + 3);
					}
				}
				Offset += InstructionWords;
			}
			if (!HasMemoryModel || !HasFragmentEntryPoint) return false;
			if (!RequiresGraphParameterBinding) return true;
			for (const auto& [ID, Decorations] : DecorationsByID)
			{
				const auto Variable = StorageClassByID.find(ID);
				if (Variable != StorageClassByID.end() && Variable->second == StorageClassUniform &&
					Decorations.first == 256 && Decorations.second == 3)
					return true;
			}
			return false;
		}

		std::expected<std::vector<std::byte>, MaterialGraphCompileError> ReadBoundedFile(
			const std::filesystem::path& Path, size_t MaximumBytes, bool RequiresGraphParameterBinding)
		{
			std::error_code Error;
			const uintmax_t Size = std::filesystem::file_size(Path, Error);
			if (Error || Size == 0 || Size > MaximumBytes)
				return std::unexpected(Failure(MaterialGraphCompileErrorCode::OutputInvalid, "Compiler output is missing or exceeds the configured bound"));
			std::ifstream Stream(Path, std::ios::binary);
			if (!Stream) return std::unexpected(Failure(MaterialGraphCompileErrorCode::OutputInvalid, "Could not read compiler output"));
			std::vector<std::byte> Bytes(static_cast<size_t>(Size));
			Stream.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
			if (!Stream || !IsSpirV(Bytes, MaximumBytes, RequiresGraphParameterBinding))
				return std::unexpected(Failure(MaterialGraphCompileErrorCode::OutputInvalid,
					"Compiler output is not a valid fragment SPIR-V module or lacks the graph parameter binding"));
			return Bytes;
		}

		struct TempFiles final
		{
			std::filesystem::path Root;
			bool OwnsRoot = false;

			TempFiles() = default;
			TempFiles(const TempFiles&) = delete;
			TempFiles& operator=(const TempFiles&) = delete;
			TempFiles(TempFiles&& Other) noexcept : Root(std::move(Other.Root)), OwnsRoot(std::exchange(Other.OwnsRoot, false)) {}
			TempFiles& operator=(TempFiles&& Other) noexcept
			{
				if (this == &Other) return *this;
				Reset();
				Root = std::move(Other.Root);
				OwnsRoot = std::exchange(Other.OwnsRoot, false);
				return *this;
			}
			~TempFiles() { Reset(); }

			void Reset() noexcept
			{
				if (!OwnsRoot) return;
				std::error_code Ignored;
				std::filesystem::remove_all(Root, Ignored);
				OwnsRoot = false;
			}
		};
	}

	std::expected<MaterialGraphCompileIdentity, MaterialGraphCompileError> MaterialGraphCompiler::Describe(
		const MaterialGraphSource& Source, std::string_view ToolchainFingerprint)
	{
		if (ToolchainFingerprint.empty())
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"Material graph identity requires a toolchain fingerprint"));
		const auto Validation = ValidateMaterialGraphSource(Source);
		if (!Validation.IsValid())
		{
			auto Error = Failure(MaterialGraphCompileErrorCode::InvalidGraph, "Material graph validation failed");
			Error.Diagnostics = Validation.Diagnostics;
			return std::unexpected(std::move(Error));
		}
		auto Generated = BuildSource(Source);
		if (!Generated) return std::unexpected(std::move(Generated.error()));
#if defined(PF_MATERIAL_GRAPH_PBR_TEMPLATE)
		std::error_code TemplateError;
		const std::filesystem::path TemplatePath = std::filesystem::weakly_canonical(PF_MATERIAL_GRAPH_PBR_TEMPLATE, TemplateError);
		if (TemplateError || !TemplatePath.is_absolute() || !std::filesystem::is_regular_file(TemplatePath, TemplateError))
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest, "PBR material shader template is unavailable"));
		const uintmax_t TemplateSize = std::filesystem::file_size(TemplatePath, TemplateError);
		if (TemplateError || TemplateSize == 0 || TemplateSize > 1024 * 1024)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"PBR material shader template is empty or exceeds its one MiB bound"));
		std::ifstream TemplateStream(TemplatePath, std::ios::binary);
		std::string TemplateBytes(static_cast<size_t>(TemplateSize), '\0');
		TemplateStream.read(TemplateBytes.data(), static_cast<std::streamsize>(TemplateBytes.size()));
		if (!TemplateStream || TemplateBytes.find("PULSEFORGE_MATERIAL_GRAPH") == std::string::npos ||
			TemplateBytes.find("GraphMaterialBaseColor(Input.TexCoord)") == std::string::npos)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"PBR material shader template is unreadable or lacks the graph material hook"));
		AssetFingerprintBuilder TemplateFingerprintBuilder("PulseForge.MaterialGraphPbrTemplate.v1");
		TemplateFingerprintBuilder.UpdateBytes("template", std::as_bytes(std::span(TemplateBytes.data(), TemplateBytes.size())));
		const AssetContentFingerprint TemplateFingerprint = TemplateFingerprintBuilder.Finish();
		const AssetContentFingerprint Recipe = SemanticRecipe(Source, Generated->Hlsl,
			TemplateFingerprint.Algorithm + ":" + TemplateFingerprint.DigestHex, ToolchainFingerprint);
		std::vector<UUID> SourceNodes;
		SourceNodes.reserve(Generated->IR.Expressions.size());
		for (const auto& Expression : Generated->IR.Expressions) SourceNodes.push_back(Expression.SourceNode);
		return MaterialGraphCompileIdentity{ Recipe.DigestHex, std::move(Generated->Parameters), std::move(SourceNodes) };
#else
		return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
			"Graph material compilation requires the configured PBR shader template"));
#endif
	}

	std::expected<MaterialGraphCompiledArtifact, MaterialGraphCompileError> MaterialGraphCompiler::Compile(
		const MaterialGraphCompileRequest& Request)
	{
		if (Request.CancellationToken.stop_requested())
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::Cancelled, "Material compilation was cancelled before launch"));
		if (Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation))
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::StaleGeneration, "Material generation is stale before launch"));
		if (Request.Target != MaterialGraphCompileTarget::VulkanSpirV)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::UnsupportedTarget,
				"Material graph compilation currently supports only Vulkan SPIR-V"));
		if (Request.Timeout <= std::chrono::milliseconds::zero() || Request.Timeout > std::chrono::minutes(2) ||
			Request.MaximumOutputBytes < 20 || Request.MaximumOutputBytes > 64u * 1024u * 1024u || Request.ToolchainFingerprint.empty())
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest, "Compiler timeout, output bound, or toolchain fingerprint is invalid"));
		const auto Validation = ValidateMaterialGraphSource(Request.Source);
		if (!Validation.IsValid())
		{
			auto Error = Failure(MaterialGraphCompileErrorCode::InvalidGraph, "Material graph validation failed");
			Error.Diagnostics = Validation.Diagnostics;
			return std::unexpected(std::move(Error));
		}
		std::error_code PathError;
		std::filesystem::path ConfiguredExecutable = Request.CompilerExecutable;
#if defined(PF_HOST_DXC_EXECUTABLE)
		if (ConfiguredExecutable.empty()) ConfiguredExecutable = PF_HOST_DXC_EXECUTABLE;
#endif
		auto Generated = BuildSource(Request.Source);
		if (!Generated) return std::unexpected(Generated.error());
#if defined(PF_MATERIAL_GRAPH_PBR_TEMPLATE)
		std::error_code TemplateError;
		const std::filesystem::path TemplatePath = std::filesystem::weakly_canonical(PF_MATERIAL_GRAPH_PBR_TEMPLATE, TemplateError);
		if (TemplateError || !TemplatePath.is_absolute() || !std::filesystem::is_regular_file(TemplatePath, TemplateError))
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest, "PBR material shader template is unavailable"));
		const uintmax_t TemplateSize = std::filesystem::file_size(TemplatePath, TemplateError);
		if (TemplateError || TemplateSize == 0 || TemplateSize > 1024 * 1024)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest, "PBR material shader template is empty or exceeds its one MiB bound"));
		std::ifstream TemplateStream(TemplatePath, std::ios::binary);
		std::string TemplateBytes(static_cast<size_t>(TemplateSize), '\0');
		TemplateStream.read(TemplateBytes.data(), static_cast<std::streamsize>(TemplateBytes.size()));
		if (!TemplateStream || TemplateBytes.find("PULSEFORGE_MATERIAL_GRAPH") == std::string::npos ||
			TemplateBytes.find("GraphMaterialBaseColor(Input.TexCoord)") == std::string::npos)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"PBR material shader template is unreadable or lacks the graph material hook"));
		AssetFingerprintBuilder TemplateFingerprintBuilder("PulseForge.MaterialGraphPbrTemplate.v1");
		TemplateFingerprintBuilder.UpdateBytes("template", std::as_bytes(std::span(TemplateBytes.data(), TemplateBytes.size())));
		const AssetContentFingerprint TemplateFingerprint = TemplateFingerprintBuilder.Finish();
		const AssetContentFingerprint Recipe = SemanticRecipe(Request.Source, Generated->Hlsl,
			TemplateFingerprint.Algorithm + ":" + TemplateFingerprint.DigestHex, Request.ToolchainFingerprint);
#else
		return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
			"Graph material compilation requires the configured PBR shader template"));
#endif
		const DerivedDataArtifactKey ArtifactKey{ "material-graph-spirv", Recipe, 1 };
		std::vector<UUID> SourceNodes;
		SourceNodes.reserve(Generated->IR.Expressions.size());
		for (const auto& Expression : Generated->IR.Expressions) SourceNodes.push_back(Expression.SourceNode);
		DerivedDataArtifactReadResult CachedArtifact;
		if (Request.ArtifactStore)
		{
			CachedArtifact = Request.ArtifactStore->Read(ArtifactKey);
			if (CachedArtifact.Status == DerivedDataArtifactReadStatus::Hit &&
				IsSpirV(CachedArtifact.Payload, Request.MaximumOutputBytes, !Generated->Parameters.empty()))
			{
				if (Request.CancellationToken.stop_requested())
					return std::unexpected(Failure(MaterialGraphCompileErrorCode::Cancelled,
						"Material compilation was cancelled before publishing a cached artifact"));
				if (Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation))
					return std::unexpected(Failure(MaterialGraphCompileErrorCode::StaleGeneration,
						"Cached material artifact belongs to a stale generation"));
				auto Code = std::make_shared<const MaterialGraphCompiledCode>(MaterialGraphCompiledCode{
					std::move(CachedArtifact.Payload), Generated->Hlsl, Recipe.DigestHex });
				return MaterialGraphCompiledArtifact{ std::move(Code), {}, std::move(SourceNodes),
					std::move(Generated->Parameters), Request.Generation };
			}
		}
		const auto Executable = std::filesystem::weakly_canonical(ConfiguredExecutable, PathError);
		if (PathError || !Executable.is_absolute() || !std::filesystem::is_regular_file(Executable, PathError))
		{
			std::string Message = "Configured DXC executable is unavailable";
			if (Request.ArtifactStore)
			{
				Message += "; material artifact cache status=" + std::to_string(static_cast<uint32_t>(CachedArtifact.Status));
				if (!CachedArtifact.Message.empty()) Message += ": " + CachedArtifact.Message;
			}
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerUnavailable, std::move(Message)));
		}
		std::filesystem::path WorkspaceParent = Request.TemporaryDirectoryRoot;
		if (WorkspaceParent.empty()) WorkspaceParent = std::filesystem::temp_directory_path(PathError);
		if (PathError || WorkspaceParent.empty())
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"Could not resolve the compiler workspace parent directory: " + PathError.message()));
		TempFiles Temporary;
		constexpr size_t MaximumWorkspaceAttempts = 16;
		for (size_t Attempt = 0; Attempt < MaximumWorkspaceAttempts; ++Attempt)
		{
			const auto Identifier = UUID::Generate();
			if (!Identifier)
				return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
					"Could not generate a unique compiler workspace identity: " + Identifier.error().Message));
			const auto Candidate = WorkspaceParent / ("PulseForgeMaterialGraph-" + Identifier->ToString());
			PathError.clear();
			const bool Created = std::filesystem::create_directory(Candidate, PathError);
			if (Created)
			{
				Temporary.Root = Candidate;
				Temporary.OwnsRoot = true;
				break;
			}
			if (PathError)
				return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
					"Could not create isolated compiler workspace under '" + WorkspaceParent.string() + "': " + PathError.message()));
			std::error_code ExistenceError;
			if (std::filesystem::exists(Candidate, ExistenceError) && !ExistenceError) continue;
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"Could not create isolated compiler workspace under '" + WorkspaceParent.string() + "'"));
		}
		if (!Temporary.OwnsRoot)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest,
				"Could not acquire a unique compiler workspace after 16 identity collisions"));
		const auto IncludePath = Temporary.Root / "MaterialGraph.generated.hlsli";
		const auto OutputPath = Temporary.Root / "MaterialGraph.spv";
		const auto LogPath = Temporary.Root / "Compiler.log";
		{
			std::ofstream Stream(IncludePath, std::ios::binary | std::ios::trunc);
			Stream.write(Generated->Hlsl.data(), static_cast<std::streamsize>(Generated->Hlsl.size()));
			if (!Stream) return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest, "Could not write generated material graph include"));
		}
		if (Request.OnWorkspacePrepared) Request.OnWorkspacePrepared(Temporary.Root);
		if (Request.CancellationToken.stop_requested())
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::Cancelled,
				"Material compilation was cancelled before host process launch"));
		if (Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation))
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::StaleGeneration,
				"Material generation became stale before host process launch"));
		int ExitCode = -1;
		const auto Deadline = std::chrono::steady_clock::now() + Request.Timeout;
#if defined(_WIN32)
		SECURITY_ATTRIBUTES LogSecurity{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
		HANDLE Log = CreateFileW(LogPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &LogSecurity, CREATE_ALWAYS,
			FILE_ATTRIBUTE_TEMPORARY, nullptr);
		if (Log == INVALID_HANDLE_VALUE) return std::unexpected(Failure(MaterialGraphCompileErrorCode::InvalidRequest, "Could not create compiler diagnostics file"));
		STARTUPINFOW Startup{};
		Startup.cb = sizeof(Startup);
		Startup.dwFlags = STARTF_USESTDHANDLES;
		Startup.hStdOutput = Log;
		Startup.hStdError = Log;
		Startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
		std::wstring CommandLine = QuoteWindowsArgument(Executable.wstring());
		for (const auto& Argument : { L"-spirv", L"-T", L"ps_6_0", L"-E", L"PSMain", L"-D", L"PULSEFORGE_MATERIAL_GRAPH=1",
			L"-fvk-b-shift", L"256", L"0", L"-fvk-t-shift", L"0", L"0", L"-fvk-s-shift", L"128", L"0",
			L"-fvk-b-shift", L"256", L"1", L"-fvk-t-shift", L"0", L"1", L"-fvk-s-shift", L"128", L"1",
			L"-fvk-b-shift", L"256", L"2", L"-fvk-t-shift", L"0", L"2", L"-fvk-s-shift", L"128", L"2",
			L"-fvk-b-shift", L"256", L"3", L"-fvk-t-shift", L"0", L"3", L"-fvk-s-shift", L"128", L"3",
			L"-I", Temporary.Root.c_str(), L"-fspv-target-env=vulkan1.3", L"-O3", L"-WX", L"-Fo" })
			CommandLine += L" " + QuoteWindowsArgument(Argument);
		CommandLine += L" " + QuoteWindowsArgument(OutputPath.wstring()) + L" " + QuoteWindowsArgument(TemplatePath.wstring());
		PROCESS_INFORMATION Process{};
		const BOOL Started = CreateProcessW(Executable.c_str(), CommandLine.data(), nullptr, nullptr, TRUE,
			CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr, Temporary.Root.c_str(), &Startup, &Process);
		CloseHandle(Log);
		if (!Started) return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerUnavailable, "Could not start configured DXC"));
		if (Request.OnDxcProcessLaunched) Request.OnDxcProcessLaunched();
		bool TimedOut = false;
		bool Cancelled = false;
		bool Stale = false;
		for (;;)
		{
			const DWORD WaitResult = WaitForSingleObject(Process.hProcess, 20);
			if (WaitResult == WAIT_OBJECT_0) break;
			if (WaitResult != WAIT_TIMEOUT)
			{
				TerminateProcess(Process.hProcess, 1);
				WaitForSingleObject(Process.hProcess, INFINITE);
				CloseHandle(Process.hThread);
				CloseHandle(Process.hProcess);
				return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerFailed,
					"Could not observe DXC process completion; the child was terminated"));
			}
			std::error_code SizeError;
			const auto LogSize = std::filesystem::file_size(LogPath, SizeError);
			const bool LogOverBudget = !SizeError && LogSize > 1024 * 1024;
			SizeError.clear();
			const auto OutputSize = std::filesystem::file_size(OutputPath, SizeError);
			const bool OutputOverBudget = !SizeError && OutputSize > Request.MaximumOutputBytes;
			if (LogOverBudget || OutputOverBudget ||
				Request.CancellationToken.stop_requested() || std::chrono::steady_clock::now() >= Deadline ||
				(Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation)))
			{
				Cancelled = Request.CancellationToken.stop_requested();
				Stale = !Cancelled && Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation);
				TimedOut = !Cancelled && !Stale && std::chrono::steady_clock::now() >= Deadline;
				TerminateProcess(Process.hProcess, 1);
				WaitForSingleObject(Process.hProcess, INFINITE);
				break;
			}
		}
		DWORD Exit = 1;
		GetExitCodeProcess(Process.hProcess, &Exit);
		ExitCode = static_cast<int>(Exit);
		CloseHandle(Process.hThread);
		CloseHandle(Process.hProcess);
		if (Cancelled) return std::unexpected(Failure(MaterialGraphCompileErrorCode::Cancelled, "DXC process was cancelled and terminated"));
		if (Stale) return std::unexpected(Failure(MaterialGraphCompileErrorCode::StaleGeneration, "DXC result belongs to a stale material generation"));
		if (TimedOut) return std::unexpected(Failure(MaterialGraphCompileErrorCode::TimedOut, "DXC exceeded its time budget and was terminated"));
#else
		posix_spawn_file_actions_t Actions;
		if (posix_spawn_file_actions_init(&Actions) != 0)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerUnavailable, "Could not initialize DXC process redirection"));
		struct ActionsGuard final { posix_spawn_file_actions_t* Actions; ~ActionsGuard() { posix_spawn_file_actions_destroy(Actions); } } ActionsScope{ &Actions };
		if (posix_spawn_file_actions_addopen(&Actions, STDOUT_FILENO, LogPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600) != 0 ||
			posix_spawn_file_actions_adddup2(&Actions, STDOUT_FILENO, STDERR_FILENO) != 0)
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerUnavailable, "Could not redirect DXC diagnostics"));
		std::vector<std::string> ArgumentStorage{
			Executable.string(), "-spirv", "-T", "ps_6_0", "-E", "PSMain", "-D", "PULSEFORGE_MATERIAL_GRAPH=1",
			"-fvk-b-shift", "256", "0", "-fvk-t-shift", "0", "0", "-fvk-s-shift", "128", "0",
			"-fvk-b-shift", "256", "1", "-fvk-t-shift", "0", "1", "-fvk-s-shift", "128", "1",
			"-fvk-b-shift", "256", "2", "-fvk-t-shift", "0", "2", "-fvk-s-shift", "128", "2",
			"-fvk-b-shift", "256", "3", "-fvk-t-shift", "0", "3", "-fvk-s-shift", "128", "3",
			"-I", Temporary.Root.string(), "-fspv-target-env=vulkan1.3", "-O3", "-WX", "-Fo", OutputPath.string(),
			TemplatePath.string()
		};
		std::vector<char*> Arguments;
		Arguments.reserve(ArgumentStorage.size() + 1);
		for (auto& Argument : ArgumentStorage) Arguments.push_back(Argument.data());
		Arguments.push_back(nullptr);
		pid_t Child = -1;
		const int SpawnError = posix_spawn(&Child, Executable.c_str(), &Actions, nullptr, Arguments.data(), environ);
		if (SpawnError != 0) return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerUnavailable, "Could not start configured DXC"));
		if (Request.OnDxcProcessLaunched) Request.OnDxcProcessLaunched();
		bool TimedOut = false;
		bool Cancelled = false;
		bool Stale = false;
		bool OverBudget = false;
		int Status = 0;
		for (;;)
		{
			const pid_t Waited = waitpid(Child, &Status, WNOHANG);
			if (Waited == Child) break;
			if (Waited < 0 && errno != EINTR)
			{
				const int WaitError = errno;
				if (WaitError != ECHILD)
				{
					kill(Child, SIGKILL);
					while (waitpid(Child, &Status, 0) < 0 && errno == EINTR) {}
				}
				return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerFailed, "Could not observe DXC process completion"));
			}
			std::error_code SizeError;
			const uintmax_t LogSize = std::filesystem::file_size(LogPath, SizeError);
			if (!SizeError && LogSize > 1024 * 1024) OverBudget = true;
			SizeError.clear();
			const uintmax_t OutputSize = std::filesystem::file_size(OutputPath, SizeError);
			if (!SizeError && OutputSize > Request.MaximumOutputBytes) OverBudget = true;
			Cancelled = Request.CancellationToken.stop_requested();
			Stale = !Cancelled && Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation);
			TimedOut = !Cancelled && !Stale && std::chrono::steady_clock::now() >= Deadline;
			if (Cancelled || Stale || TimedOut || OverBudget)
			{
				kill(Child, SIGKILL);
				while (waitpid(Child, &Status, 0) < 0 && errno == EINTR) {}
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		if (Cancelled) return std::unexpected(Failure(MaterialGraphCompileErrorCode::Cancelled, "DXC process was cancelled and terminated"));
		if (Stale) return std::unexpected(Failure(MaterialGraphCompileErrorCode::StaleGeneration, "DXC result belongs to a stale material generation"));
		if (TimedOut) return std::unexpected(Failure(MaterialGraphCompileErrorCode::TimedOut, "DXC exceeded its time budget and was terminated"));
		if (OverBudget) return std::unexpected(Failure(MaterialGraphCompileErrorCode::OutputInvalid, "DXC exceeded a diagnostics or SPIR-V output bound and was terminated"));
		if (!WIFEXITED(Status)) return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerFailed, "DXC terminated abnormally"));
		ExitCode = WEXITSTATUS(Status);
#endif
		std::ifstream LogStream(LogPath, std::ios::binary);
		std::string Diagnostics((std::istreambuf_iterator<char>(LogStream)), std::istreambuf_iterator<char>());
		if (Diagnostics.size() > 1024 * 1024) Diagnostics.resize(1024 * 1024);
		if (ExitCode != 0) return std::unexpected(Failure(MaterialGraphCompileErrorCode::CompilerFailed, "DXC failed: " + Diagnostics));
		if (Request.CancellationToken.stop_requested())
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::Cancelled, "DXC completed after cancellation"));
		if (Request.IsGenerationCurrent && !Request.IsGenerationCurrent(Request.Generation))
			return std::unexpected(Failure(MaterialGraphCompileErrorCode::StaleGeneration, "DXC completed for a stale material generation"));
		auto SpirV = ReadBoundedFile(OutputPath, Request.MaximumOutputBytes, !Generated->Parameters.empty());
		if (!SpirV) return std::unexpected(SpirV.error());
		if (Request.ArtifactStore)
		{
			const auto Stored = Request.ArtifactStore->Write(ArtifactKey, *SpirV);
			if (Stored.Status != DerivedDataArtifactWriteStatus::Written &&
				Stored.Status != DerivedDataArtifactWriteStatus::ExistingValid)
			{
				if (!Diagnostics.empty() && Diagnostics.back() != '\n') Diagnostics.push_back('\n');
				Diagnostics += "Material graph artifact cache write failed: " + Stored.Message;
			}
		}
		auto Code = std::make_shared<const MaterialGraphCompiledCode>(MaterialGraphCompiledCode{
			std::move(*SpirV), Generated->Hlsl, Recipe.DigestHex });
		return MaterialGraphCompiledArtifact{ std::move(Code), std::move(Diagnostics),
			std::move(SourceNodes), std::move(Generated->Parameters), Request.Generation };
	}
}
