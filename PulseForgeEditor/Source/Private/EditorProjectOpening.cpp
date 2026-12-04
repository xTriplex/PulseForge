#include "Editor/EditorProjectOpening.h"

#include "Assets/AssetEditTransaction.h"
#include "Assets/AssetOperations.h"
#include "Assets/GltfMeshImporter.h"
#include "Assets/MaterialAssetService.h"
#include "Assets/Project.h"
#include "Assets/SceneAssetService.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <glm/gtc/quaternion.hpp>
#include <span>
#include <string_view>
#include <string>
#include <utility>
#include <vector>

namespace PulseForgeEditor
{
	namespace
	{
		std::string PathToUtf8(const std::filesystem::path& Path)
		{
			const std::u8string Encoded = Path.u8string();
			return std::string(reinterpret_cast<const char*>(Encoded.data()), Encoded.size());
		}

		PreparedEditorProject MakePreparedProject(PulseForge::Project&& Project)
		{
			return { std::move(Project), {}, {}, {}, {}, false };
		}

		void AppendLittleEndianFloat(std::string& Buffer, float Value)
		{
			const uint32_t Bits = std::bit_cast<uint32_t>(Value);
			for (unsigned Shift = 0; Shift < 32; Shift += 8)
				Buffer.push_back(static_cast<char>((Bits >> Shift) & 0xff));
		}

		void AppendLittleEndianU16(std::string& Buffer, uint16_t Value)
		{
			Buffer.push_back(static_cast<char>(Value & 0xff));
			Buffer.push_back(static_cast<char>((Value >> 8) & 0xff));
		}

		std::string EncodeBase64(std::string_view Bytes)
		{
			static constexpr std::string_view Alphabet =
				"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
			std::string Encoded;
			Encoded.reserve(((Bytes.size() + 2) / 3) * 4);
			for (size_t Index = 0; Index < Bytes.size(); Index += 3)
			{
				const uint32_t First = static_cast<uint8_t>(Bytes[Index]);
				const uint32_t Second = Index + 1 < Bytes.size() ? static_cast<uint8_t>(Bytes[Index + 1]) : 0;
				const uint32_t Third = Index + 2 < Bytes.size() ? static_cast<uint8_t>(Bytes[Index + 2]) : 0;
				const uint32_t Value = (First << 16) | (Second << 8) | Third;
				Encoded.push_back(Alphabet[(Value >> 18) & 0x3f]);
				Encoded.push_back(Alphabet[(Value >> 12) & 0x3f]);
				Encoded.push_back(Index + 1 < Bytes.size() ? Alphabet[(Value >> 6) & 0x3f] : '=');
				Encoded.push_back(Index + 2 < Bytes.size() ? Alphabet[Value & 0x3f] : '=');
			}
			return Encoded;
		}

