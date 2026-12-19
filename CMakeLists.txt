cmake_minimum_required(VERSION 3.29)
project(Mewton LANGUAGES C CXX)

# How Mewton is built: docs/architecture/build.md. Ninja runs it; both builds share one build folder (CMakePresets.json).

# Two builds from the same sources: Debug (unoptimised, so a debugger sees every line and variable) and Release (-O2,
# for playing and measuring). Debug symbols stay in both: they cost nothing at run time, and packaging strips them.
# Set for C and C++ each, since CMake's own flags for a release remove the asserts the tests rely on.
foreach(language C CXX)
    set(CMAKE_${language}_FLAGS_DEBUG "-O0 -g")
    set(CMAKE_${language}_FLAGS_RELEASE "-O2 -g")
endforeach()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_C_STANDARD 99)
foreach(language C CXX)
    set(CMAKE_${language}_STANDARD_REQUIRED ON)
    set(CMAKE_${language}_EXTENSIONS OFF)
endforeach()

# No C++20 modules: without this, CMake scans every file for them, a step a file for nothing.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# The programs land where they are run from: build/game.exe and build/release/game.exe.
set(programs "${CMAKE_SOURCE_DIR}/build")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${programs}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${programs}/release")

# Every link: lld, 3 to 8 times as fast as GCC's usual linker. Without it the build stops, since another linker would make
# another program of the same sources.
find_program(MEWTON_LLD ld.lld)
if(NOT MEWTON_LLD)
    message(FATAL_ERROR "The linker lld is missing. In the MSYS2 UCRT64 shell: pacman -S --needed mingw-w64-ucrt-x86_64-lld")
endif()
set(CMAKE_LINKER_TYPE LLD)
# 2 MB of stack for every thread, what the usual linker gives; lld's own choice is 1 MB (tests/program_stack_test.cpp).
add_link_options(-Wl,--stack,2097152)

# Every compile. File names in failed asserts stay relative to the repo: short, and no folder of this PC in a program.
add_compile_options(-Wall -Wextra "-fmacro-prefix-map=${CMAKE_SOURCE_DIR}/=")
# MikkTSpace sets two counters it never reads.
add_compile_options("$<$<COMPILE_LANGUAGE:C>:-Wno-unused-but-set-variable>")

# Includes are written from these roots, for example "math/vec3.h" and "cgltf/cgltf.h". VK_NO_PROTOTYPES: every Vulkan
# function is a pointer volk fetches from the driver at run time (external/volk), never a symbol linked from the loader.
# ENGINE_DEBUG_BUILD is read through core/build_info.h (isDebugBuild). The vendored C needs none of these.
include_directories("$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/src>" "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/external>")
add_compile_definitions("$<$<COMPILE_LANGUAGE:CXX>:VK_NO_PROTOTYPES>"
                        "$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Debug>>:ENGINE_DEBUG_BUILD>")

