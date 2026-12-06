if(NOT DEFINED PF_TEMPLATE_ROOT OR NOT DEFINED PF_PLAYER_FILE OR NOT DEFINED PF_RESOURCE_DIR OR
	NOT DEFINED PF_SOURCE_ROOT OR NOT DEFINED PF_LUA_SOURCE_DIR OR NOT DEFINED PF_NVRHI_SOURCE_DIR OR
	NOT DEFINED PF_FREETYPE_SOURCE_DIR OR
	NOT DEFINED PF_TRACY_SOURCE_DIR OR
	NOT DEFINED PF_CONFIGURATION OR NOT DEFINED PF_PLATFORM OR NOT DEFINED PF_ARCHITECTURE OR
	NOT DEFINED PF_DESCRIPTOR)
	message(FATAL_ERROR "PulseForge export template descriptor arguments are incomplete")
endif()
if(NOT DEFINED PF_ARTIFACT_ROLE)
	set(PF_ARTIFACT_ROLE "Player")
endif()
if(NOT EXISTS "${PF_PLAYER_FILE}")
	message(FATAL_ERROR "Export template requires its runtime executable: ${PF_PLAYER_FILE}")
endif()
if(PF_ARTIFACT_ROLE STREQUAL "Player")
	if(NOT EXISTS "${PF_RESOURCE_DIR}/Shaders")
		message(FATAL_ERROR "Cooked player template requires its deployed Shaders directory")
	endif()
elseif(PF_ARTIFACT_ROLE STREQUAL "DedicatedServer")
	if(NOT PF_PLATFORM STREQUAL "Linux" OR NOT PF_ARCHITECTURE STREQUAL "x64")
		message(FATAL_ERROR "Dedicated-server templates currently support Linux x64 only")
	endif()
else()
	message(FATAL_ERROR "Unsupported export template artifact role: ${PF_ARTIFACT_ROLE}")
endif()
set(PF_COOKED_CATALOG_HEADER "${PF_SOURCE_ROOT}/PulseForge/Source/Public/Assets/CookedAssetCatalog.h")
if(NOT EXISTS "${PF_COOKED_CATALOG_HEADER}")
	message(FATAL_ERROR "Export template cannot find its cooked catalog schema: ${PF_COOKED_CATALOG_HEADER}")
endif()
file(READ "${PF_COOKED_CATALOG_HEADER}" PF_COOKED_CATALOG_HEADER_TEXT)
string(REGEX MATCH "ManifestVersion[ \t]*=[ \t]*([0-9]+)" PF_COOKED_MANIFEST_VERSION_MATCH "${PF_COOKED_CATALOG_HEADER_TEXT}")
if(PF_COOKED_MANIFEST_VERSION_MATCH STREQUAL "")
	message(FATAL_ERROR "Export template cannot read the cooked catalog manifest schema")
endif()
set(PF_COOKED_MANIFEST_VERSION "${CMAKE_MATCH_1}")
if(PF_COOKED_MANIFEST_VERSION LESS 1)
	message(FATAL_ERROR "Export template found an invalid cooked catalog manifest schema")
endif()
set(THIRD_PARTY_NOTICES "PulseForge runtime third-party notices\n")
set(XXHASH_NOTICE_HEADER "${PF_TRACY_SOURCE_DIR}/server/tracy_xxhash.h")
if(NOT EXISTS "${XXHASH_NOTICE_HEADER}")
	message(FATAL_ERROR "Required xxHash license source was not found: ${XXHASH_NOTICE_HEADER}")
endif()
file(READ "${XXHASH_NOTICE_HEADER}" XXHASH_HEADER_TEXT)
string(LENGTH "${XXHASH_HEADER_TEXT}" XXHASH_HEADER_LENGTH)
if(XXHASH_HEADER_LENGTH LESS 2)
	message(FATAL_ERROR "Required xxHash license source has an unrecognized opening notice: ${XXHASH_NOTICE_HEADER}")