		std::string MakeStarterCubeGltf()
		{
			struct CubeFace final
			{
				std::array<std::array<float, 3>, 4> Positions;
				std::array<float, 3> Normal;
			};
			static constexpr std::array<CubeFace, 6> Faces = {
				CubeFace{ { { { -1.0f, -1.0f, 1.0f }, { 1.0f, -1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { -1.0f, 1.0f, 1.0f } } },
					{ 0.0f, 0.0f, 1.0f } },
				CubeFace{ { { { 1.0f, -1.0f, -1.0f }, { -1.0f, -1.0f, -1.0f }, { -1.0f, 1.0f, -1.0f },
					{ 1.0f, 1.0f, -1.0f } } }, { 0.0f, 0.0f, -1.0f } },
				CubeFace{ { { { 1.0f, -1.0f, 1.0f }, { 1.0f, -1.0f, -1.0f }, { 1.0f, 1.0f, -1.0f },
					{ 1.0f, 1.0f, 1.0f } } }, { 1.0f, 0.0f, 0.0f } },
				CubeFace{ { { { -1.0f, -1.0f, -1.0f }, { -1.0f, -1.0f, 1.0f }, { -1.0f, 1.0f, 1.0f },
					{ -1.0f, 1.0f, -1.0f } } }, { -1.0f, 0.0f, 0.0f } },
				CubeFace{ { { { -1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, -1.0f },
					{ -1.0f, 1.0f, -1.0f } } }, { 0.0f, 1.0f, 0.0f } },
				CubeFace{ { { { -1.0f, -1.0f, -1.0f }, { 1.0f, -1.0f, -1.0f }, { 1.0f, -1.0f, 1.0f },
					{ -1.0f, -1.0f, 1.0f } } }, { 0.0f, -1.0f, 0.0f } }
			};

			std::string Positions;
			std::string Normals;
			std::string Indices;
			Positions.reserve(24 * 3 * sizeof(float));
			Normals.reserve(24 * 3 * sizeof(float));
			Indices.reserve(36 * sizeof(uint16_t));
			for (size_t FaceIndex = 0; FaceIndex < Faces.size(); ++FaceIndex)
			{
				const CubeFace& Face = Faces[FaceIndex];
				for (const auto& Position : Face.Positions)
				{
					for (const float Value : Position) AppendLittleEndianFloat(Positions, Value);
					for (const float Value : Face.Normal) AppendLittleEndianFloat(Normals, Value);
				}
				const uint16_t First = static_cast<uint16_t>(FaceIndex * Face.Positions.size());
				for (const uint16_t LocalIndex : { uint16_t{ 0 }, uint16_t{ 1 }, uint16_t{ 2 },
						 uint16_t{ 0 }, uint16_t{ 2 }, uint16_t{ 3 } })
					AppendLittleEndianU16(Indices, static_cast<uint16_t>(First + LocalIndex));
			}

			const std::string Buffer = Positions + Normals + Indices;
			return std::string(R"({"asset":{"version":"2.0","generator":"PulseForge 3D Starter"},"buffers":[{"byteLength":648,"uri":"data:application/octet-stream;base64,)") +
				EncodeBase64(Buffer) +
				R"("}],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":288},{"buffer":0,"byteOffset":288,"byteLength":288},{"buffer":0,"byteOffset":576,"byteLength":72}],"accessors":[{"bufferView":0,"componentType":5126,"count":24,"type":"VEC3","min":[-1,-1,-1],"max":[1,1,1]},{"bufferView":1,"componentType":5126,"count":24,"type":"VEC3"},{"bufferView":2,"componentType":5123,"count":36,"type":"SCALAR","min":[0],"max":[23]}],"meshes":[{"name":"Starter Cube","primitives":[{"attributes":{"POSITION":0,"NORMAL":1},"indices":2}]}]})";
		}

		bool EnsureStarterAssetDirectory(
			const std::filesystem::path& Directory,
			std::vector<std::filesystem::path>& CreatedDirectories,
			std::string& Failure)
		{
			std::error_code Error;
			const auto Existing = std::filesystem::symlink_status(Directory, Error);
			if (!Error && Existing.type() != std::filesystem::file_type::not_found)
			{
				if (!std::filesystem::is_directory(Existing) || std::filesystem::is_symlink(Existing))
				{
					Failure = "Starter asset folder is not a regular directory: " + PathToUtf8(Directory);
					return false;
				}
				return true;
			}
			if (Error && Error != std::errc::no_such_file_or_directory)
			{
				Failure = "Could not inspect starter asset folder " + PathToUtf8(Directory) + ": " + Error.message();
				return false;
			}

			Error.clear();
			if (!std::filesystem::create_directory(Directory, Error) && Error)
			{
				Failure = "Could not create starter asset folder " + PathToUtf8(Directory) + ": " + Error.message();
				return false;
			}
			const auto Created = std::filesystem::symlink_status(Directory, Error);
			if (Error || !std::filesystem::is_directory(Created) || std::filesystem::is_symlink(Created))
			{
				Failure = "Starter asset folder could not be verified as a regular directory: " + PathToUtf8(Directory);
				return false;
			}
			CreatedDirectories.push_back(Directory);
			return true;
		}

		struct PreparedStarterScene final
		{
			std::unique_ptr<PulseForge::Scene> Scene;
			std::string Warning;
		};

