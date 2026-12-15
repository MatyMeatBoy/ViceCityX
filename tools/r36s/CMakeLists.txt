find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(GLSLANG_VALIDATOR glslangValidator)
if(NOT GLSLANG_VALIDATOR)
    message(FATAL_ERROR "The ViceCityX Vulkan shader catalog requires glslangValidator")
endif()

set(librw_shaders "${REVC_LIBRW_SOURCE_DIR}/src/gl/shaders")
set(game_shaders "${PROJECT_SOURCE_DIR}/src/extras/shaders")
set(shader_output "${CMAKE_BINARY_DIR}/vulkan-shaders")
set(translator "${CMAKE_CURRENT_SOURCE_DIR}/translate_librw_shaders.py")
file(GLOB shader_sources CONFIGURE_DEPENDS
    "${librw_shaders}/*.vert" "${librw_shaders}/*.frag"
    "${game_shaders}/*.vert" "${game_shaders}/*.frag")

add_custom_command(
    OUTPUT "${shader_output}/catalog.stamp"
    COMMAND "${Python3_EXECUTABLE}" "${translator}" "${librw_shaders}" "${shader_output}"
        --game-shader-dir "${game_shaders}" --compiler "${GLSLANG_VALIDATOR}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${shader_output}/catalog.stamp"
    DEPENDS "${translator}" ${shader_sources}
    VERBATIM
)
add_custom_target(vicecityx-vulkan-shaders ALL DEPENDS "${shader_output}/catalog.stamp")