endif()
string(SUBSTRING "${XXHASH_HEADER_TEXT}" 0 2 XXHASH_HEADER_PREFIX)
string(FIND "${XXHASH_HEADER_TEXT}" "*/" XXHASH_NOTICE_END)
if(NOT XXHASH_HEADER_PREFIX STREQUAL "/*" OR XXHASH_NOTICE_END LESS 2)
	message(FATAL_ERROR "Required xxHash license source has an unrecognized opening notice: ${XXHASH_NOTICE_HEADER}")
endif()
math(EXPR XXHASH_NOTICE_LENGTH "${XXHASH_NOTICE_END} + 2")
string(SUBSTRING "${XXHASH_HEADER_TEXT}" 0 ${XXHASH_NOTICE_LENGTH} XXHASH_NOTICE_TEXT)
foreach(XXHASH_REQUIRED_TEXT IN ITEMS
		"xxHash - Extremely Fast Hash algorithm"
		"Copyright (C) 2012-2021 Yann Collet"
		"BSD 2-Clause License"
		"Redistributions of source code must retain the above"
		"Redistributions in binary form must reproduce the above"
		"THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS"
		"EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.")
	string(FIND "${XXHASH_NOTICE_TEXT}" "${XXHASH_REQUIRED_TEXT}" XXHASH_REQUIRED_INDEX)
	if(XXHASH_REQUIRED_INDEX EQUAL -1)
		message(FATAL_ERROR "Required xxHash license source is incomplete or unrecognized (${XXHASH_REQUIRED_TEXT}): ${XXHASH_NOTICE_HEADER}")
	endif()
endforeach()
string(APPEND THIRD_PARTY_NOTICES
	"\n========================================\n"
	"xxHash 0.8.2 (XXH_VERSION_NUMBER 802; Tracy source revision e792752104c6055020b6ccff3cac60451433f3aa)\n"
	"========================================\n\n${XXHASH_NOTICE_TEXT}\n")
set(THIRD_PARTY_LICENSES
	"GLFW|${PF_SOURCE_ROOT}/PulseForge/Vendor/Glfw/LICENSE.md"
	"GLM|${PF_SOURCE_ROOT}/PulseForge/Vendor/glm/copying.txt"
	"EnTT|${PF_SOURCE_ROOT}/PulseForge/Vendor/entt/LICENSE"
	"Jolt Physics|${PF_SOURCE_ROOT}/PulseForge/Vendor/JoltPhysics/LICENSE"
	"nlohmann/json|${PF_SOURCE_ROOT}/PulseForge/Vendor/json/LICENSE.MIT"
	"miniaudio|${PF_SOURCE_ROOT}/PulseForge/Vendor/miniaudio/LICENSE"
	"spdlog|${PF_SOURCE_ROOT}/PulseForge/Vendor/spdlog/LICENSE"
	"stb|${PF_SOURCE_ROOT}/PulseForge/Vendor/stb/LICENSE"
	"Lua 5.5.1|${PF_LUA_SOURCE_DIR}/../doc/readme.html"
	"NVRHI|${PF_NVRHI_SOURCE_DIR}/LICENSE.txt"
	"FreeType 2, source revision 67c52a0b68eaeb7ae1f2248202924883c4a232d0: Copyright and license selection|${PF_FREETYPE_SOURCE_DIR}/LICENSE.TXT"
	"FreeType 2, source revision 67c52a0b68eaeb7ae1f2248202924883c4a232d0: FreeType Project License (FTL)|${PF_FREETYPE_SOURCE_DIR}/docs/FTL.TXT"
	"FreeType BDF driver notice|${PF_FREETYPE_SOURCE_DIR}/src/bdf/README"
	"FreeType PCF driver notice|${PF_FREETYPE_SOURCE_DIR}/src/pcf/README")
