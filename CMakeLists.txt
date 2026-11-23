cmake_minimum_required(VERSION 4.0)
project(vista LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON) # needed for static lib + cgo
set(CMAKE_GENERATOR_PLATFORM x64)
set(CMAKE_GENERATOR_TOOLSET "host=x64")

add_definitions(-DUNICODE -D_UNICODE)

# --- Static Library ---

set(SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
set(WV2_SDK "${SDK_DIR}/webview2/build/native")
set(WIL_SDK "${SDK_DIR}/wil")

add_library(vista
        STATIC
        "${SRC_DIR}/webview.cpp"
        "${SRC_DIR}/window.cpp"
        "${SRC_DIR}/resources.cpp"
        "${SRC_DIR}/interop.cpp"
        "${SRC_DIR}/repl.cpp"
        "${SRC_DIR}/capture.cpp"
        "${SRC_DIR}/panel.cpp"
        "${SRC_DIR}/popup.cpp"
)

target_include_directories(vista
        PUBLIC
        "${SRC_DIR}"
        "${WV2_SDK}/include"
        "${WIL_SDK}/include"
        "${SDK_DIR}/rapidjson/include"
)

message(STATUS "WIL include path: ${WIL_SDK}/include")

# Embed interop.js as a C++ header
set(INTEROP_JS_IN "${CMAKE_CURRENT_SOURCE_DIR}/src/interop.js")
set(INTEROP_JS_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated/interop_js.h")
add_custom_command(
        OUTPUT ${INTEROP_JS_OUT}
        COMMAND ${CMAKE_COMMAND}
        -DINPUT_FILE=${INTEROP_JS_IN}
        -DOUTPUT_FILE=${INTEROP_JS_OUT}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/generate/interop_js.cmake
        DEPENDS ${INTEROP_JS_IN}
        COMMENT "Generating interop_js.h from interop.js"
        VERBATIM
)
target_sources(vista PRIVATE ${INTEROP_JS_OUT})

target_include_directories(vista PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)

target_link_libraries(vista
        PRIVATE
        "${WV2_SDK}/x64/WebView2LoaderStatic.lib"
        ole32
        user32
        comctl32
        dwmapi
        dcomp
        shlwapi
        crypt32
        windowscodecs
        shcore
)

target_compile_definitions(vista PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
)

set_target_properties(vista PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)

# --- Test executable ---

add_executable(test_main "${CMAKE_CURRENT_SOURCE_DIR}/test/main.cpp")

target_link_libraries(test_main PRIVATE vista)

target_include_directories(test_main PRIVATE "${SRC_DIR}")

set_target_properties(test_main PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# --- Stories executable: @wizkit/components' story viewer, served by its dev server ---

add_executable(stories "${CMAKE_CURRENT_SOURCE_DIR}/test/stories.cpp")

target_link_libraries(stories PRIVATE vista)

target_include_directories(stories PRIVATE "${SRC_DIR}")

set_target_properties(stories PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# --- vistactl: drives a vista app through its REPL (Options::repl) ---

add_executable(vistactl "${CMAKE_CURRENT_SOURCE_DIR}/tools/vistactl.cpp")

target_include_directories(vistactl PRIVATE "${SDK_DIR}/rapidjson/include")

target_compile_definitions(vistactl PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

set_target_properties(vistactl PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