# Sources are found, not listed: CONFIGURE_DEPENDS looks again at every build, so a new file needs no change here.
file(GLOB_RECURSE engine_sources CONFIGURE_DEPENDS src/*.cpp)
set(main_source "${CMAKE_SOURCE_DIR}/src/app/main.cpp")
list(REMOVE_ITEM engine_sources "${main_source}")
file(GLOB test_sources CONFIGURE_DEPENDS tests/*.cpp)
file(GLOB gpu_test_sources CONFIGURE_DEPENDS tests/gpu/*.cpp)
# Vendored libraries compiled with the engine: Dear ImGui (the debug UI) and its SDL3 and Vulkan backends, vk-bootstrap
# (Vulkan device set-up), the Vulkan Memory Allocator, meshoptimizer, and bc7enc's BC7 decoder; in C, MikkTSpace
# (tangents for normal maps), volk (Vulkan function loading) and bc7enc's encoder.
file(GLOB vendored_sources CONFIGURE_DEPENDS external/imgui/*.cpp external/vk-bootstrap/*.cpp external/vma/*.cpp
     external/meshoptimizer/*.cpp external/bc7enc/*.cpp)
file(GLOB vendored_c_sources CONFIGURE_DEPENDS external/mikktspace/*.c external/volk/*.c external/bc7enc/*.c)

# --- Flags of single files ---

# Adds flags to the files; a name that matches no file stops the configuring, so a renamed file can't lose its flags.
function(add_flags flags)
    foreach(file IN LISTS ARGN)
        if(NOT EXISTS "${CMAKE_SOURCE_DIR}/${file}" AND NOT EXISTS "${file}")
            message(FATAL_ERROR "${file} has flags of its own but does not exist")
        endif()
    endforeach()
    set_property(SOURCE ${ARGN} APPEND PROPERTY COMPILE_OPTIONS ${flags})
endfunction()

# GCC's -O2 range analysis reports false array-bounds warnings in ImGui (an index it cannot prove stays below 5).
# Silenced for the vendored files only; the engine's own code keeps every warning.
add_flags("-Wno-array-bounds" ${vendored_sources})

# The Vulkan Memory Allocator leaves parameters unused in some configurations and initialises Vulkan structs partly
# (the rest zero, as intended). Silenced for it only.
add_flags("-Wno-unused-parameter;-Wno-unused-variable;-Wno-missing-field-initializers" external/vma/vk_mem_alloc.cpp)

# Streamline's headers mark a field deprecated that their own constructor sets, initialise Vulkan structs partly
# (the rest zero, as intended), pass NULL for a handle that is a number, and read a GUID through a cast pointer.
# Silenced for the one file that includes them.
add_flags("-Wno-deprecated-declarations;-Wno-missing-field-initializers;-Wno-conversion-null;-Wno-strict-aliasing"
          src/render/vulkan/vulkan_dlss.cpp)

# Planting's maths must round as the GPU's precise copy does (scene/planting.h): never a multiply and add fused into one
# rounding. Plain x86-64 has no fused instruction, so this only guards a future -march.
add_flags("-ffp-contract=off" src/scene/planting.cpp src/scene/planting_maps.cpp src/scene/terrain_heights.cpp)

# ImGui's Vulkan backend calls Vulkan through volk, which it includes as <volk.h>.
set_property(SOURCE external/imgui/imgui_impl_vulkan.cpp APPEND PROPERTY COMPILE_DEFINITIONS IMGUI_IMPL_VULKAN_USE_VOLK)
add_flags("-I${CMAKE_SOURCE_DIR}/external/volk" external/imgui/imgui_impl_vulkan.cpp)

# Too hot to run unoptimised, so the debug build optimises them too; -O2 after -O0 wins, and -g stays.
file(GLOB_RECURSE hot_sources CONFIGURE_DEPENDS src/cloth/*.cpp)
# - The cloth's solver (above): unoptimised it runs the cloth lab's sheets at a quarter speed (31 ms a tick against
#   8.3), and inner loops this hot are rarely what one steps through.
list(APPEND hot_sources
     # - A body's distance field: the cloth lab's mannequin is about 6 million samples, built at every start.
     src/physics/signed_distance_field.cpp
     # - Baking the sky visibility grid: about 7 million rays against the level at every start, a minute unoptimised. Its
     #   rays walk the level's grid (a template in uniform_grid.h, compiled where it is used) and test its triangles.
     src/render/gpu/sky_visibility_bake.cpp src/physics/static_level.cpp src/physics/raycast.cpp
     # - The blue noise tile ambient occlusion reads, made at every start by void-and-cluster (a pass over the tile per texel).
     src/core/blue_noise.cpp
     # - The forest's valley: a few million heights for its rings of ground and placing its pillars and islands, at every start.
     src/games/forest/forest_terrain.cpp src/games/forest/valley_shapes.cpp
     # - BC7 encoding (core/block_compression): textures missing from the texture cache are encoded at start-up, a minute
     #   or more unoptimised.
     src/core/block_compression.cpp external/bc7enc/bc7enc.c external/bc7enc/bc7decomp.cpp)
add_flags("$<$<CONFIG:Debug>:-O2>" ${hot_sources})

# --- Programs ---

# The engine is compiled once, and its objects linked into the game and both test programs. wintrust and crypt32:
# Streamline's check that its DLL is signed by NVIDIA (render/vulkan/vulkan_dlss.cpp). ws2_32: Windows sockets, for
# commands to a running game (platform/command_socket.cpp).
add_library(engine OBJECT ${engine_sources} ${vendored_sources} ${vendored_c_sources})
add_executable(game ${main_source})
add_executable(tests EXCLUDE_FROM_ALL ${test_sources})
# A program of their own, so the tests keep running without a GPU.
add_executable(gputests EXCLUDE_FROM_ALL ${gpu_test_sources})
foreach(program game tests gputests)
    target_link_libraries(${program} PRIVATE engine SDL3_image SDL3 wintrust crypt32 ws2_32)
endforeach()

# --- Shaders ---

# Compiles each shader to <shader>.spv beside it, which both builds read. glslc writes the list of files it included, so
# a change in one recompiles what reads it. Vulkan 1.3, the renderer's version, so shaders may use what it guarantees
# (SPIR-V 1.6; subgroup operations need 1.3). Shaders include the headers they share with C++ from the src root.
function(compile_shaders target folders)
    list(TRANSFORM folders PREPEND "-I${CMAKE_SOURCE_DIR}/")
    foreach(shader IN LISTS ARGN)
        file(RELATIVE_PATH name "${CMAKE_SOURCE_DIR}" "${shader}")
        set(includes "${CMAKE_BINARY_DIR}/shaders/${name}.d")
        cmake_path(GET includes PARENT_PATH folder)
        file(MAKE_DIRECTORY "${folder}")
        add_custom_command(OUTPUT "${shader}.spv" DEPENDS "${shader}" DEPFILE "${includes}" VERBATIM
                           COMMAND glslc --target-env=vulkan1.3 ${folders} -MD -MF "${includes}" "${shader}" -o "${shader}.spv"
                           COMMENT "Compiling shader ${name}")
        list(APPEND binaries "${shader}.spv")
    endforeach()
    add_custom_target(${target} DEPENDS ${binaries})
endfunction()

file(GLOB shader_sources CONFIGURE_DEPENDS assets/shaders/*.vert assets/shaders/*.frag assets/shaders/*.comp assets/shaders/*.mesh)
compile_shaders(shaders "src" ${shader_sources})
# The GPU tests' shaders also include the shader libraries (assets/shaders) and the function numbers (tests/gpu).
file(GLOB gpu_test_shader_sources CONFIGURE_DEPENDS tests/gpu/shaders/*.comp)
compile_shaders(gputest_shaders "src;assets/shaders;tests/gpu" ${gpu_test_shader_sources})
add_dependencies(game shaders)
add_dependencies(tests shaders)
add_dependencies(gputests shaders gputest_shaders)

# --- DLLs the game loads from beside it ---

# AMD's FSR 3.1 (external/fidelityfx), and NVIDIA's Streamline and DLSS (external/streamline/bin, fetched by
# tools/fetch_streamline.py, not committed), copied when they are there; without them DLSS is unavailable.
file(GLOB runtime_dlls CONFIGURE_DEPENDS external/fidelityfx/bin/amd_fidelityfx_vk.dll external/streamline/bin/*.dll)
foreach(dll IN LISTS runtime_dlls)
    cmake_path(GET dll FILENAME name)
    set(copy "${programs}/$<$<CONFIG:Release>:release/>${name}")
    add_custom_command(OUTPUT "${copy}" DEPENDS "${dll}" VERBATIM
                       COMMAND "${CMAKE_COMMAND}" -E copy "${dll}" "${copy}" COMMENT "Copying ${name}")
    list(APPEND dll_copies "${copy}")
endforeach()
add_custom_target(runtime_dlls DEPENDS ${dll_copies})
add_dependencies(game runtime_dlls)
