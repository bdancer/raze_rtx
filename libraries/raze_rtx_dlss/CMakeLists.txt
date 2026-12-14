# raze_rtx_dlss.dll: NVIDIA DLSS Ray Reconstruction behind a small C interface.
# MIT licensed and free of Raze code. The game loads it when it is there and
# links nothing of NVIDIA's itself. Not built without the DLSS SDK.

set( DLSS_SDK_DIR "${CMAKE_SOURCE_DIR}/../sdk/DLSS" CACHE PATH "Path to the NVIDIA DLSS SDK" )
if( NOT EXISTS "${DLSS_SDK_DIR}/include/nvsdk_ngx.h" )
	message( STATUS "No NVIDIA DLSS SDK at ${DLSS_SDK_DIR}: raze_rtx_dlss.dll is not built" )
	return()
endif()

add_library( raze_rtx_dlss MODULE raze_rtx_dlss.cpp raze_rtx_dlss.h )
target_compile_definitions( raze_rtx_dlss PRIVATE RAZE_RTX_DLSS_BUILD UNICODE _UNICODE )
target_include_directories( raze_rtx_dlss PRIVATE "${DLSS_SDK_DIR}/include" )
target_link_libraries( raze_rtx_dlss PRIVATE d3d12
	"${DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_s$<$<CONFIG:Debug>:_dbg>.lib" )
# Beside the game, with NVIDIA's own library (Ray Reconstruction needs only this one).
set_target_properties( raze_rtx_dlss PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY "${COMPILE_OUTPUT_DIRECTORY}"
	LIBRARY_OUTPUT_DIRECTORY "${COMPILE_OUTPUT_DIRECTORY}" )
add_custom_command( TARGET raze_rtx_dlss POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
	"${DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlssd.dll" "$<TARGET_FILE_DIR:raze_rtx_dlss>/nvngx_dlssd.dll" )
