cmake_minimum_required(VERSION 3.20)
project(CloudRedirect LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# 源码统一按 UTF-8 解析：MSVC 默认用系统代码页（936）读中文注释会把字节
# 误判成别的字符，极端情况下吞掉换行引发语法错误；显式指定后也顺带消除 C4819。
if(MSVC)
    add_compile_options(/utf-8)
endif()

# ── Read version from Version.props ─────────────────────────────────────
file(READ "${CMAKE_SOURCE_DIR}/Version.props" VERSION_PROPS_CONTENT)
string(REGEX MATCH "<ReleaseVersion>([^<]+)</ReleaseVersion>" _ "${VERSION_PROPS_CONTENT}")
set(CR_RELEASE_VERSION "${CMAKE_MATCH_1}")
if(NOT DEFINED CR_PRERELEASE)
    string(REGEX MATCH "<ReleasePrerelease>([^<]*)</ReleasePrerelease>" _ "${VERSION_PROPS_CONTENT}")
    set(CR_PRERELEASE "${CMAKE_MATCH_1}")
endif()

if(NOT CR_RELEASE_VERSION)
    set(CR_RELEASE_VERSION "0.0.0")
endif()
set(CR_RELEASE_VERSION "${CR_RELEASE_VERSION}${CR_PRERELEASE}")

# ── Generate version string with git SHA ────────────────────────────────
# Release builds may pass -DCR_GIT_SHA to pin the build id (e.g. when the build
# runs in a sandbox whose worktree shows spurious eol-only diffs).
if(NOT DEFINED CR_GIT_SHA)
    execute_process(
        COMMAND git rev-parse --short=7 HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GIT_RESULT
    )
    if(NOT GIT_RESULT EQUAL 0)
        set(GIT_SHA "unknown")
    endif()

    execute_process(
        COMMAND git status --porcelain
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_STATUS
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(GIT_STATUS)
        set(GIT_SHA "${GIT_SHA}-dirty")
    endif()
else()
    set(GIT_SHA "${CR_GIT_SHA}")
endif()

set(CR_SO_VERSION "${CR_RELEASE_VERSION}+${GIT_SHA}")

# ── Common sources (platform-agnostic) ──────────────────────────────────

set(COMMON_SOURCES
    src/common/protobuf.cpp
    src/common/json.cpp
    src/common/coop_yield.cpp
    src/common/vdf.cpp
    src/common/remotecache_repair.cpp
    src/common/manifest_store.cpp
    src/common/app_state.cpp
    src/common/token_store.cpp
    src/common/batch_tracker.cpp
    src/common/cloud_staging.cpp
    src/common/pending_ops_journal.cpp
    src/common/rpc_handlers.cpp
    src/common/batch_merge.cpp
    src/common/cloud_work_queue.cpp
    src/common/cloud_storage.cpp
    src/common/local_storage.cpp
    src/common/local_metadata_store.cpp
    src/common/legacy_metadata_cleanup.cpp
    src/common/cli.cpp
    src/common/cloud_provider_base.cpp
    src/common/sigv4.cpp
    src/common/sha256_hmac.cpp
    src/common/autocloud_scan.cpp
    src/common/steam_kv_injector.cpp
    src/common/parental_bypass.cpp
    src/common/metadata_sync.cpp
    src/common/stats_store.cpp
    src/common/stats_binary.cpp
    src/common/cloud_stats_sync.cpp
    src/common/stats_handlers.cpp
    src/common/miniz.c
    src/common/miniz_tdef.c
    src/common/miniz_tinfl.c
    src/common/miniz_zip.c
)

# ── Platform-specific sources ───────────────────────────────────────────

set(PROVIDER_SOURCES
    src/providers/cloud_provider_factory.cpp
    src/providers/google_drive.cpp
    src/providers/onedrive.cpp
    src/providers/local_disk_provider.cpp
    src/providers/s3_provider.cpp
    src/providers/r2_provider.cpp
    src/providers/webdav_provider.cpp
)

if(WIN32)
    enable_language(RC)
    string(REGEX MATCH "<ReleaseVersion>([^<]+)</ReleaseVersion>" _ "${VERSION_PROPS_CONTENT}")
    string(REPLACE "." "," CR_WINDOWS_FILE_VERSION "${CMAKE_MATCH_1}")
    string(REGEX MATCH "<WindowsRevision>([0-9]+)</WindowsRevision>" _ "${VERSION_PROPS_CONTENT}")
    string(APPEND CR_WINDOWS_FILE_VERSION ",${CMAKE_MATCH_1}")
    configure_file(src/platform/win/cloud_redirect.rc.in
        "${CMAKE_CURRENT_BINARY_DIR}/cloud_redirect.rc" @ONLY)
    set(PLATFORM_SOURCES
        "${CMAKE_CURRENT_BINARY_DIR}/cloud_redirect.rc"
        src/platform/win/dllmain.cpp
        src/platform/win/cr_api.cpp
        src/common/steam760_rpc.cpp
        src/providers/steam760_rpc_backend.cpp
        src/providers/steam760_provider.cpp
        src/providers/steam760_client.cpp
        src/platform/win/steam760_runtime.cpp
        src/platform/win/cloud_intercept.cpp
        src/platform/win/sig_scanner.cpp
        src/platform/win/sc_resolver.cpp
        src/platform/win/log.cpp
        src/platform/win/http_server.cpp
        src/platform/win/http_util.cpp
        src/platform/win/http_transport_win.cpp
        src/platform/win/token_store_win.cpp
        src/platform/win/platform_win.cpp
    )
else()
    set(PLATFORM_SOURCES
        src/platform/linux/init.cpp
        src/platform/linux/vtable_hook.cpp
        src/platform/linux/cloud_hooks.cpp
        src/platform/linux/cloud_intercept.cpp
        src/platform/linux/stats_hooks.cpp
        src/platform/linux/gamesplayed_hook.cpp
        src/platform/linux/live_playtime.cpp
        src/platform/linux/http_transport_linux.cpp
        src/platform/linux/token_store_linux.cpp
        src/platform/linux/log.cpp
        src/platform/linux/http_server.cpp
        src/platform/linux/http_util.cpp
        src/platform/linux/platform_linux.cpp
        src/platform/linux/file_util.cpp
    )
endif()

# ── Build target ────────────────────────────────────────────────────────

add_library(cloud_redirect SHARED
    ${COMMON_SOURCES}
    ${PLATFORM_SOURCES}
    ${PROVIDER_SOURCES}
)

set_target_properties(cloud_redirect PROPERTIES PREFIX "")

target_include_directories(cloud_redirect PRIVATE
    src/common
    src/providers
)

target_compile_definitions(cloud_redirect PRIVATE
    MINIZ_NO_STDIO
    CR_VERSION_STRING="${CR_SO_VERSION}"
    CR_RELEASE_VERSION="${CR_RELEASE_VERSION}"
)

if(WIN32)
    target_include_directories(cloud_redirect PRIVATE src/platform/win)
    target_link_libraries(cloud_redirect PRIVATE
        Shlwapi Advapi32 ws2_32 winhttp bcrypt Crypt32 Shell32 Ole32 Psapi
    )
else()
    target_include_directories(cloud_redirect PRIVATE src/platform/linux)
    target_link_libraries(cloud_redirect PRIVATE dl pthread)
    # Steam on Linux is 32-bit; use LINUX_32BIT=ON when cross-compiling on 64-bit host
    # Match Steam's pre-C++11 ABI
    target_compile_definitions(cloud_redirect PRIVATE _GLIBCXX_USE_CXX11_ABI=0 _FILE_OFFSET_BITS=64)
    if(LINUX_32BIT)
        target_compile_options(cloud_redirect PRIVATE -m32)
        target_link_options(cloud_redirect PRIVATE -m32)
        target_link_libraries(cloud_redirect PRIVATE atomic)
        # Fix multilib include path for i686 libstdc++ headers on Fedora
        # Try to detect GCC version for correct path
        execute_process(
            COMMAND ${CMAKE_CXX_COMPILER} -dumpversion
            OUTPUT_VARIABLE GCC_VERSION
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        string(REGEX MATCH "^[0-9]+" GCC_MAJOR "${GCC_VERSION}")
        target_include_directories(cloud_redirect SYSTEM BEFORE PRIVATE
            /usr/include/c++/${GCC_MAJOR}/i686-redhat-linux
        )
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
        # Cross-compiling 32-bit on 64-bit: find the multilib atomic
        find_library(LIBATOMIC_32 NAMES atomic
            PATHS /usr/lib/gcc/x86_64-redhat-linux/16/32
                  /usr/lib/gcc/x86_64-redhat-linux/14/32
                  /usr/lib/gcc/x86_64-linux-gnu/13/32
                  /usr/lib/gcc/x86_64-linux-gnu/12/32
                  /usr/lib/gcc/x86_64-linux-gnu/11/32
                  /usr/lib/i386-linux-gnu
                  /usr/lib32
            NO_DEFAULT_PATH)
        if(LIBATOMIC_32)
            target_link_libraries(cloud_redirect PRIVATE ${LIBATOMIC_32})
        else()
            target_link_libraries(cloud_redirect PRIVATE atomic)
        endif()
    endif()
    # Strip in release
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        target_link_options(cloud_redirect PRIVATE -s)
    endif()

endif()

install(TARGETS cloud_redirect
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION bin
    ARCHIVE DESTINATION lib
)
install(FILES src/common/cr_api.h DESTINATION include/CloudRedirect)
install(FILES README.md LICENSE DESTINATION share/doc/CloudRedirect)
install(DIRECTORY docs/ DESTINATION share/doc/CloudRedirect/docs)

# ── Tests ───────────────────────────────────────────────────────────────

include(CTest)
if(BUILD_TESTING)
    # Keep test executables, fixture DLLs and import libraries apart from the plugin.
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")

    add_executable(stats_binary_tests
        test/stats_binary_tests.cpp
        src/common/stats_binary.cpp
    )
    target_include_directories(stats_binary_tests PRIVATE src/common)
    add_test(NAME stats_binary_tests COMMAND stats_binary_tests)
    set_tests_properties(stats_binary_tests PROPERTIES TIMEOUT 10)

    add_executable(steam760_rpc_tests
        test/steam760_rpc_tests.cpp
        src/common/steam760_rpc.cpp
        src/common/protobuf.cpp
    )
    target_include_directories(steam760_rpc_tests PRIVATE src/common)
    add_test(NAME steam760_rpc_tests COMMAND steam760_rpc_tests)
    set_tests_properties(steam760_rpc_tests PROPERTIES TIMEOUT 20)

    add_executable(steam760_query_tests
        test/steam760_query_tests.cpp
        src/common/steam760_rpc.cpp
        src/common/protobuf.cpp
    )
    target_include_directories(steam760_query_tests PRIVATE src/common)
    add_test(NAME steam760_query_tests COMMAND steam760_query_tests)
    set_tests_properties(steam760_query_tests PROPERTIES TIMEOUT 10)

    add_executable(steam760_notification_tests
        test/steam760_notification_tests.cpp
        src/common/steam760_rpc.cpp
        src/common/protobuf.cpp
    )
    target_include_directories(steam760_notification_tests PRIVATE src/common)
    add_test(NAME steam760_notification_tests COMMAND steam760_notification_tests)
    set_tests_properties(steam760_notification_tests PROPERTIES TIMEOUT 10)

    if(WIN32)
        add_executable(sc_resolver_tests
            test/sc_resolver_tests.cpp
            src/platform/win/sc_resolver.cpp
            src/platform/win/sig_scanner.cpp
        )
        target_include_directories(sc_resolver_tests PRIVATE src/common src/platform/win)
        add_test(NAME sc_resolver_tests COMMAND sc_resolver_tests)
        set_tests_properties(sc_resolver_tests PROPERTIES TIMEOUT 10)

        add_executable(cloud_rpc_backend_tests
            test/cloud_rpc_backend_tests.cpp
            src/providers/steam760_rpc_backend.cpp
            src/common/steam760_rpc.cpp
            src/common/protobuf.cpp
        )
        target_include_directories(cloud_rpc_backend_tests PRIVATE src/common src/platform/win)
        add_test(NAME cloud_rpc_backend_tests COMMAND cloud_rpc_backend_tests)
        set_tests_properties(cloud_rpc_backend_tests PROPERTIES TIMEOUT 10)

        add_executable(cloud_stats_sync_tests
            test/cloud_stats_sync_tests.cpp
            src/common/cloud_stats_sync.cpp
            src/common/stats_binary.cpp
            src/common/stats_store.cpp
            src/common/metadata_sync.cpp
            src/common/json.cpp
            src/common/vdf.cpp
            src/platform/win/platform_win.cpp
            src/common/miniz.c
            src/common/miniz_tdef.c
            src/common/miniz_tinfl.c
            src/common/miniz_zip.c
        )
        target_include_directories(cloud_stats_sync_tests PRIVATE src/common src/platform/win)
        target_compile_definitions(cloud_stats_sync_tests PRIVATE MINIZ_NO_STDIO CR_STATS_TESTING)
        target_link_libraries(cloud_stats_sync_tests PRIVATE Crypt32 Shell32 Advapi32)
        add_test(NAME cloud_stats_sync_tests COMMAND cloud_stats_sync_tests)
        set_tests_properties(cloud_stats_sync_tests PROPERTIES TIMEOUT 20)

        add_executable(steam760_provider_tests
            test/steam760_provider_tests.cpp
            src/providers/steam760_provider.cpp
            src/providers/steam760_client.cpp
            src/common/coop_yield.cpp
            src/platform/win/platform_win.cpp
            src/platform/win/log.cpp
            src/common/stats_store.cpp
            src/common/metadata_sync.cpp
            src/common/vdf.cpp
            src/common/json.cpp
            src/common/miniz.c
            src/common/miniz_tdef.c
            src/common/miniz_tinfl.c
            src/common/miniz_zip.c
        )
        target_include_directories(steam760_provider_tests PRIVATE src/common src/providers src/platform/win)
        target_compile_definitions(steam760_provider_tests PRIVATE CR_API_STATIC MINIZ_NO_STDIO CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
        target_link_libraries(steam760_provider_tests PRIVATE Ole32 Crypt32 Shell32 Advapi32 winhttp bcrypt)
        add_executable(steam760_runtime_tests
            test/steam760_runtime_tests.cpp
            src/platform/win/steam760_runtime.cpp
            src/providers/steam760_client.cpp
            src/common/protobuf.cpp
            src/common/steam760_rpc.cpp
            src/common/coop_yield.cpp
            src/platform/win/http_server.cpp
            src/platform/win/http_util.cpp
            src/platform/win/platform_win.cpp
            src/common/miniz.c
            src/common/miniz_tdef.c
            src/common/miniz_tinfl.c
            src/common/miniz_zip.c
        )
        target_include_directories(steam760_runtime_tests PRIVATE src/common src/providers src/platform/win)
        target_compile_definitions(steam760_runtime_tests PRIVATE MINIZ_NO_STDIO)
        target_link_libraries(steam760_runtime_tests PRIVATE winhttp bcrypt ws2_32 iphlpapi Crypt32 Shell32 Advapi32)
        add_executable(steam760_download_cache_tests
            test/steam760_download_cache_tests.cpp
            src/platform/win/http_server.cpp
            src/platform/win/http_util.cpp
            src/platform/win/platform_win.cpp
            src/common/miniz.c
            src/common/miniz_tdef.c
            src/common/miniz_tinfl.c
            src/common/miniz_zip.c
        )
        target_include_directories(steam760_download_cache_tests PRIVATE src/common src/platform/win)
        target_compile_definitions(steam760_download_cache_tests PRIVATE MINIZ_NO_STDIO)
        target_link_libraries(steam760_download_cache_tests PRIVATE winhttp ws2_32 iphlpapi Crypt32 Shell32 Advapi32)
        add_test(NAME steam760_download_cache_tests COMMAND steam760_download_cache_tests)
        set_tests_properties(steam760_download_cache_tests PROPERTIES TIMEOUT 15)
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_library(steam760_client_fixture SHARED test/steam760_client_fixture.cpp)
            target_compile_definitions(steam760_client_fixture PRIVATE NOMINMAX UNICODE _UNICODE)
            target_link_libraries(steam760_client_fixture PRIVATE bcrypt)
            add_test(NAME steam760_provider_tests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/test/steam760_native_protocol_test.py"
                "$<TARGET_FILE:steam760_provider_tests>" "$<TARGET_FILE:steam760_client_fixture>")
            set_tests_properties(steam760_provider_tests PROPERTIES TIMEOUT 100)
            add_test(NAME steam760_runtime_tests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/test/steam760_native_protocol_test.py"
                "$<TARGET_FILE:steam760_runtime_tests>" "$<TARGET_FILE:steam760_client_fixture>" --mode runtime)
            set_tests_properties(steam760_runtime_tests PROPERTIES TIMEOUT 100)
            add_test(NAME cli_host_tests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/test/cli_host_tests.py" "$<TARGET_FILE:cloud_redirect>")
            set_tests_properties(cli_host_tests PROPERTIES TIMEOUT 25)
            add_test(NAME steam760_cli_failure_tests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/test/steam760_cli_failure_tests.py"
                "$<TARGET_FILE:cloud_redirect>" "$<TARGET_FILE:steam760_client_fixture>")
            set_tests_properties(steam760_cli_failure_tests PROPERTIES TIMEOUT 35)
        endif()
    endif()
endif()
