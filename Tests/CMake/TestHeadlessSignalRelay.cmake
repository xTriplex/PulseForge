if(NOT DEFINED PULSEFORGE_COOK_EXECUTABLE OR NOT DEFINED PULSEFORGE_HEADLESS_HOST OR
	NOT DEFINED PULSEFORGE_SOURCE_ROOT OR NOT DEFINED PULSEFORGE_TEST_ROOT OR NOT DEFINED PULSEFORGE_CONFIGURATION)
	message(FATAL_ERROR "Headless Signal Relay validation requires executables, source root, test root, and configuration")
endif()

string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef PF_RUN_ID)
set(PF_RUN_ROOT "${PULSEFORGE_TEST_ROOT}/HeadlessSignalRelay-${PF_RUN_ID}")
set(PF_SOURCE_ROOT "${PF_RUN_ROOT}/SourceProject")
set(PF_CONTENT_ROOT "${PF_RUN_ROOT}/CookedContent")
set(PF_TRACE "${PULSEFORGE_SOURCE_ROOT}/Tests/Fixtures/SignalRelayHeadlessInputTrace.json")
set(PF_PROJECT_FILE "${PF_SOURCE_ROOT}/SignalRelay.pfproj")
set(PF_WORKING_ROOT "${PF_RUN_ROOT}/UnrelatedWorkingDirectory")
set(PF_HOME_ROOT "${PF_RUN_ROOT}/IsolatedHome")
file(MAKE_DIRECTORY "${PULSEFORGE_TEST_ROOT}" "${PF_WORKING_ROOT}" "${PF_HOME_ROOT}")

find_program(PF_LDD_EXECUTABLE NAMES ldd)
if(NOT PF_LDD_EXECUTABLE)
	message(FATAL_ERROR "Headless host dependency validation requires ldd on Linux")
endif()
execute_process(
	COMMAND "${PF_LDD_EXECUTABLE}" "${PULSEFORGE_HEADLESS_HOST}"
	RESULT_VARIABLE PF_LDD_RESULT
	OUTPUT_VARIABLE PF_LDD_OUTPUT
	ERROR_VARIABLE PF_LDD_ERROR
	TIMEOUT 10
)
if(NOT "${PF_LDD_RESULT}" STREQUAL "0")
	message(FATAL_ERROR "Could not inspect the headless host's shared-library closure (${PF_LDD_RESULT}).\n${PF_LDD_OUTPUT}\n${PF_LDD_ERROR}")
endif()
if(PF_LDD_OUTPUT MATCHES "not found")
	message(FATAL_ERROR "The headless host has an unresolved shared-library dependency.\n${PF_LDD_OUTPUT}")
endif()
string(REPLACE "\n" ";" PF_LDD_LINES "${PF_LDD_OUTPUT}")
set(PF_LDD_DEPENDENCY_COUNT 0)
foreach(PF_LDD_LINE IN LISTS PF_LDD_LINES)
	string(STRIP "${PF_LDD_LINE}" PF_LDD_LINE)
	string(REGEX MATCH "^[^ \t]+" PF_LDD_DEPENDENCY "${PF_LDD_LINE}")
	if(PF_LDD_DEPENDENCY MATCHES "^lib(vulkan|GL|OpenGL|GLX|EGL|GLESv|gbm|drm|X11|Xext|Xrender|Xrandr|Xcursor|Xi|Xfixes|Xinerama|Xss|Xxf86vm|xcb|wayland-client|wayland-egl|xkbcommon|decor|asound|pulse|pipewire|jack|portaudio|sndio|openal|soundio|ao)[^ \t]*\\.so")
		message(FATAL_ERROR "The headless host requires forbidden GPU, display, or physical-audio library '${PF_LDD_DEPENDENCY}'.\n${PF_LDD_OUTPUT}")
	endif()
	if(PF_LDD_DEPENDENCY MATCHES "^lib[^ \t]+\\.so")
		math(EXPR PF_LDD_DEPENDENCY_COUNT "${PF_LDD_DEPENDENCY_COUNT} + 1")
	endif()
