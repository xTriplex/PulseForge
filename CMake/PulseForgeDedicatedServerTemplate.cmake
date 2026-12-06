if(NOT PULSEFORGE_PLATFORM_LINUX OR NOT TARGET PulseForgeDedicatedServer)
	return()
endif()

if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
	message(FATAL_ERROR "Dedicated-server export templates currently support Linux x64 only")
endif()

set(PF_SERVER_TEMPLATE_ROOT "$<TARGET_FILE_DIR:PulseForgeDedicatedServer>")
set(PF_SERVER_RESOURCE_DIR "${PF_SERVER_TEMPLATE_ROOT}/DedicatedServerResources")

add_custom_target(PulseForgeDedicatedServerTemplate
	COMMAND "${CMAKE_COMMAND}"
		"-DPF_ARTIFACT_ROLE=DedicatedServer"
		"-DPF_TEMPLATE_ROOT=${PF_SERVER_TEMPLATE_ROOT}"
		"-DPF_PLAYER_FILE=$<TARGET_FILE:PulseForgeDedicatedServer>"
		"-DPF_RESOURCE_DIR=${PF_SERVER_RESOURCE_DIR}"
		"-DPF_SOURCE_ROOT=${PROJECT_SOURCE_DIR}"
		"-DPF_FREETYPE_SOURCE_DIR=${PROJECT_SOURCE_DIR}/PulseForge/Vendor/freetype"
		"-DPF_TRACY_SOURCE_DIR=${PROJECT_SOURCE_DIR}/PulseForge/Vendor/tracy"
		"-DPF_LUA_SOURCE_DIR=${PULSEFORGE_LUA_SOURCE_DIR}"
		"-DPF_NVRHI_SOURCE_DIR=${pulseforgenvrhi_SOURCE_DIR}"
		"-DPF_CONFIGURATION=$<CONFIG>"
		"-DPF_PLATFORM=Linux"
		"-DPF_ARCHITECTURE=x64"
		"-DPF_DESCRIPTOR=${PF_SERVER_TEMPLATE_ROOT}/PulseForgeDedicatedServerTemplate.json"
		-P "${CMAKE_CURRENT_LIST_DIR}/PulseForgeWritePlayerTemplate.cmake"
	DEPENDS PulseForgeDedicatedServer
	VERBATIM
	COMMENT "Refreshing compatible Linux dedicated-server template metadata")
