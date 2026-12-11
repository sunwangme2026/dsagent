cmake_minimum_required(VERSION 3.20)
project(dsagent LANGUAGES C CXX)

# dsagent — a DeepSeek coding agent with a gpui interface.
#
# One executable, no runtime dependencies to install: gpui is vendored as its
# official amalgamation, JSON is header-only, and HTTPS goes through WinHTTP, so
# there is no TLS stack to ship.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

if(NOT WIN32)
    message(FATAL_ERROR "dsagent currently targets Windows (gpui's WinHTTP client).")
endif()

# ---- third-party: quickjs (C, built separately so its flags stay C flags) ----
add_library(quickjs OBJECT third_party/gpui/quickjs/quickjs.c)
target_include_directories(quickjs PRIVATE "${CMAKE_SOURCE_DIR}/third_party/gpui")
target_compile_definitions(quickjs PRIVATE UNICODE _UNICODE)
if(MSVC)
    target_compile_options(quickjs PRIVATE /std:c11 /experimental:c11atomics /w)
endif()

# ---- third-party: gpui (amalgamated) ----------------------------------------
add_library(gpui STATIC
    third_party/gpui/gpui.cpp
    $<TARGET_OBJECTS:quickjs>
)
target_include_directories(gpui PUBLIC "${CMAKE_SOURCE_DIR}/third_party/gpui")
target_compile_definitions(gpui PUBLIC UNICODE _UNICODE)
if(MSVC)
    target_compile_options(gpui PRIVATE
        /std:c++20 /utf-8 /EHs-c- /GR- /bigobj /w /wd4996)
endif()
target_link_libraries(gpui PUBLIC
    d2d1 d3d11 dxgi dcomp dwrite dwmapi psapi ole32 uiautomationcore
    windowscodecs user32 imm32 gdi32 gdiplus shlwapi uxtheme comctl32
    oleaut32 shell32 winhttp advapi32 pdh
)

# ---- third-party: JSON (header only) ---------------------------------------
add_library(nlohmann_json INTERFACE)
target_include_directories(nlohmann_json INTERFACE "${CMAKE_SOURCE_DIR}/third_party")

# ---- agent layer: config, LLM client, session store, tools ------------------
add_library(dsagent_core STATIC
    src/agent/config.cpp
    src/agent/llm_client.cpp
    src/agent/session_store.cpp
    src/agent/tools.cpp
)
target_include_directories(dsagent_core PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(dsagent_core PUBLIC nlohmann_json winhttp)
if(MSVC)
    target_compile_options(dsagent_core PRIVATE /std:c++20 /utf-8)
endif()

# ---- the application -------------------------------------------------------
add_executable(dsagent src/main.cpp)
target_link_libraries(dsagent PRIVATE dsagent_core gpui)
if(MSVC)
    target_compile_options(dsagent PRIVATE /std:c++20 /utf-8 /bigobj)
    target_link_options(dsagent PRIVATE /ENTRY:wWinMainCRTStartup)
endif()
set_target_properties(dsagent PROPERTIES
    WIN32_EXECUTABLE TRUE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/dist"
)

# Ship the config template next to the exe.
add_custom_command(TARGET dsagent POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/dsagent.ini.example"
        "$<TARGET_FILE_DIR:dsagent>/dsagent.ini.example"
)

# ---- tests -----------------------------------------------------------------
option(DSAGENT_BUILD_TESTS "Build the agent-layer tests" ON)
if(DSAGENT_BUILD_TESTS)
    add_library(doctest INTERFACE)
    target_include_directories(doctest INTERFACE "${CMAKE_SOURCE_DIR}/third_party/doctest")

    file(GLOB DSAGENT_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/test_*.cpp")
    add_executable(dsagent_tests
        tests/doctest_agent_main.cpp
        ${DSAGENT_TEST_SOURCES}
    )
    target_link_libraries(dsagent_tests PRIVATE dsagent_core doctest)
    if(MSVC)
        target_compile_options(dsagent_tests PRIVATE /std:c++20 /utf-8)
    endif()
    set_target_properties(dsagent_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/dist"
    )

    enable_testing()
    add_test(NAME dsagent_tests COMMAND dsagent_tests)
endif()
