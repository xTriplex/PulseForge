if(BUILD_TESTING)
	if(CMAKE_CONFIGURATION_TYPES)
		set(PULSEFORGE_TEST_MULTI_CONFIG ON)
	else()
		set(PULSEFORGE_TEST_MULTI_CONFIG OFF)
	endif()
	add_test(NAME PulseForge.CMake.CustomConfigurationInitialization
		COMMAND "${CMAKE_COMMAND}"
			"-DPULSEFORGE_BUILD_TREE=${CMAKE_BINARY_DIR}"
			"-DPULSEFORGE_CONFIGURATION_PROBE_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/CustomConfigurationProbe"
			"-DPULSEFORGE_CONFIGURATION_INITIALIZER=${CMAKE_CURRENT_SOURCE_DIR}/CMake/PulseForgeConfigurations.cmake"
			"-DPULSEFORGE_CONFIGURATION_POLICY=${CMAKE_CURRENT_SOURCE_DIR}/CMake/PulseForgeConfigurationPolicy.cmake"
			"-DPULSEFORGE_CONFIGURATION_PROBE_BINARY=${CMAKE_CURRENT_BINARY_DIR}/Tests/CustomConfigurationInitialization"
			"-DPULSEFORGE_TEST_GENERATOR=${CMAKE_GENERATOR}"
			"-DPULSEFORGE_TEST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
			"-DPULSEFORGE_TEST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
			"-DPULSEFORGE_TEST_MULTI_CONFIG=${PULSEFORGE_TEST_MULTI_CONFIG}"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/TestCustomConfigurationInitialization.cmake")
	add_test(NAME PulseForge.CMake.PlayerTemplateGeneration
		COMMAND "${CMAKE_COMMAND}"
			"-DPF_TEST_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
			"-DPF_TEST_LUA_SOURCE_DIR=${PULSEFORGE_LUA_SOURCE_DIR}"
			"-DPF_TEST_NVRHI_SOURCE_DIR=${pulseforgenvrhi_SOURCE_DIR}"
			"-DPF_TEST_TRACY_SOURCE_DIR=${PROJECT_SOURCE_DIR}/PulseForge/Vendor/tracy"
			"-DPF_TEST_WRITER=${CMAKE_CURRENT_SOURCE_DIR}/CMake/PulseForgeWritePlayerTemplate.cmake"
			"-DPF_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/Tests/PlayerTemplateGeneration"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/TestPlayerTemplateGeneration.cmake")

	if(PULSEFORGE_SAMPLE_RENDERER STREQUAL "Vulkan" OR
		(PULSEFORGE_BUILD_EDITOR AND PULSEFORGE_EDITOR_RENDERER STREQUAL "Vulkan"))
		add_test(NAME PulseForge.RuntimeAssetDeployment
			COMMAND "${CMAKE_COMMAND}"
				"-DPULSEFORGE_FIXTURE_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/RuntimeAssetDeploymentFixture"
				"-DPULSEFORGE_TEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/Tests/RuntimeAssetDeployment"
				"-DPULSEFORGE_TEST_GENERATOR=${CMAKE_GENERATOR}"
				"-DPULSEFORGE_TEST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
				"-DPULSEFORGE_TEST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
				"-DPULSEFORGE_TEST_CONFIGURATION=$<CONFIG>"
				"-DPULSEFORGE_DEPLOYMENT_MODULE=${CMAKE_CURRENT_SOURCE_DIR}/CMake/PulseForgeAssetDeployment.cmake"
				-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/TestRuntimeAssetDeployment.cmake")
		add_test(NAME PulseForge.ShaderDeployment
			COMMAND "${CMAKE_COMMAND}"
				"-DPULSEFORGE_FIXTURE_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/ShaderDeploymentFixture"
				"-DPULSEFORGE_TEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/Tests/ShaderDeployment"
				"-DPULSEFORGE_TEST_GENERATOR=${CMAKE_GENERATOR}"
				"-DPULSEFORGE_TEST_GENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
				"-DPULSEFORGE_TEST_GENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
				"-DPULSEFORGE_DEPLOYMENT_MODULE=${CMAKE_CURRENT_SOURCE_DIR}/CMake/PulseForgeShaderDeployment.cmake"
				-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/TestShaderDeployment.cmake")
	endif()

	if(NOT PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_test(NAME PulseForge.CMakeBuildMode
			COMMAND "${CMAKE_COMMAND}"
				"-DPULSEFORGE_TARGET_SYSTEM_NAME=${CMAKE_SYSTEM_NAME}"
				"-DPULSEFORGE_BUILD_TREE=${CMAKE_BINARY_DIR}"
				"-DPULSEFORGE_BUILD_EDITOR=${PULSEFORGE_BUILD_EDITOR}"
				"-DPULSEFORGE_BUILD_CORE_ONLY=${PULSEFORGE_BUILD_CORE_ONLY}"
				-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/CheckNormalBuildMode.cmake")
	endif()

	add_executable(PulseForgeRendererTests
		Tests/PulseForgeRendererTests.cpp
		Tests/AssetCacheInventoryStatsTests.cpp
		Tests/RendererPolicyTests.cpp
		Tests/RendererContractTests.cpp
		Tests/RendererTests.cpp
	)
	target_include_directories(PulseForgeRendererTests PRIVATE Tests)
	target_link_libraries(PulseForgeRendererTests PRIVATE PulseForgeRenderer PulseForgeScene nvrhi_vk nvrhi Vulkan-Headers)
	add_test(NAME PulseForge.Renderer COMMAND PulseForgeRendererTests)

	add_executable(PulseForgeRenderMathTests
		Tests/PulseForgeRenderMathTests.cpp
		Tests/RenderMathTests.cpp
	)
	target_include_directories(PulseForgeRenderMathTests PRIVATE Tests)
	target_link_libraries(PulseForgeRenderMathTests PRIVATE PulseForgeRenderMath)
	add_test(NAME PulseForge.RenderMath COMMAND PulseForgeRenderMathTests)

	add_executable(PulseForgeGpuValidationAnalysisTests
		Tests/PulseForgeGpuValidationAnalysisTests.cpp
		Tests/GpuValidation/PointShadowImageAnalysisTests.cpp
		Tests/GpuValidation/TransparencyImageAnalysisTests.cpp
	)
	target_include_directories(PulseForgeGpuValidationAnalysisTests PRIVATE Tests)
	target_link_libraries(PulseForgeGpuValidationAnalysisTests PRIVATE PulseForgeGpuValidationAnalysis)
	add_test(NAME PulseForge.GpuValidationAnalysis COMMAND PulseForgeGpuValidationAnalysisTests)

	add_executable(PulseForgeSceneTests
		Tests/PulseForgeSceneTests.cpp
		Tests/SceneTests.cpp
		Tests/PropertyMetadataTests.cpp
		Tests/ScriptPropertyMetadataTests.cpp
		Tests/RuntimeUITests.cpp
	)
	target_include_directories(PulseForgeSceneTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_link_libraries(PulseForgeSceneTests PRIVATE
		PulseForgeScene PulseForgeSceneSerialization PulseForgeRenderMath PulseForgePhysics PulseForgeInput)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeSceneTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.Scene COMMAND PulseForgeSceneTests)
	add_executable(PulseForgeRuntimeUIConsumer Tests/ModuleConsumers/RuntimeUIConsumer.cpp)
	target_link_libraries(PulseForgeRuntimeUIConsumer PRIVATE PulseForgeScene)
	set_property(TARGET PulseForgeRuntimeUIConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.RuntimeUIConsumer COMMAND PulseForgeRuntimeUIConsumer)

	add_executable(PulseForgePropertyMetadataConsumer Tests/ModuleConsumers/PropertyMetadataConsumer.cpp)
	target_link_libraries(PulseForgePropertyMetadataConsumer PRIVATE PulseForgeScene)
	set_property(TARGET PulseForgePropertyMetadataConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.PropertyMetadataConsumer COMMAND PulseForgePropertyMetadataConsumer)

	add_executable(PulseForgeAssetTests
		Tests/PulseForgeAssetTests.cpp
		Tests/AssetsTests.cpp
		Tests/SceneAssetTests.cpp
		Tests/PrefabLinkedInstanceTests.cpp
		Tests/AssetRegistryTests.cpp
		Tests/AssetOperationsTests.cpp
		Tests/AssetDependencyCatalogTests.cpp
		Tests/AssetDependencyCorrectionTests.cpp
		Tests/AssetDependencyPublicationTests.cpp
		Tests/ScriptSourceMetadataTests.cpp
		Tests/AssetEditTransactionTests.cpp
		Tests/AssetCookServiceTests.cpp
		Tests/ExportBuildProfileTests.cpp
		Tests/AssetExportServiceTests.cpp
	)
	add_executable(PulseForgeMaterialGraphCompilerProcessFixture Tests/MaterialGraphCompilerProcessFixture.cpp)
	target_compile_definitions(PulseForgeAssetTests PRIVATE
		"PF_MATERIAL_GRAPH_COMPILER_FIXTURE=\"$<TARGET_FILE:PulseForgeMaterialGraphCompilerProcessFixture>\"")
	add_dependencies(PulseForgeAssetTests PulseForgeMaterialGraphCompilerProcessFixture)
	target_include_directories(PulseForgeAssetTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_compile_definitions(PulseForgeAssetTests PRIVATE
		"PF_COOK_FIXTURE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/VisualValidation/EditorWorkflow/EditorWorkflow.pfproj\""
			"PF_PREFAB_LINKED_SAMPLE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/PrefabLinkedInstances/PrefabLinkedInstances.pfproj\""
			"PF_LUA_AUTHORING_SAMPLE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/LuaAuthoring/PrefabLinkedInstances.pfproj\""
			"PF_PHYSICS_QUERIES_SAMPLE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/PhysicsQueries/PhysicsQueries.pfproj\""
			"PF_RUNTIME_UI_SAMPLE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/RuntimeUI/RuntimeUI.pfproj\""
			"PF_G29_REFERENCE_GAME_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/G29ReferenceGame/G29ReferenceGame.pfproj\"")
	if(TARGET PulseForgeCookedGame)
		if(PULSEFORGE_PLATFORM_MACOS)
			set(PF_COOKED_PLAYER_TEMPLATE_ROOT "$<TARGET_BUNDLE_DIR:PulseForgeCookedGame>")
		else()
			set(PF_COOKED_PLAYER_TEMPLATE_ROOT "$<TARGET_FILE_DIR:PulseForgeCookedGame>")
		endif()
		target_compile_definitions(PulseForgeAssetTests PRIVATE
			"PF_G29_TEST_BUILD_CONFIGURATION=\"$<CONFIG>\""
			"PF_G29_PLAYER_TEMPLATE_ROOT=\"${PF_COOKED_PLAYER_TEMPLATE_ROOT}\""
			"PF_G29_PLAYER_TEMPLATE_DESCRIPTOR=\"$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json\"")
	endif()
	target_compile_definitions(PulseForgeAssetTests PRIVATE
		"PF_GRAPH_MATERIAL_COOK_TEST_OUTPUT=\"$<TARGET_FILE_DIR:PulseForgeAssetTests>/SavedGraphMaterialCook\"")
	target_link_libraries(PulseForgeAssetTests PRIVATE
		PulseForgeMaterialGraph PulseForgeAssetCatalog PulseForgeScriptAssets PulseForgeAssetImporters PulseForgeAssetServices PulseForgeSceneSerialization PulseForgeAssetDependencyCatalog)
	target_link_libraries(PulseForgeAssetTests PRIVATE PulseForgeAssetCookService PulseForgeCookedRuntimeProvider)
	target_link_libraries(PulseForgeAssetTests PRIVATE PulseForgeSkeletalAnimation)
	target_link_libraries(PulseForgeAssetTests PRIVATE PulseForgeRuntime)
	target_link_libraries(PulseForgeAssetTests PRIVATE PulseForgeBuildProfiles)
	target_link_libraries(PulseForgeAssetTests PRIVATE PulseForgeAssetExportService)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeAssetTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.Assets COMMAND PulseForgeAssetTests --asset-core-only)
	add_test(NAME PulseForge.AssetDependencyCatalog COMMAND PulseForgeAssetTests --dependency-catalog-only)
	add_test(NAME PulseForge.AssetEditing COMMAND PulseForgeAssetTests --asset-edit-only)
	add_executable(PulseForgeAssetDependencyConsumer Tests/ModuleConsumers/AssetDependencyConsumer.cpp)
	target_link_libraries(PulseForgeAssetDependencyConsumer PRIVATE PulseForgeAssetDependencyCatalog)
	set_property(TARGET PulseForgeAssetDependencyConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.AssetDependencyConsumer COMMAND PulseForgeAssetDependencyConsumer)
	add_test(NAME PulseForge.ScriptMetadata COMMAND PulseForgeAssetTests --script-metadata-only)
	add_executable(PulseForgeScriptSourceMetadataConsumer Tests/ModuleConsumers/ScriptSourceMetadataConsumer.cpp)
	target_link_libraries(PulseForgeScriptSourceMetadataConsumer PRIVATE PulseForgeScriptAssets)
	set_property(TARGET PulseForgeScriptSourceMetadataConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.ScriptSourceMetadataConsumer COMMAND PulseForgeScriptSourceMetadataConsumer)
	add_test(NAME PulseForge.AssetCook COMMAND PulseForgeAssetTests --cook-only)
	add_test(NAME PulseForge.AssetExport COMMAND PulseForgeAssetTests --export-only)
	set_tests_properties(PulseForge.Assets PulseForge.AssetCook PulseForge.AssetExport PROPERTIES TIMEOUT 120)
	set_tests_properties(PulseForge.AssetCook PROPERTIES FIXTURES_SETUP SavedGraphMaterialCook)
	add_test(NAME PulseForge.CookCliUsage COMMAND PulseForgeCook)
	set_tests_properties(PulseForge.CookCliUsage PROPERTIES WILL_FAIL TRUE)
	add_test(NAME PulseForge.CookConfigurationCLI
		COMMAND "${CMAKE_COMMAND}"
			"-DPULSEFORGE_COOK_EXECUTABLE=$<TARGET_FILE:PulseForgeCook>"
			"-DPULSEFORGE_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}"
			-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/TestCookConfigurationCLI.cmake")
	if(PULSEFORGE_PLATFORM_LINUX AND TARGET PulseForgeHeadlessHost)
		add_test(NAME PulseForge.HeadlessSignalRelay
			COMMAND "${CMAKE_COMMAND}"
				"-DPULSEFORGE_COOK_EXECUTABLE=$<TARGET_FILE:PulseForgeCook>"
				"-DPULSEFORGE_HEADLESS_HOST=$<TARGET_FILE:PulseForgeHeadlessHost>"
				"-DPULSEFORGE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
				"-DPULSEFORGE_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/Tests"
				"-DPULSEFORGE_CONFIGURATION=$<CONFIG>"
				-P "${CMAKE_CURRENT_SOURCE_DIR}/Tests/CMake/TestHeadlessSignalRelay.cmake")
		set_tests_properties(PulseForge.HeadlessSignalRelay PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
	endif()
	add_executable(PulseForgeCookedAssetCatalogTests Tests/CookedAssetCatalogTests.cpp)
	target_include_directories(PulseForgeCookedAssetCatalogTests PRIVATE PulseForge/Vendor/json/include)
	target_link_libraries(PulseForgeCookedAssetCatalogTests PRIVATE PulseForgeCookedAssetCatalog)
	set_property(TARGET PulseForgeCookedAssetCatalogTests PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.CookedAssetCatalog COMMAND PulseForgeCookedAssetCatalogTests)
	add_executable(PulseForgeCookedAssetCatalogConsumer Tests/ModuleConsumers/CookedAssetCatalogConsumer.cpp)
	target_link_libraries(PulseForgeCookedAssetCatalogConsumer PRIVATE PulseForgeCookedRuntimeProvider)
	set_property(TARGET PulseForgeCookedAssetCatalogConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.CookedAssetCatalogConsumer COMMAND PulseForgeCookedAssetCatalogConsumer)
	add_executable(PulseForgeMaterialGraphConsumer Tests/ModuleConsumers/MaterialGraphConsumer.cpp)
	target_link_libraries(PulseForgeMaterialGraphConsumer PRIVATE PulseForgeMaterialGraph)
	set_property(TARGET PulseForgeMaterialGraphConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.MaterialGraphConsumer COMMAND PulseForgeMaterialGraphConsumer)
	add_executable(PulseForgeCookedGraphMaterialConsumer Tests/ModuleConsumers/CookedGraphMaterialConsumer.cpp)
	target_link_libraries(PulseForgeCookedGraphMaterialConsumer PRIVATE PulseForgeCookedRuntimeProvider)
	set_property(TARGET PulseForgeCookedGraphMaterialConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.CookedGraphMaterialConsumer
		COMMAND PulseForgeCookedGraphMaterialConsumer "$<TARGET_FILE_DIR:PulseForgeAssetTests>/SavedGraphMaterialCook")
	set_tests_properties(PulseForge.CookedGraphMaterialConsumer PROPERTIES FIXTURES_REQUIRED SavedGraphMaterialCook)
	add_test(NAME PulseForge.CookedGraphMaterialConsumerSynthetic COMMAND PulseForgeCookedGraphMaterialConsumer)
	add_executable(PulseForgeDerivedDataTests
		Tests/PulseForgeDerivedDataTests.cpp
		Tests/AssetPreparationServiceTests.cpp
		Tests/AssetPreparationMetricsTests.cpp
		Tests/DerivedDataArtifactStoreTests.cpp
		Tests/DerivedAssetPreparationTests.cpp
		Tests/DerivedDataG06Workload.cpp
		Tests/MaterialGraphCompilerOwnershipTests.cpp
		Tests/EnvironmentLightingCacheTests.cpp
		Tests/AssetUploadBudgetTests.cpp
	)
	target_include_directories(PulseForgeDerivedDataTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_link_libraries(PulseForgeDerivedDataTests PRIVATE
		PulseForgeAssetPreparation PulseForgeDerivedData PulseForgeAssetCpuProducts PulseForgeSceneRenderer)
	target_link_libraries(PulseForgeDerivedDataTests PRIVATE PulseForgeMaterialGraphCompiler)
	set_property(TARGET PulseForgeDerivedDataTests PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.DerivedData COMMAND PulseForgeDerivedDataTests)
	add_executable(PulseForgeDerivedDataConsumer Tests/ModuleConsumers/DerivedDataConsumer.cpp)
	target_link_libraries(PulseForgeDerivedDataConsumer PRIVATE PulseForgeAssetPreparation PulseForgeDerivedData PulseForgeAssetCpuProducts)
	set_property(TARGET PulseForgeDerivedDataConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.DerivedDataConsumer COMMAND PulseForgeDerivedDataConsumer)

	add_executable(PulseForgeAssetImportTests
		Tests/PulseForgeAssetImportTests.cpp
		Tests/GltfMeshImportTests.cpp
		Tests/GltfMeshImporterRegressionTests.cpp
		Tests/ImageAssetImportTests.cpp
		Tests/AssetImportProvenanceTests.cpp
	)
	target_include_directories(PulseForgeAssetImportTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_link_libraries(PulseForgeAssetImportTests PRIVATE
		PulseForgeAssetImporters PulseForgeAssetServices PulseForgeAssetDependencyCatalog PulseForgeSkeletalAnimation)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeAssetImportTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.AssetImports COMMAND PulseForgeAssetImportTests)

	add_executable(PulseForgeAssetImporterConsumer Tests/ModuleConsumers/AssetImporterConsumer.cpp)
	target_link_libraries(PulseForgeAssetImporterConsumer PRIVATE PulseForgeAssetImporters)
	add_test(NAME PulseForge.AssetImporterConsumer COMMAND PulseForgeAssetImporterConsumer)

	add_executable(PulseForgeSceneRendererConsumer Tests/ModuleConsumers/SceneRendererConsumer.cpp)
	target_link_libraries(PulseForgeSceneRendererConsumer PRIVATE PulseForgeSceneRenderer)
	add_test(NAME PulseForge.SceneRendererConsumer COMMAND PulseForgeSceneRendererConsumer)

	if(TARGET PulseForgeEditorCore)
		add_executable(PulseForgeEditorCoreConsumer Tests/ModuleConsumers/EditorCoreConsumer.cpp)
		target_link_libraries(PulseForgeEditorCoreConsumer PRIVATE PulseForgeEditorCore)
		if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
			add_dependencies(PulseForgeEditorCoreConsumer PulseForgePublicHeaderChecks)
		endif()
		add_test(NAME PulseForge.EditorCoreConsumer COMMAND PulseForgeEditorCoreConsumer)
	endif()

	add_executable(PulseForgeAudioRuntimeTests
		Tests/PulseForgeAudioRuntimeTests.cpp
		Tests/AudioRuntimeTests.cpp
	)
	target_include_directories(PulseForgeAudioRuntimeTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_compile_definitions(PulseForgeAudioRuntimeTests PRIVATE
		"PF_AUDIO_MIXING_SAMPLE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/AudioMixing/AudioMixing.pfproj\"")
	target_link_libraries(PulseForgeAudioRuntimeTests PRIVATE
		PulseForgeAssetServices
		PulseForgeAudioAssets
		PulseForgeAudioScene
		PulseForgeRuntime
		PulseForgeScripting
	)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeAudioRuntimeTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.AudioRuntime COMMAND PulseForgeAudioRuntimeTests)

	add_executable(PulseForgeAudioSessionConsumer Tests/ModuleConsumers/AudioSessionConsumer.cpp)
	target_link_libraries(PulseForgeAudioSessionConsumer PRIVATE PulseForgeRuntime)
	set_property(TARGET PulseForgeAudioSessionConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeAudioSessionConsumer PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.AudioSessionConsumer COMMAND PulseForgeAudioSessionConsumer)

	add_executable(PulseForgeScriptingRuntimeTests
		Tests/PulseForgeScriptingRuntimeTests.cpp
		Tests/GameplayInputTests.cpp
		Tests/GameplayInputLifecycleTests.cpp
		Tests/GameplayInputStoreTests.cpp
		Tests/ScriptRuntimeTests.cpp
		Tests/BlueprintProgramTests.cpp
		Tests/BlueprintSceneRuntimeTests.cpp
		Tests/SignalRelayCookedPlayerTests.cpp
	)
	target_include_directories(PulseForgeScriptingRuntimeTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_compile_definitions(PulseForgeScriptingRuntimeTests PRIVATE
		PULSEFORGE_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
	target_link_libraries(PulseForgeScriptingRuntimeTests PRIVATE PulseForgeRuntime PulseForgeAssetServices
		PulseForgeAssetCookService PulseForgeAssetDependencyCatalog PulseForgeInput)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeScriptingRuntimeTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.ScriptingRuntime COMMAND PulseForgeScriptingRuntimeTests)
	add_test(NAME PulseForge.SignalRelay.SourceAndCookedPlayer COMMAND PulseForgeScriptingRuntimeTests --signal-relay-only)
	add_test(NAME PulseForge.PatternRelay.SourcePlayer COMMAND PulseForgeScriptingRuntimeTests --pattern-relay-only)
	add_executable(PulseForgeSignalRelayMultiplayerTests
		Tests/SignalRelayMultiplayerTestMain.cpp
		Tests/SignalRelayCookedPlayerTests.cpp)
	target_include_directories(PulseForgeSignalRelayMultiplayerTests PRIVATE Tests PulseForge/Vendor/json/include)
	target_compile_definitions(PulseForgeSignalRelayMultiplayerTests PRIVATE
		PF_COOKED_RUNTIME_ONLY PULSEFORGE_SIGNAL_RELAY_MULTIPLAYER_TEST
		PULSEFORGE_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
	target_link_libraries(PulseForgeSignalRelayMultiplayerTests PRIVATE PulseForgeAssetServices
		PulseForgeAssetCookService PulseForgeAssetDependencyCatalog PulseForgeInput PulseForgeSignalRelayNetwork)
	set_property(TARGET PulseForgeSignalRelayMultiplayerTests PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_test(NAME PulseForge.SignalRelay.Multiplayer COMMAND PulseForgeSignalRelayMultiplayerTests)
	if(PULSEFORGE_PLATFORM_LINUX)
		add_executable(PulseForgeSignalRelayMultiplayerProcessTests Tests/SignalRelayMultiplayerProcessTestMain.cpp)
		target_include_directories(PulseForgeSignalRelayMultiplayerProcessTests PRIVATE Tests)
		target_compile_definitions(PulseForgeSignalRelayMultiplayerProcessTests PRIVATE PF_COOKED_RUNTIME_ONLY
			"PF_BUILD_CONFIGURATION=\"$<CONFIG>\"" "PULSEFORGE_TEST_SOURCE_DIR=\"${PROJECT_SOURCE_DIR}\"")
		target_compile_definitions(PulseForgeSignalRelayMultiplayerProcessTests PRIVATE
			"PULSEFORGE_SIGNAL_RELAY_SERVER_EXE=\"$<TARGET_FILE:PulseForgeDedicatedServer>\""
			"PULSEFORGE_SIGNAL_RELAY_CLIENT_EXE=\"$<TARGET_FILE:PulseForgeSignalRelayNetworkProcessClient>\"")
		target_link_libraries(PulseForgeSignalRelayMultiplayerProcessTests PRIVATE PulseForgeAssetServices
			PulseForgeAssetCookService PulseForgeAssetDependencyCatalog PulseForgeInput)
		add_dependencies(PulseForgeSignalRelayMultiplayerProcessTests
			PulseForgeDedicatedServer PulseForgeSignalRelayNetworkProcessClient)
		set_property(TARGET PulseForgeSignalRelayMultiplayerProcessTests PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
		add_test(NAME PulseForge.SignalRelay.MultiplayerProcesses COMMAND PulseForgeSignalRelayMultiplayerProcessTests)
		set_tests_properties(PulseForge.SignalRelay.MultiplayerProcesses PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
	endif()

	add_executable(PulseForgeBlueprintRuntimeTests
		Tests/BlueprintProgramTestMain.cpp
		Tests/BlueprintProgramTests.cpp)
	target_include_directories(PulseForgeBlueprintRuntimeTests PRIVATE Tests)
	target_link_libraries(PulseForgeBlueprintRuntimeTests PRIVATE PulseForgeBlueprintRuntime)
	set_property(TARGET PulseForgeBlueprintRuntimeTests PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeBlueprintRuntimeTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.BlueprintRuntime COMMAND PulseForgeBlueprintRuntimeTests)

	add_executable(PulseForgeSkeletalAnimationTests
		Tests/GltfAnimationSamplerTestMain.cpp
		Tests/GltfAnimationSamplerTests.cpp)
	target_include_directories(PulseForgeSkeletalAnimationTests PRIVATE Tests)
	target_link_libraries(PulseForgeSkeletalAnimationTests PRIVATE PulseForgeSkeletalAnimation)
	set_property(TARGET PulseForgeSkeletalAnimationTests PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeSkeletalAnimationTests PulseForgePublicHeaderChecks)
	endif()
	add_test(NAME PulseForge.SkeletalAnimation COMMAND PulseForgeSkeletalAnimationTests)

	add_executable(PulseForgeSkeletalAnimationBenchmark Tests/GltfAnimationBenchmark.cpp)
	target_link_libraries(PulseForgeSkeletalAnimationBenchmark PRIVATE PulseForgeSkeletalAnimation)
	set_property(TARGET PulseForgeSkeletalAnimationBenchmark PROPERTY DISABLE_PRECOMPILE_HEADERS ON)

	if(TARGET PulseForgeCookedRuntime)
		add_executable(PulseForgeCookedBlueprintProgramConsumer
			Tests/ModuleConsumers/CookedBlueprintProgramConsumer.cpp)
		target_link_libraries(PulseForgeCookedBlueprintProgramConsumer PRIVATE PulseForgeCookedRuntime)
		set_property(TARGET PulseForgeCookedBlueprintProgramConsumer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
		add_test(NAME PulseForge.CookedBlueprintProgramConsumer COMMAND PulseForgeCookedBlueprintProgramConsumer)
		set_tests_properties(PulseForge.CookedBlueprintProgramConsumer PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
	endif()

	add_executable(PulseForgePlayerLaunchConfigurationTests
		Tests/PlayerLaunchConfigurationTestMain.cpp
		Tests/PlayerLaunchConfigurationTests.cpp
		PulseForgeGame/Source/Private/Client/PlayerLaunchConfiguration.cpp
	)
	target_include_directories(PulseForgePlayerLaunchConfigurationTests PRIVATE Tests PulseForgeGame/Source/Public)
	target_link_libraries(PulseForgePlayerLaunchConfigurationTests PRIVATE PulseForgeAssetCatalog)
	add_test(NAME PulseForge.PlayerLaunchConfiguration COMMAND PulseForgePlayerLaunchConfigurationTests)

	if(PULSEFORGE_BUILD_EDITOR)
		add_executable(PulseForgeEditorPlayerProcessTests
			Tests/EditorPlayerProcessTestMain.cpp
			PulseForgeEditor/Source/Private/EditorPlayerProcess.cpp
			PulseForgeEditor/Source/Private/EditorPlayerExecutablePath.cpp
		)
		target_compile_definitions(PulseForgeEditorPlayerProcessTests PRIVATE ${PULSEFORGE_PLATFORM_COMPILE_DEFINITION})
		if(WIN32)
			target_sources(PulseForgeEditorPlayerProcessTests PRIVATE
				PulseForgeEditor/Source/Private/Platform/Windows/EditorPlayerProcess.cpp)
			target_link_libraries(PulseForgeEditorPlayerProcessTests PRIVATE kernel32)
		elseif(PULSEFORGE_PLATFORM_LINUX)
			target_sources(PulseForgeEditorPlayerProcessTests PRIVATE
				PulseForgeEditor/Source/Private/Platform/Linux/EditorPlayerProcess.cpp)
		elseif(PULSEFORGE_PLATFORM_MACOS)
			target_sources(PulseForgeEditorPlayerProcessTests PRIVATE
				PulseForgeEditor/Source/Private/Platform/MacOS/EditorPlayerProcess.cpp)
		endif()
		target_include_directories(PulseForgeEditorPlayerProcessTests PRIVATE
			Tests
			PulseForgeEditor/Source/Public)
		add_test(NAME PulseForge.EditorPlayerProcess COMMAND PulseForgeEditorPlayerProcessTests)
	endif()

	target_sources(PulseForgeScriptingRuntimeTests PRIVATE Tests/PlayerSessionTests.cpp)

	if(TARGET PulseForgeEditorCore)
		add_executable(PulseForgeEditorCoreTests
			Tests/PulseForgeEditorCoreTests.cpp
			Tests/EditorDocumentCloseRequestTests.cpp
			Tests/EditorDocumentTabInteractionTests.cpp
			Tests/EditorGraphModelTests.cpp
			Tests/EditorSceneEntityCommandTests.cpp
			Tests/EditorSceneViewportInteractionTests.cpp
			Tests/EditorViewportGizmoGeometryTests.cpp
			Tests/EditorViewportGizmoInteractionTests.cpp
		)
		target_include_directories(PulseForgeEditorCoreTests PRIVATE Tests)
		target_link_libraries(PulseForgeEditorCoreTests PRIVATE PulseForgeCore PulseForgeEditorCore)
		if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
			add_dependencies(PulseForgeEditorCoreTests PulseForgePublicHeaderChecks)
		endif()
		add_test(NAME PulseForge.EditorCore COMMAND PulseForgeEditorCoreTests)

		add_executable(PulseForgeCommandHistoryFailureTests Tests/EditorCommandHistoryFailureTests.cpp)
		target_include_directories(PulseForgeCommandHistoryFailureTests PRIVATE PulseForgeEditor/Source/Public)
		if(MSVC)
			# This isolated allocator-failure executable replaces global new/delete to inject failures.
			# Keep it on the non-debug CRT so MSVC's debug-heap diagnostics do not intercept that probe.
			set_property(TARGET PulseForgeCommandHistoryFailureTests PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
		endif()
		add_test(NAME PulseForge.CommandHistoryFailures COMMAND PulseForgeCommandHistoryFailureTests)

		add_executable(PulseForgeEditorDocumentTransferFailureTests Tests/EditorDocumentTransferFailureTests.cpp)
		target_compile_definitions(PulseForgeEditorCore PRIVATE PULSEFORGE_EDITOR_DOCUMENT_MANAGER_TESTING)
		target_compile_definitions(PulseForgeEditorDocumentTransferFailureTests PRIVATE PULSEFORGE_EDITOR_DOCUMENT_MANAGER_TESTING)
		target_link_libraries(PulseForgeEditorDocumentTransferFailureTests PRIVATE PulseForgeEditorCore)
		add_test(NAME PulseForge.EditorDocumentTransferFailures COMMAND PulseForgeEditorDocumentTransferFailureTests)
	endif()

	if(PULSEFORGE_BUILD_EDITOR)
		if(WIN32)
			add_executable(PulseForgeMcpProxyTestPeer Tests/Platform/EditorMcpProxyTestPeer.cpp)
			target_link_libraries(PulseForgeMcpProxyTestPeer PRIVATE shell32 user32)
			add_executable(PulseForgeMcpProxyTestDriver Tests/Platform/EditorMcpPrivateProxyTest.cpp)
			target_link_libraries(PulseForgeMcpProxyTestDriver PRIVATE ole32)
			add_test(NAME PulseForge.EditorMcpPrivateProxy COMMAND PulseForgeMcpProxyTestDriver
				$<TARGET_FILE:PulseForgeMcpPrivateProxy>
				$<TARGET_FILE:PulseForgeMcpProxyTestPeer>
				"${CMAKE_CURRENT_BINARY_DIR}/Mcp Private Proxy Test")
			set_tests_properties(PulseForge.EditorMcpPrivateProxy PROPERTIES TIMEOUT 30)
			find_program(PULSEFORGE_PRIVATE_MCP_POWERSHELL NAMES pwsh.exe powershell.exe)
			find_package(Python3 COMPONENTS Interpreter QUIET)
			if(PULSEFORGE_PRIVATE_MCP_POWERSHELL AND Python3_Interpreter_FOUND)
				add_test(NAME PulseForge.EditorMcpPrivateWorkflow COMMAND "${PULSEFORGE_PRIVATE_MCP_POWERSHELL}"
					-NoProfile -ExecutionPolicy Bypass -File
					"${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/EditorMcpPrivateWorkflowAcceptance.ps1"
					$<TARGET_FILE:PulseForgeMcpPrivateProxy>
					$<TARGET_FILE:PulseForgeEditor>
					"${CMAKE_CURRENT_SOURCE_DIR}/Samples/VisualValidation/EditorWorkflow/EditorWorkflow.pfproj"
					"${CMAKE_CURRENT_SOURCE_DIR}/Samples/VisualValidation/GameplayInput/GameplayInput.pfproj"
					"${CMAKE_CURRENT_SOURCE_DIR}/Samples/RuntimeUI/RuntimeUI.pfproj"
					"${CMAKE_CURRENT_SOURCE_DIR}/Samples/SignalRelay/SignalRelay.pfproj"
					"${Python3_EXECUTABLE}"
					"${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
					"${CMAKE_CURRENT_BINARY_DIR}/Mcp Private Workflow Test")
				set_tests_properties(PulseForge.EditorMcpPrivateWorkflow PROPERTIES TIMEOUT 1800 SKIP_RETURN_CODE 77)
			endif()
		endif()
		set(PULSEFORGE_EDITOR_INTEGRATION_LIBRARIES
			PulseForgeCore PulseForgeWindow PulseForgeScene PulseForgeSceneSerialization PulseForgeRenderMath
			PulseForgeAssetCatalog PulseForgeScriptAssets PulseForgeAssetImporters PulseForgeAssetDependencyCatalog PulseForgeAudio PulseForgeAudioAssets
			PulseForgeAssetServices PulseForgeAudioScene PulseForgePhysics PulseForgeScripting PulseForgeRuntime
			PulseForgeRenderer PulseForgeApplication PulseForgeSceneRenderer
		)
		add_executable(PulseForgeEditorTests
			Tests/PulseForgeEditorTests.cpp
			Tests/EditorTests.cpp
			Tests/EditorBuildProfileControllerTests.cpp
			Tests/EditorViewportTests.cpp
			Tests/EditorViewportSceneRenderViewTests.cpp
			Tests/EditorAssetPreviewStressHarnessTests.cpp
			Tests/EditorDocumentHostTestEditorTests.cpp
			Tests/PrefabLinkedInstanceEditorTests.cpp
			Tests/EditorStateTests.cpp
			Tests/EditorPanelStateTests.cpp
			Tests/EditorSceneStateTests.cpp
			Tests/EditorDocumentManagerTests.cpp
			Tests/EditorAssetEditSchedulingTests.cpp
			Tests/EditorDocumentEditorRegistryTests.cpp
			Tests/EditorDocumentWorkspaceTests.cpp
			Tests/EditorAssetImportOperationTests.cpp
			Tests/EditorInspectorRegressionTests.cpp
			Tests/EditorScriptAuthoringInspectorTests.cpp
			Tests/EditorRuntimeUIDocumentEditorTests.cpp
			Tests/EditorGraphDocumentEditorTests.cpp
			Tests/EditorMaterialProjectTests.cpp
			Tests/EditorMcpSceneToolsTests.cpp
			Tests/EditorProjectLoadingTests.cpp
			Tests/EditorAssetReferenceTests.cpp
			Tests/ProjectRuntimeTests.cpp
			Tests/EditorHistoryTests.cpp
			$<$<CONFIG:Debug>:Tests/EditorDebugAcceptanceCoordinatorTests.cpp>
		)
		if(WIN32)
			add_dependencies(PulseForgeEditorTests PulseForgeMcpPrivateProxy PulseForgeMcpProxyTestPeer PulseForgeMcpProxyTestDriver)
		endif()
		if(TARGET PulseForgeCookedPlayerTemplate AND TARGET PulseForgeCookedGame)
			add_dependencies(PulseForgeEditorTests PulseForgeCookedPlayerTemplate)
			target_compile_definitions(PulseForgeEditorTests PRIVATE
				"PF_EDITOR_MCP_PLAYER_TEMPLATE_DESCRIPTOR=\"$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json\"")
		endif()
		target_include_directories(PulseForgeEditorTests PRIVATE
			Tests
			PulseForgeEditor/Source/Public
			PulseForge/Vendor/json/include
		)
		target_compile_definitions(PulseForgeEditorTests PRIVATE
			"PF_AUDIO_MIXING_SAMPLE_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/AudioMixing/AudioMixing.pfproj\""
			"PF_EDITOR_WORKFLOW_GLTF=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/VisualValidation/EditorWorkflow/Assets/Models/WorkflowCube.gltf\""
			"PF_SIGNAL_RELAY_TEST_PROJECT=\"${CMAKE_CURRENT_SOURCE_DIR}/Samples/SignalRelay/SignalRelay.pfproj\"")
		if(PULSEFORGE_EDITOR_RENDERER STREQUAL "OpenGL")
			target_compile_definitions(PulseForgeEditorTests PRIVATE PF_EDITOR_RENDERER_OPENGL)
		endif()
		target_link_libraries(PulseForgeEditorTests PRIVATE
			PulseForgeEditorCore PulseForgeEditorUI ${PULSEFORGE_EDITOR_INTEGRATION_LIBRARIES} PulseForgeImGui spdlog::spdlog)
		target_link_libraries(PulseForgeEditorTests PRIVATE
			PulseForgeAssetCookService PulseForgeAssetServices PulseForgeCookedRuntimeProvider PulseForgeRuntime)
		if(WIN32)
			target_link_libraries(PulseForgeEditorTests PRIVATE shell32 dwmapi dbghelp)
		endif()
		if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
			add_dependencies(PulseForgeEditorTests PulseForgePublicHeaderChecks)
		endif()
		add_test(NAME PulseForge.Editor COMMAND PulseForgeEditorTests)
		add_test(NAME PulseForge.EditorMaterialProject COMMAND PulseForgeEditorTests --material-project)
		set_tests_properties(PulseForge.EditorMaterialProject PROPERTIES TIMEOUT 120)
		add_test(NAME PulseForge.EditorMcpSceneTools COMMAND PulseForgeEditorTests --mcp-scene-tools)
		set_tests_properties(PulseForge.EditorMcpSceneTools PROPERTIES TIMEOUT 300)
		add_executable(PulseForgeEditorWorkspacePresentationTests
			Tests/EditorWorkspacePresentationTestMain.cpp
			Tests/EditorWorkspacePresentationTests.cpp
			Tests/EditorPerformanceTraceTests.cpp
			Tests/EditorResourceInventoryTests.cpp
		)
		target_include_directories(PulseForgeEditorWorkspacePresentationTests PRIVATE
			Tests
			PulseForgeEditor/Source/Public
			PulseForge/Vendor/json/include
		)
		target_link_libraries(PulseForgeEditorWorkspacePresentationTests PRIVATE
			PulseForgeEditorCore PulseForgeEditorUI ${PULSEFORGE_EDITOR_INTEGRATION_LIBRARIES} PulseForgeImGui spdlog::spdlog)
		if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
			add_dependencies(PulseForgeEditorWorkspacePresentationTests PulseForgePublicHeaderChecks)
		endif()
		add_test(NAME PulseForge.EditorWorkspacePresentation COMMAND PulseForgeEditorWorkspacePresentationTests)
	endif()

	add_executable(PulseForgeBufferUpdateTests Tests/BufferUpdateValidationTests.cpp)
	target_link_libraries(PulseForgeBufferUpdateTests PRIVATE PulseForgeRenderer)
	add_test(NAME PulseForge.BufferUpdates COMMAND PulseForgeBufferUpdateTests)

	set(PULSEFORGE_TEST_EXECUTABLE_TARGETS
		PulseForgeRendererTests
		PulseForgeRenderMathTests
		PulseForgeGpuValidationAnalysisTests
		PulseForgeCoreTests
		PulseForgeCoreConsumer
		PulseForgeSceneTests
		PulseForgeRuntimeUIConsumer
		PulseForgePropertyMetadataConsumer
		PulseForgeAssetTests
		PulseForgeAssetImportTests
		PulseForgeAssetImporterConsumer
		PulseForgeAssetDependencyConsumer
		PulseForgeScriptSourceMetadataConsumer
		PulseForgeCookedAssetCatalogTests
		PulseForgeCookedAssetCatalogConsumer
		PulseForgeMaterialGraphConsumer
		PulseForgeCookedGraphMaterialConsumer
		PulseForgeDerivedDataTests
		PulseForgeDerivedDataConsumer
		PulseForgeSceneRendererConsumer
		PulseForgeAudioRuntimeTests
		PulseForgeAudioSessionConsumer
		PulseForgeBlueprintRuntimeTests
		PulseForgeSkeletalAnimationTests
		PulseForgeScriptingRuntimeTests
		PulseForgeSignalRelayMultiplayerTests
		PulseForgePlayerLaunchConfigurationTests
		PulseForgeBufferUpdateTests
	)
	if(TARGET PulseForgeEditorPlayerProcessTests)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeEditorPlayerProcessTests)
	endif()
	foreach(EditorTestTarget IN ITEMS
		PulseForgeEditorCoreConsumer
		PulseForgeEditorCoreTests
		PulseForgeCommandHistoryFailureTests
		PulseForgeEditorDocumentTransferFailureTests)
		if(TARGET ${EditorTestTarget})
			list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS ${EditorTestTarget})
		endif()
	endforeach()
	if(PULSEFORGE_BUILD_EDITOR)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS
			PulseForgeEditorTests
			PulseForgeEditorWorkspacePresentationTests
		)
	endif()
	if(PULSEFORGE_BUILD_EDITOR AND PULSEFORGE_PLATFORM_MACOS)
		add_executable(PulseForgeNativeDialogValidation Tests/Platform/MacOSNativeDialogValidation.cpp)
		target_include_directories(PulseForgeNativeDialogValidation PRIVATE PulseForgeEditor/Source/Public)
		target_link_libraries(PulseForgeNativeDialogValidation PRIVATE PulseForgeEditorUI glfw)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeNativeDialogValidation)

		add_executable(PulseForgeMacOSVulkanLoaderLifecycleValidation
			Tests/Platform/MacOSVulkanLoaderLifecycleValidation.cpp)
		target_link_libraries(PulseForgeMacOSVulkanLoaderLifecycleValidation PRIVATE PulseForgeWindow glfw)
		add_test(NAME PulseForge.MacOSVulkanLoaderLifecycle
			COMMAND PulseForgeMacOSVulkanLoaderLifecycleValidation --vulkan-lifecycle)
		add_test(NAME PulseForge.MacOSVulkanLoaderRuntimeMismatch
			COMMAND PulseForgeMacOSVulkanLoaderLifecycleValidation --runtime-mismatch-policy)
		add_test(NAME PulseForge.MacOSOpenGLContextWithoutVulkanSdk
			COMMAND PulseForgeMacOSVulkanLoaderLifecycleValidation --opengl-context-without-vulkan-sdk)
		set_tests_properties(
			PulseForge.MacOSVulkanLoaderLifecycle
			PulseForge.MacOSVulkanLoaderRuntimeMismatch
			PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
		set_tests_properties(PulseForge.MacOSOpenGLContextWithoutVulkanSdk
			PROPERTIES RUN_SERIAL TRUE TIMEOUT 60 SKIP_RETURN_CODE 77)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeMacOSVulkanLoaderLifecycleValidation)
	endif()
	if(TARGET PulseForgeGpuValidation)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeGpuValidation)
	endif()
	if(TARGET PulseForgeCookedBlueprintProgramConsumer)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeCookedBlueprintProgramConsumer)
	endif()
	if(TARGET PulseForgeSkeletalAnimationBenchmark)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeSkeletalAnimationBenchmark)
	endif()
	if(TARGET PulseForgeMacOSRendererValidation)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeMacOSRendererValidation)
	endif()
	if(TARGET PulseForgeLinuxWindowLifecycleValidation)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeLinuxWindowLifecycleValidation)
	endif()
	if(TARGET PulseForgeHeadlessHost)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeHeadlessHost)
	endif()
	if(TARGET PulseForgeDedicatedServer)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeDedicatedServer)
	endif()
	if(TARGET PulseForgeSignalRelayMultiplayerProcessTests)
		list(APPEND PULSEFORGE_TEST_EXECUTABLE_TARGETS PulseForgeSignalRelayMultiplayerProcessTests)
	endif()

	add_custom_target(PulseForgeTests)
	add_dependencies(PulseForgeTests ${PULSEFORGE_TEST_EXECUTABLE_TARGETS} PulseForgeCook)
	if(TARGET PulseForgeDedicatedServerTemplate)
		add_dependencies(PulseForgeTests PulseForgeDedicatedServerTemplate)
	endif()
	if(PULSEFORGE_ENABLE_QUALITY_CHECKS)
		add_dependencies(PulseForgeTests PulseForgePublicHeaderChecks)
	endif()
	if(PULSEFORGE_BUILD_EDITOR AND TARGET PulseForgeExport AND TARGET PulseForgeCookedGame AND
		TARGET PulseForgeCookedPlayerTemplate)
		find_package(Python3 COMPONENTS Interpreter QUIET)
		if(Python3_Interpreter_FOUND)
			if(PULSEFORGE_PLATFORM_LINUX AND TARGET PulseForgeDedicatedServerTemplate)
				add_test(NAME PulseForge.SignalRelay.PackagedMultiplayerPlayers
					COMMAND "${Python3_EXECUTABLE}"
						"${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/SignalRelayMultiplayerPackageAcceptance.py"
						--export "$<TARGET_FILE:PulseForgeExport>"
						--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
						--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
						--server-template-root "$<TARGET_FILE_DIR:PulseForgeDedicatedServer>"
						--server-template-descriptor "$<TARGET_FILE_DIR:PulseForgeDedicatedServer>/PulseForgeDedicatedServerTemplate.json"
						--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/SignalRelay/SignalRelay.pfproj")
				set_tests_properties(PulseForge.SignalRelay.PackagedMultiplayerPlayers
					PROPERTIES RUN_SERIAL TRUE TIMEOUT 720 CONFIGURATIONS Debug)
			endif()
			add_test(NAME PulseForge.G29ReferenceGame.PackageHarness
				COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
					--self-test)
			set_tests_properties(PulseForge.G29ReferenceGame.PackageHarness PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
			add_test(NAME PulseForge.G29ReferenceGame.ExportedPackageInteraction
				COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
					--scenario g29
					--export "$<TARGET_FILE:PulseForgeExport>"
					--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
					--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
					--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/G29ReferenceGame/G29ReferenceGame.pfproj")
			set_tests_properties(PulseForge.G29ReferenceGame.ExportedPackageInteraction
				PROPERTIES RUN_SERIAL TRUE TIMEOUT 360 CONFIGURATIONS Debug)
			add_test(NAME PulseForge.SignalRelay.ExportedOfflinePackageInteraction
				COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
					--scenario signal-relay-offline
					--export "$<TARGET_FILE:PulseForgeExport>"
					--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
					--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
					--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/SignalRelay/SignalRelay.pfproj")
			set_tests_properties(PulseForge.SignalRelay.ExportedOfflinePackageInteraction
				PROPERTIES RUN_SERIAL TRUE TIMEOUT 360 CONFIGURATIONS Debug)
			add_test(NAME PulseForge.PatternRelay.ExportedPackageInteraction
				COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
					--scenario pattern-relay
					--export "$<TARGET_FILE:PulseForgeExport>"
					--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
					--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
					--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/PatternRelay/PatternRelay.pfproj")
			set_tests_properties(PulseForge.PatternRelay.ExportedPackageInteraction
				PROPERTIES RUN_SERIAL TRUE TIMEOUT 360 CONFIGURATIONS Debug)
			if(WIN32)
				add_test(NAME PulseForge.G29ReferenceGame.DefaultOutputLongPathInteraction
					COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
						--scenario g29 --default-output --configuration "$<CONFIG>"
						--export "$<TARGET_FILE:PulseForgeExport>"
						--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
						--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
						--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/G29ReferenceGame/G29ReferenceGame.pfproj")
				set_tests_properties(PulseForge.G29ReferenceGame.DefaultOutputLongPathInteraction
					PROPERTIES RUN_SERIAL TRUE TIMEOUT 360)
				add_test(NAME PulseForge.RuntimeUI.ExportedPackageInteraction
					COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/RuntimeUIPackageAcceptance.py"
					--export "$<TARGET_FILE:PulseForgeExport>"
				--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
					--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
					--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/RuntimeUI/RuntimeUI.pfproj")
				set_tests_properties(PulseForge.RuntimeUI.ExportedPackageInteraction PROPERTIES RUN_SERIAL TRUE TIMEOUT 360)
				add_test(NAME PulseForge.AudioMixing.ExportedPackageInteraction
					COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/Tests/Platform/AudioMixingPackageAcceptance.py"
					--export "$<TARGET_FILE:PulseForgeExport>"
				--template-root "${PF_COOKED_PLAYER_TEMPLATE_ROOT}"
					--template-descriptor "$<TARGET_FILE_DIR:PulseForgeCookedGame>/PulseForgePlayerTemplate.json"
					--source-project "${CMAKE_CURRENT_SOURCE_DIR}/Samples/AudioMixing/AudioMixing.pfproj")
				set_tests_properties(PulseForge.AudioMixing.ExportedPackageInteraction PROPERTIES RUN_SERIAL TRUE TIMEOUT 360)
			endif()
			add_dependencies(PulseForgeTests PulseForgeExport PulseForgeCookedPlayerTemplate)
		else()
			message(STATUS "Runtime UI exported-package acceptance requires a runnable Python 3 interpreter; test is not registered")
		endif()
	endif()
endif()