		std::expected<PreparedStarterScene, std::string> MakeStarterScene(PulseForge::Project& Project)
		{
			using namespace PulseForge;
			AssetRegistry& Registry = Project.GetAssetRegistry();
			const std::filesystem::path ProjectRoot = Project.GetRootPath();
			std::vector<AssetID> CreatedAssets;
			std::vector<std::filesystem::path> CreatedDirectories;
			std::string Warning;
			const auto Rollback = [&]()
			{
				std::string CleanupErrors;
				for (auto It = CreatedAssets.rbegin(); It != CreatedAssets.rend(); ++It)
				{
					if (auto Deleted = AssetOperations::Delete(Registry, ProjectRoot, *It); !Deleted)
					{
						if (!CleanupErrors.empty()) CleanupErrors += "; ";
						CleanupErrors += "Could not remove partial starter asset " + It->ToString() + ": " + Deleted.error().Message;
					}
				}
				for (auto It = CreatedDirectories.rbegin(); It != CreatedDirectories.rend(); ++It)
				{
					std::error_code DirectoryError;
					std::filesystem::remove(*It, DirectoryError);
					if (DirectoryError)
					{
						if (!CleanupErrors.empty()) CleanupErrors += "; ";
						CleanupErrors += "Could not remove empty starter folder " + PathToUtf8(*It) + ": " + DirectoryError.message();
					}
				}
				return CleanupErrors;
			};
			const auto Fail = [&](std::string Message) -> std::expected<PreparedStarterScene, std::string>
			{
				const std::string CleanupErrors = Rollback();
				if (!CleanupErrors.empty()) Message += " " + CleanupErrors;
				return std::unexpected(std::move(Message));
			};
			std::string DirectoryFailure;
			if (!EnsureStarterAssetDirectory(ProjectRoot / "Assets" / "Models", CreatedDirectories, DirectoryFailure) ||
				!EnsureStarterAssetDirectory(ProjectRoot / "Assets" / "Materials", CreatedDirectories, DirectoryFailure))
				return Fail(std::move(DirectoryFailure));

			const std::string Gltf = MakeStarterCubeGltf();
			const auto MeshResult = AssetOperations::CreateAssetFromBytes(
				Registry, ProjectRoot,
				std::as_bytes(std::span<const char>(Gltf.data(), Gltf.size())),
				std::filesystem::path("Assets") / "Models" / "StarterCube.gltf");
			if (!MeshResult && !MeshResult.error().CommittedAsset)
				return Fail("Could not create the starter cube mesh: " + MeshResult.error().Message);
			const AssetRecord Mesh = MeshResult ? *MeshResult : *MeshResult.error().CommittedAsset;
			CreatedAssets.push_back(Mesh.ID);
			if (!MeshResult) Warning = "Starter mesh committed with cleanup warning: " + MeshResult.error().Message;

			MaterialAssetDesc StarterMaterial;
			StarterMaterial.BaseColorFactor = { 0.18f, 0.42f, 0.72f, 1.0f };
			StarterMaterial.MetallicFactor = 0.0f;
			StarterMaterial.RoughnessFactor = 0.72f;
			const auto MaterialResult = MaterialAssetService::Create(
				Registry, ProjectRoot, std::filesystem::path("Assets") / "Materials" / "Starter.material", StarterMaterial);
			if (!MaterialResult && !MaterialResult.error().CommittedAsset)
				return Fail("Could not create the starter material: " + MaterialResult.error().Message);
			const AssetRecord Material = MaterialResult ? *MaterialResult : *MaterialResult.error().CommittedAsset;
			CreatedAssets.push_back(Material.ID);
			if (!MaterialResult)
			{
				if (!Warning.empty()) Warning += " ";
				Warning += "Starter material committed with cleanup warning: " + MaterialResult.error().Message;
			}

			PreparedStarterScene Result{ std::make_unique<Scene>(), std::move(Warning) };
			const auto CameraEntity = Result.Scene->CreateEntity("Starter Camera");
			const auto LightEntity = Result.Scene->CreateEntity("Key Light");
			const auto GroundEntity = Result.Scene->CreateEntity("Ground");
			const auto CubeEntity = Result.Scene->CreateEntity("Starter Cube");
			if (!CameraEntity || !LightEntity || !GroundEntity || !CubeEntity)
				return Fail("Could not create the starter scene entities.");

			TransformComponent CameraTransform;
			CameraTransform.Translation = { 0.0f, 4.2f, 9.0f };
			CameraTransform.Rotation = glm::quat(std::cos(0.20943951f), -std::sin(0.20943951f), 0.0f, 0.0f);
			CameraComponent Camera;
			Camera.IsPrimary = true;
			Camera.VerticalFieldOfViewRadians = 0.87266463f;
			Camera.NearClipPlane = 0.05f;
			Camera.FarClipPlane = 100.0f;
			if (!CameraEntity->SetTransform(CameraTransform) || !CameraEntity->SetCamera(Camera))
				return Fail("Could not configure the starter camera.");

			TransformComponent LightTransform;
			LightTransform.Translation = { -3.0f, 7.0f, 4.0f };
			LightTransform.Rotation = glm::quat(std::cos(0.34906585f), -std::sin(0.34906585f), 0.0f, 0.0f);
			DirectionalLightComponent Light;
			Light.Color = { 1.0f, 0.96f, 0.9f };
			Light.Intensity = 2.5f;
			Light.ShadowDistance = 35.0f;
			if (!LightEntity->SetTransform(LightTransform) || !LightEntity->SetDirectionalLight(Light))
				return Fail("Could not configure the starter light.");

			const auto MakeMeshRenderer = [&Mesh, &Material]()
			{
				MeshRendererComponent Renderer;
				Renderer.MeshAsset = Mesh.ID;
				Renderer.MaterialAsset = Material.ID;
				return Renderer;
			};
			TransformComponent GroundTransform;
			GroundTransform.Translation = { 0.0f, -0.1f, 0.0f };
			GroundTransform.Scale = { 8.0f, 0.2f, 8.0f };
			TransformComponent CubeTransform;
			CubeTransform.Translation = { 0.0f, 1.05f, 0.0f };
			if (!GroundEntity->SetTransform(GroundTransform) || !GroundEntity->SetMeshRenderer(MakeMeshRenderer()) ||
				!CubeEntity->SetTransform(CubeTransform) || !CubeEntity->SetMeshRenderer(MakeMeshRenderer()))
				return Fail("Could not configure the starter ground and cube.");

			const auto Imported = GltfMeshImporter::ImportStaticPrimitive(Mesh.ID, ProjectRoot, Registry);
			if (!Imported || Imported->Vertices.empty() || Imported->Indices.empty())
				return Fail("The generated starter cube did not pass the glTF importer: " +
					(Imported ? std::string("the mesh has no drawable geometry") : Imported.error().Message));
			return Result;
		}
	} // namespace

	std::expected<PreparedEditorProject, EditorProjectPreparationError> PrepareEditorProjectOpen(
		const std::filesystem::path& ProjectFile, PulseForge::DiagnosticRecorder* Diagnostics)
	{
		std::error_code PathError;
		const std::filesystem::path AbsoluteProjectFile = std::filesystem::absolute(ProjectFile, PathError).lexically_normal();
		if (PathError)
			return std::unexpected(
				EditorProjectPreparationError{ "Project path could not be resolved before transaction recovery: " + PathError.message() });
		std::ifstream ProjectInput(AbsoluteProjectFile, std::ios::binary);
		if (!ProjectInput)
			return std::unexpected(
				EditorProjectPreparationError{ "Project could not be opened: metadata could not be read before transaction recovery." });
		ProjectInput.seekg(0, std::ios::end);
		const std::streamoff ProjectLength = ProjectInput.tellg();
		if (ProjectLength < 0 || static_cast<uint64_t>(ProjectLength) > PulseForge::ProjectSerializer::MaximumDocumentBytes)
			return std::unexpected(EditorProjectPreparationError{ "Project metadata exceeds its bounded recovery identity read." });
		std::string ProjectText(static_cast<size_t>(ProjectLength), '\0');
		ProjectInput.seekg(0, std::ios::beg);
		if (!ProjectText.empty() && !ProjectInput.read(ProjectText.data(), static_cast<std::streamsize>(ProjectText.size())))
			return std::unexpected(
				EditorProjectPreparationError{ "Project metadata changed or could not be read completely before recovery." });
		auto ProjectDescription = PulseForge::ProjectSerializer::Deserialize(ProjectText);
		if (!ProjectDescription)
			return std::unexpected(EditorProjectPreparationError{
				"Project could not be opened: identity could not be validated before transaction recovery: " +
				ProjectDescription.error().Message });
		const std::filesystem::path ProjectRoot = AbsoluteProjectFile.parent_path();
		if (auto Recovered = PulseForge::AssetEditTransaction::RecoverInterruptedTransactions(ProjectRoot, ProjectDescription->ID);
			!Recovered)
		{
			std::string Message = "An interrupted asset edit requires recovery before the project can open";
			if (!Recovered.error().Path.empty()) Message += " at " + PathToUtf8(Recovered.error().Path);
			Message += ": " + Recovered.error().Message;
			if (Recovered.error().RecoveryPath) Message += " Recovery data: " + PathToUtf8(*Recovered.error().RecoveryPath);
			return std::unexpected(EditorProjectPreparationError{ std::move(Message) });
		}

		auto OpenedProject = PulseForge::Project::Open(ProjectFile, Diagnostics);
		if (!OpenedProject)
			return std::unexpected(EditorProjectPreparationError{ "Project could not be opened: " + OpenedProject.error().Message });

		PreparedEditorProject Result = MakePreparedProject(std::move(*OpenedProject));
		if (const auto StartupScene = Result.Project.GetDescription().StartScene)
		{
			Result.StartupScene = std::make_unique<PulseForge::Scene>();
			const auto Loaded = PulseForge::SceneAssetService::Load(
				*StartupScene,
				Result.Project.GetRootPath(),
				Result.Project.GetAssetRegistry(),
				*Result.StartupScene,
				Diagnostics);
			if (Loaded)
				Result.StartupSceneAsset = *StartupScene;
			else
			{
				Result.StartupSceneWarning =
					"Project opened, but its startup scene could not be loaded: " + Loaded.error().Message;
				Result.StartupScene.reset();
			}
		}

		return Result;
	}

	std::expected<PreparedEditorProject, EditorProjectPreparationError> PrepareEditorProjectCreation(
		const std::filesystem::path& ProjectFile,
		EditorProjectCreationTemplate Template)
	{
		if (Template != EditorProjectCreationTemplate::Empty && Template != EditorProjectCreationTemplate::Starter3D)
			return std::unexpected(EditorProjectPreparationError{ "The selected project template is not supported." });

		const std::string ProjectName = PathToUtf8(ProjectFile.stem());
		auto CreatedProject = PulseForge::Project::Create(ProjectFile, ProjectName);
		if (!CreatedProject)
			return std::unexpected(EditorProjectPreparationError{ "Project creation failed: " + CreatedProject.error().Message });

		PreparedEditorProject Result = MakePreparedProject(std::move(*CreatedProject));
		Result.StartupScene = std::make_unique<PulseForge::Scene>();
		std::string StarterFailure;
		if (Template == EditorProjectCreationTemplate::Starter3D)
		{
			auto Starter = MakeStarterScene(Result.Project);
			if (Starter)
			{
				Result.StartupScene = std::move(Starter->Scene);
				Result.StartupSceneWarning = std::move(Starter->Warning);
			}
			else StarterFailure = "The project was created, but the 3D starter could not be prepared: " + Starter.error();
		}
		const std::filesystem::path MainScenePath = std::filesystem::path("Assets") / "Main.scene";
		auto MainScene = PulseForge::SceneAssetService::Create(
			Result.Project.GetAssetRegistry(), Result.Project.GetRootPath(), MainScenePath, *Result.StartupScene);
		if (!MainScene)
		{
			if (MainScene.error().CommittedAsset)
			{
				Result.StartupSceneAsset = MainScene.error().CommittedAsset->ID;
				Result.SaveStartupSceneOnCommit = true;
				Result.StartupSceneWarning =
					"Project and Main.scene were created, but temporary cleanup needs attention: " + MainScene.error().Message;
				if (MainScene.error().RecoveryPath)
					Result.StartupSceneWarning += " Recovery data: " + PathToUtf8(*MainScene.error().RecoveryPath);
				if (!StarterFailure.empty()) Result.StartupSceneError = std::move(StarterFailure);
			}
			else
			{
				Result.StartupScene.reset();
				Result.StartupSceneError = "Project was created, but its initial scene could not be created: " + MainScene.error().Message;
				if (!StarterFailure.empty()) Result.StartupSceneError += " " + StarterFailure;
			}
			return Result;
		}

		Result.StartupSceneAsset = MainScene->ID;
		Result.SaveStartupSceneOnCommit = true;
		Result.StartupSceneError = std::move(StarterFailure);
		return Result;
	}

	std::optional<std::string> CommitPreparedProjectSettings(PreparedEditorProject& Prepared)
	{
		if (!Prepared.SaveStartupSceneOnCommit || !Prepared.StartupSceneAsset) return std::nullopt;

		Prepared.SaveStartupSceneOnCommit = false;
		if (auto SetStartScene = Prepared.Project.SetStartScene(Prepared.StartupSceneAsset); !SetStartScene)
		{
			std::string Message = "Project and scene are open, but the startup scene could not be saved: " + SetStartScene.error().Message;
			if (!Prepared.StartupSceneWarning.empty()) Message += " Scene creation also needs attention: " + Prepared.StartupSceneWarning;
			return Message;
		}
		return std::nullopt;
	}
}