if(PF_PLATFORM STREQUAL "macOS")
	list(APPEND THIRD_PARTY_LICENSES
		"Khronos Vulkan Loader 1.4.350.0 (Apache 2.0 applies to most files. Some source files use more permissive licenses. Upstream LICENSE.txt: https://github.com/KhronosGroup/Vulkan-Loader/blob/vulkan-sdk-1.4.350.0/LICENSE.txt)|${PF_SOURCE_ROOT}/PulseForge/Vendor/json/LICENSES/Apache-2.0.txt"
		"MoltenVK 1.4.1 (Apache License 2.0. Upstream LICENSE: https://github.com/KhronosGroup/MoltenVK/blob/v1.4.1/LICENSE)|${PF_SOURCE_ROOT}/PulseForge/Vendor/json/LICENSES/Apache-2.0.txt")
endif()
foreach(LICENSE_ENTRY IN LISTS THIRD_PARTY_LICENSES)
	string(FIND "${LICENSE_ENTRY}" "|" SEPARATOR)
	string(SUBSTRING "${LICENSE_ENTRY}" 0 ${SEPARATOR} COMPONENT)
	math(EXPR LICENSE_PATH_BEGIN "${SEPARATOR} + 1")
	string(SUBSTRING "${LICENSE_ENTRY}" ${LICENSE_PATH_BEGIN} -1 LICENSE_PATH)
	if(NOT EXISTS "${LICENSE_PATH}")
		message(FATAL_ERROR "Required runtime license text for ${COMPONENT} was not found: ${LICENSE_PATH}")
	endif()
	file(READ "${LICENSE_PATH}" LICENSE_TEXT)
	string(APPEND THIRD_PARTY_NOTICES "\n========================================\n${COMPONENT}\n========================================\n\n${LICENSE_TEXT}\n")
endforeach()
file(MAKE_DIRECTORY "${PF_RESOURCE_DIR}")
file(WRITE "${PF_RESOURCE_DIR}/ThirdPartyNotices.txt" "${THIRD_PARTY_NOTICES}")
if(PF_PLATFORM STREQUAL "macOS" AND PF_ARTIFACT_ROLE STREQUAL "Player")
	set(PF_APP_BUNDLE "${PF_TEMPLATE_ROOT}")
	set(PF_EXECUTABLE "${PF_PLAYER_FILE}")
	include("${CMAKE_CURRENT_LIST_DIR}/PulseForgeStageMacOSVulkanRuntime.cmake")
endif()
file(RELATIVE_PATH RUNTIME_RELATIVE "${PF_TEMPLATE_ROOT}" "${PF_PLAYER_FILE}")
file(TO_CMAKE_PATH "${RUNTIME_RELATIVE}" RUNTIME_RELATIVE)
if(RUNTIME_RELATIVE MATCHES [[^\.\./]] OR IS_ABSOLUTE "${RUNTIME_RELATIVE}")
	message(FATAL_ERROR "Export runtime executable is outside its template root")
endif()
set(RUNTIME_FILES "${RUNTIME_RELATIVE}")
file(RELATIVE_PATH NOTICES_RELATIVE "${PF_TEMPLATE_ROOT}" "${PF_RESOURCE_DIR}/ThirdPartyNotices.txt")
file(TO_CMAKE_PATH "${NOTICES_RELATIVE}" NOTICES_RELATIVE)
if(NOTICES_RELATIVE MATCHES [[^\.\./]] OR IS_ABSOLUTE "${NOTICES_RELATIVE}")
	message(FATAL_ERROR "Runtime notices are outside the export template root")
endif()
list(APPEND RUNTIME_FILES "${NOTICES_RELATIVE}")
if(PF_ARTIFACT_ROLE STREQUAL "Player")
	file(GLOB_RECURSE SHADER_FILES LIST_DIRECTORIES FALSE "${PF_RESOURCE_DIR}/Shaders/*")
	foreach(FILE_PATH IN LISTS SHADER_FILES)
		if(NOT IS_SYMLINK "${FILE_PATH}")
			file(RELATIVE_PATH RELATIVE_FILE "${PF_TEMPLATE_ROOT}" "${FILE_PATH}")
			file(TO_CMAKE_PATH "${RELATIVE_FILE}" RELATIVE_FILE)
			if(RELATIVE_FILE MATCHES [[^\.\./]] OR IS_ABSOLUTE "${RELATIVE_FILE}")
				message(FATAL_ERROR "Cooked shader is outside its template root")
			endif()
			if(RELATIVE_FILE MATCHES "(^|/)EditorImGui(Present)?\\.")
				continue()
			endif()
			list(APPEND RUNTIME_FILES "${RELATIVE_FILE}")
		endif()
	endforeach()