endforeach()
message(STATUS "HEADLESS_LINK_CLOSURE=PASS; executable=${PULSEFORGE_HEADLESS_HOST}; shared_libraries=${PF_LDD_DEPENDENCY_COUNT}; forbidden=none")

file(COPY "${PULSEFORGE_SOURCE_ROOT}/Samples/SignalRelay" DESTINATION "${PF_RUN_ROOT}")
file(RENAME "${PF_RUN_ROOT}/SignalRelay" "${PF_SOURCE_ROOT}")

execute_process(
	COMMAND "${PULSEFORGE_COOK_EXECUTABLE}"
		--project "${PF_PROJECT_FILE}"
		--output "${PF_CONTENT_ROOT}"
		--target Linux
		--backend Vulkan
		--configuration "${PULSEFORGE_CONFIGURATION}"
		--dynamic a7100000-0000-4000-8000-000000000021
	WORKING_DIRECTORY "${PF_WORKING_ROOT}"
	RESULT_VARIABLE PF_COOK_RESULT
	OUTPUT_VARIABLE PF_COOK_OUTPUT
	ERROR_VARIABLE PF_COOK_ERROR
	TIMEOUT 180
)
if(NOT PF_COOK_RESULT EQUAL 0)
	message(FATAL_ERROR "Isolated Linux Signal Relay cook failed (${PF_COOK_RESULT}).\n${PF_COOK_OUTPUT}\n${PF_COOK_ERROR}")
endif()

execute_process(
	COMMAND "${CMAKE_COMMAND}" -E env
		--unset=DISPLAY
		--unset=WAYLAND_DISPLAY
		--unset=XDG_RUNTIME_DIR
		--unset=VK_ICD_FILENAMES
		--unset=VK_LAYER_PATH
		--unset=ALSA_CONFIG_PATH
		--unset=PULSE_SERVER
		"HOME=${PF_HOME_ROOT}"
		"PULSEFORGE_USER_DATA_DIR=${PF_HOME_ROOT}/PulseForge"
		"${PULSEFORGE_HEADLESS_HOST}"
		--content-root "${PF_CONTENT_ROOT}"
		--input-trace "${PF_TRACE}"
	WORKING_DIRECTORY "${PF_WORKING_ROOT}"
	RESULT_VARIABLE PF_HOST_RESULT
	OUTPUT_VARIABLE PF_HOST_OUTPUT
	ERROR_VARIABLE PF_HOST_ERROR
	TIMEOUT 60
)
if(NOT PF_HOST_RESULT EQUAL 0)
	message(FATAL_ERROR "Cooked headless Signal Relay host failed (${PF_HOST_RESULT}).\n${PF_HOST_OUTPUT}\n${PF_HOST_ERROR}")
endif()

foreach(PF_EXPECTED_OUTPUT IN ITEMS
	"PULSEFORGE_HEADLESS_SNAPSHOT="
	"\"displayEnvironmentAbsent\":true"
	"\"audioBackend\":\"null\""
	"SIGNAL RESTORED"
	"FINAL SCORE 200"
	"PULSEFORGE_HEADLESS_STOP=PASS")
	string(FIND "${PF_HOST_OUTPUT}" "${PF_EXPECTED_OUTPUT}" PF_MATCH_INDEX)
	if(PF_MATCH_INDEX EQUAL -1)
		message(FATAL_ERROR "Headless session output is missing '${PF_EXPECTED_OUTPUT}'.\n${PF_HOST_OUTPUT}\n${PF_HOST_ERROR}")
	endif()
endforeach()

message(STATUS "Headless Signal Relay passed: 113 fixed steps, cooked scene, score 200, null audio, no display")
file(REMOVE_RECURSE "${PF_RUN_ROOT}")
