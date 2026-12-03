include("${CMAKE_CURRENT_LIST_DIR}/PulseForgeRuntimeTargetClosure.cmake")

add_executable(PulseForgeGame
	PulseForgeGame/Source/Private/Client/PulseForgeGame.cpp
	PulseForgeGame/Source/Private/Client/PlayerLaunchConfiguration.cpp
)
if(PULSEFORGE_PLATFORM_MACOS)
	set_target_properties(PulseForgeGame PROPERTIES
		MACOSX_BUNDLE TRUE
		MACOSX_BUNDLE_GUI_IDENTIFIER org.pulseforge.player)
endif()
target_include_directories(PulseForgeGame PRIVATE PulseForgeGame/Source/Public)
target_compile_definitions(PulseForgeGame PRIVATE ${PULSEFORGE_PLATFORM_COMPILE_DEFINITION} "PF_SAMPLE_SHADER_DIRECTORY=\"Shaders\""
	"PF_BUILD_CONFIGURATION=\"$<CONFIG>\"")
if(PULSEFORGE_SAMPLE_RENDERER STREQUAL "OpenGL")
	target_compile_definitions(PulseForgeGame PRIVATE PF_SAMPLE_RENDERER_OPENGL)
elseif(NOT PULSEFORGE_SAMPLE_RENDERER STREQUAL "Vulkan")
	message(FATAL_ERROR "PULSEFORGE_SAMPLE_RENDERER must be Vulkan or OpenGL")
endif()
target_link_libraries(PulseForgeGame PRIVATE PulseForge PulseForgeCookedRuntimeProvider)

# A separately linked cooked Player intentionally has no PulseForge umbrella dependency: that umbrella includes
# source-project loaders, registry services and importers for the developer Player route above.
add_executable(PulseForgeCookedGame
	PulseForgeGame/Source/Private/Client/PulseForgeGame.cpp
	PulseForgeGame/Source/Private/Client/PlayerLaunchConfiguration.cpp
)
if(PULSEFORGE_PLATFORM_MACOS)
	set_target_properties(PulseForgeCookedGame PROPERTIES
		MACOSX_BUNDLE TRUE
		MACOSX_BUNDLE_GUI_IDENTIFIER org.pulseforge.cooked-player)
endif()
target_include_directories(PulseForgeCookedGame PRIVATE PulseForgeGame/Source/Public)
target_compile_definitions(PulseForgeCookedGame PRIVATE
	${PULSEFORGE_PLATFORM_COMPILE_DEFINITION} PF_COOKED_RUNTIME_ONLY "PF_SAMPLE_SHADER_DIRECTORY=\"Shaders\""
	"PF_BUILD_CONFIGURATION=\"$<CONFIG>\"")
target_link_libraries(PulseForgeCookedGame PRIVATE PulseForgeApplication PulseForgeCookedRuntime
	PulseForgeCookedSceneRenderer PulseForgeCookedRuntimeProvider PulseForgeSignalRelayNetwork)

# Signal Relay owns a small game-specific protocol over the cooked runtime. ENet stays behind this target and
# does not add networking dependencies to engine or cooked gameplay libraries.
add_subdirectory(PulseForge/Vendor/enet "${CMAKE_CURRENT_BINARY_DIR}/Vendor/enet" EXCLUDE_FROM_ALL)
target_include_directories(enet PUBLIC PulseForge/Vendor/enet/include)
add_library(PulseForgeSignalRelayNetwork STATIC
	PulseForgeGame/Source/Private/Network/SignalRelayNetwork.cpp)
target_include_directories(PulseForgeSignalRelayNetwork
	PUBLIC PulseForgeGame/Source/Public PulseForge/Source/Public
	PRIVATE PulseForge/Vendor/json/include)
target_link_libraries(PulseForgeSignalRelayNetwork
	PUBLIC PulseForgeCookedRuntimeProvider
	PRIVATE PulseForgeCookedRuntime enet)
set_property(TARGET PulseForgeSignalRelayNetwork PROPERTY DISABLE_PRECOMPILE_HEADERS ON)

if(PULSEFORGE_PLATFORM_LINUX)
	add_executable(PulseForgeDedicatedServer PulseForgeGame/Source/Private/Server/DedicatedServerMain.cpp)
	target_compile_definitions(PulseForgeDedicatedServer PRIVATE PF_COOKED_RUNTIME_ONLY "PF_BUILD_CONFIGURATION=\"$<CONFIG>\"")
	target_link_libraries(PulseForgeDedicatedServer PRIVATE PulseForgeSignalRelayNetwork)
	set_property(TARGET PulseForgeDedicatedServer PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	add_executable(PulseForgeSignalRelayNetworkProcessClient Tests/SignalRelayNetworkProcessClient.cpp)
	target_include_directories(PulseForgeSignalRelayNetworkProcessClient PRIVATE PulseForgeGame/Source/Public)
	target_compile_definitions(PulseForgeSignalRelayNetworkProcessClient PRIVATE
		PF_COOKED_RUNTIME_ONLY "PF_BUILD_CONFIGURATION=\"$<CONFIG>\"")
	target_link_libraries(PulseForgeSignalRelayNetworkProcessClient PRIVATE PulseForgeSignalRelayNetwork)
	set_property(TARGET PulseForgeSignalRelayNetworkProcessClient PROPERTY DISABLE_PRECOMPILE_HEADERS ON)
	foreach(ForbiddenTarget IN ITEMS PulseForge PulseForgeApplication PulseForgeWindow PulseForgeRenderer
			PulseForgeSceneRenderer PulseForgeCookedSceneRenderer PulseForgeImGui PulseForgeEditorUI)
		if(TARGET ${ForbiddenTarget})
			pulseforge_assert_no_runtime_target_dependency(PulseForgeDedicatedServer "${ForbiddenTarget}")
		endif()
	endforeach()
endif()

if(PULSEFORGE_PLATFORM_LINUX)
	add_executable(PulseForgeHeadlessHost PulseForgeGame/Source/Private/Server/HeadlessHost.cpp)
	target_include_directories(PulseForgeHeadlessHost PRIVATE PulseForge/Vendor/json/include)
	target_compile_definitions(PulseForgeHeadlessHost PRIVATE "PF_BUILD_CONFIGURATION=\"$<CONFIG>\"")
	target_link_libraries(PulseForgeHeadlessHost PRIVATE PulseForgeCookedRuntime PulseForgeCookedRuntimeProvider PulseForgeCore)
	set_property(TARGET PulseForgeHeadlessHost PROPERTY DISABLE_PRECOMPILE_HEADERS ON)

	foreach(ForbiddenTarget IN ITEMS
			PulseForge PulseForgeApplication PulseForgeWindow PulseForgeRenderer PulseForgeSceneRenderer
			PulseForgeCookedSceneRenderer PulseForgeImGui PulseForgeEditorUI)
		if(TARGET ${ForbiddenTarget})
			pulseforge_assert_no_runtime_target_dependency(PulseForgeHeadlessHost "${ForbiddenTarget}")
		endif()
	endforeach()
endif()

foreach(ForbiddenTarget IN ITEMS
		PulseForge PulseForgeAssetImporters PulseForgeAssetServices PulseForgeAssetDependencyCatalog
		PulseForgeAssetCpuProducts PulseForgeDerivedData PulseForgeAssetCatalog PulseForgeMaterialGraphCompiler)
	pulseforge_assert_no_runtime_target_dependency(PulseForgeCookedGame "${ForbiddenTarget}")
endforeach()