endif()
if(PF_PLATFORM STREQUAL "macOS")
	foreach(BUNDLE_METADATA IN ITEMS "Contents/Info.plist" "Contents/PkgInfo")
		if(EXISTS "${PF_TEMPLATE_ROOT}/${BUNDLE_METADATA}")
			list(APPEND RUNTIME_FILES "${BUNDLE_METADATA}")
		endif()
	endforeach()
	file(GLOB_RECURSE PRIVATE_FRAMEWORK_FILES LIST_DIRECTORIES FALSE "${PF_TEMPLATE_ROOT}/Contents/Frameworks/*")
	foreach(FILE_PATH IN LISTS PRIVATE_FRAMEWORK_FILES)
		file(RELATIVE_PATH RELATIVE_FILE "${PF_TEMPLATE_ROOT}" "${FILE_PATH}")
		file(TO_CMAKE_PATH "${RELATIVE_FILE}" RELATIVE_FILE)
		list(APPEND RUNTIME_FILES "${RELATIVE_FILE}")
	endforeach()
	file(GLOB_RECURSE ICD_FILES LIST_DIRECTORIES FALSE "${PF_RESOURCE_DIR}/vulkan/icd.d/*")
	foreach(FILE_PATH IN LISTS ICD_FILES)
		file(RELATIVE_PATH RELATIVE_FILE "${PF_TEMPLATE_ROOT}" "${FILE_PATH}")
		file(TO_CMAKE_PATH "${RELATIVE_FILE}" RELATIVE_FILE)
		list(APPEND RUNTIME_FILES "${RELATIVE_FILE}")
	endforeach()
	file(GLOB_RECURSE RESOURCE_FILES LIST_DIRECTORIES FALSE "${PF_RESOURCE_DIR}/*")
	foreach(FILE_PATH IN LISTS RESOURCE_FILES)
		if(NOT IS_SYMLINK "${FILE_PATH}")
			file(RELATIVE_PATH RELATIVE_FILE "${PF_TEMPLATE_ROOT}" "${FILE_PATH}")
			file(TO_CMAKE_PATH "${RELATIVE_FILE}" RELATIVE_FILE)
			list(APPEND RUNTIME_FILES "${RELATIVE_FILE}")
		endif()
	endforeach()
endif()
list(REMOVE_DUPLICATES RUNTIME_FILES)
list(SORT RUNTIME_FILES)
set(JSON_FILES "[")
set(FIRST TRUE)
foreach(FILE IN LISTS RUNTIME_FILES)
	string(REPLACE "\\" "\\\\" ESCAPED "${FILE}")
	string(REPLACE "\"" "\\\"" ESCAPED "${ESCAPED}")
	if(NOT FIRST)
		string(APPEND JSON_FILES ",")
	endif()
	string(APPEND JSON_FILES "\"${ESCAPED}\"")
	set(FIRST FALSE)
endforeach()
string(APPEND JSON_FILES "]")
file(WRITE "${PF_DESCRIPTOR}"
	"{\n"
	"  \"format\": \"PulseForge${PF_ARTIFACT_ROLE}Template\",\n"
	"  \"version\": 1,\n"
	"  \"targetPlatform\": \"${PF_PLATFORM}\",\n"
	"  \"architecture\": \"${PF_ARCHITECTURE}\",\n"
	"  \"configuration\": \"${PF_CONFIGURATION}\",\n"
	"  \"renderer\": \"Vulkan\",\n"
	"  \"runtimeABI\": \"pulseforge-runtime-v1\",\n"
	"  \"cookManifestSchema\": ${PF_COOKED_MANIFEST_VERSION},\n"
	"  \"entrypoint\": \"${RUNTIME_RELATIVE}\",\n"
	"  \"runtimeFiles\": ${JSON_FILES}\n"
	"}\n")
