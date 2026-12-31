# ==============================================================================
# 0. Suport vcpkg pe Windows (trebuie plasat inainte de project())
# ==============================================================================
if(DEFINED ENV{VCPKG_ROOT} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    file(TO_CMAKE_PATH "$ENV{VCPKG_ROOT}" _vcpkg_root)
    set(CMAKE_TOOLCHAIN_FILE "${_vcpkg_root}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
    unset(_vcpkg_root)
endif()

cmake_minimum_required(VERSION 3.20)

project(DyslexiaReaderDesktop LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(WIN32)
    set(_dyslexia_common_default OFF)
else()
    set(_dyslexia_common_default ON)
endif()
option(DYSLEXIA_BUILD_COMMON "Build the portable C++ common layer" ${_dyslexia_common_default})
if(UNIX AND NOT APPLE)
    set(_dyslexia_linux_app_default ON)
else()
    set(_dyslexia_linux_app_default OFF)
endif()
option(DYSLEXIA_BUILD_LINUX_APP "Build the Linux WebKitGTK reader shell" ${_dyslexia_linux_app_default})
if(DYSLEXIA_BUILD_LINUX_APP AND NOT DYSLEXIA_BUILD_COMMON)
    message(FATAL_ERROR "DYSLEXIA_BUILD_LINUX_APP requires DYSLEXIA_BUILD_COMMON=ON.")
endif()

if(DYSLEXIA_BUILD_COMMON)
    find_package(CURL REQUIRED)
    find_package(Threads REQUIRED)
endif()
find_package(nlohmann_json 3.11 QUIET)
if(NOT TARGET nlohmann_json::nlohmann_json)
    if(DYSLEXIA_BUILD_COMMON)
        include(FetchContent)
        set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
        set(JSON_Install OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
            nlohmann_json
            GIT_REPOSITORY https://github.com/nlohmann/json.git
            GIT_TAG v3.11.3
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(nlohmann_json)
    elseif(WIN32)
        find_package(nlohmann_json CONFIG REQUIRED)
    endif()
endif()

if(DYSLEXIA_BUILD_COMMON)
    add_library(dyslexia_reader_common
        src/common/async_executor.cpp
        src/common/bridge_router.cpp
        src/common/cloud_clients.cpp
        src/common/credential_store.cpp
        src/common/http.cpp
        src/common/json_file.cpp
        src/common/pkce_auth.cpp
        src/common/profile_store.cpp
        src/common/settings_store.cpp
        src/common/utf.cpp
    )
    target_include_directories(dyslexia_reader_common PUBLIC include PRIVATE src/common)
    target_compile_features(dyslexia_reader_common PUBLIC cxx_std_17)
    target_link_libraries(dyslexia_reader_common
        PUBLIC CURL::libcurl nlohmann_json::nlohmann_json Threads::Threads
    )
    if(APPLE)
        find_library(DYSLEXIA_MAC_SECURITY Security REQUIRED)
        find_library(DYSLEXIA_MAC_COREFOUNDATION CoreFoundation REQUIRED)
        target_link_libraries(dyslexia_reader_common PRIVATE
            "${DYSLEXIA_MAC_SECURITY}" "${DYSLEXIA_MAC_COREFOUNDATION}"
        )
    elseif(UNIX)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
            if(TARGET PkgConfig::LIBSECRET)
                target_link_libraries(dyslexia_reader_common PRIVATE PkgConfig::LIBSECRET)
                target_compile_definitions(dyslexia_reader_common PRIVATE DYSLEXIA_HAS_LIBSECRET=1)
            endif()
        endif()
    endif()
    target_compile_options(dyslexia_reader_common PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Werror;-pedantic>
    )
endif()

if(UNIX AND NOT APPLE AND DYSLEXIA_BUILD_LINUX_APP)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
    pkg_check_modules(SPEECH_DISPATCHER QUIET IMPORTED_TARGET speech-dispatcher)
    pkg_check_modules(ESPEAK_NG REQUIRED IMPORTED_TARGET espeak-ng)

    add_library(dyslexia_reader_linux
        src/linux/process.cpp
        src/linux/profile_store.cpp
        src/linux/screen_capturer.cpp
        src/linux/espeak_ng_engine.cpp
        src/linux/speech_dispatcher_engine.cpp
    )
    target_include_directories(dyslexia_reader_linux PUBLIC include)
    target_compile_features(dyslexia_reader_linux PUBLIC cxx_std_17)
    target_link_libraries(dyslexia_reader_linux
        PUBLIC dyslexia_reader_common Threads::Threads PkgConfig::GIO
        PRIVATE PkgConfig::ESPEAK_NG
    )
    target_compile_definitions(dyslexia_reader_linux PRIVATE DYSLEXIA_HAS_ESPEAK_NG=1)
    target_compile_options(dyslexia_reader_linux PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Werror;-pedantic>
    )
    if(TARGET PkgConfig::SPEECH_DISPATCHER)
        target_link_libraries(dyslexia_reader_linux PRIVATE PkgConfig::SPEECH_DISPATCHER)
        target_compile_definitions(dyslexia_reader_linux PRIVATE DYSLEXIA_HAS_SPEECH_DISPATCHER=1)
    else()
        message(WARNING "Speech Dispatcher development files are missing; Linux speech adapter will report unavailable.")
    endif()

    add_executable(linux_platform_smoke tests/linux_platform_smoke.cpp)
    target_compile_features(linux_platform_smoke PRIVATE cxx_std_17)
    target_link_libraries(linux_platform_smoke PRIVATE dyslexia_reader_linux)
    target_compile_options(linux_platform_smoke PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Werror;-pedantic>
    )
    enable_testing()
    add_test(NAME linux_platform_smoke COMMAND linux_platform_smoke)

    find_program(DYSLEXIA_NODE_EXECUTABLE node)
    if(DYSLEXIA_NODE_EXECUTABLE)
        add_test(
            NAME linux_reader_ui_smoke
            COMMAND "${DYSLEXIA_NODE_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/linux_reader_ui_smoke.mjs"
        )
    endif()
endif()

option(DYSLEXIA_ENABLE_TESSERACT "Enable Tesseract OCR integration" ON)
option(DYSLEXIA_BUILD_MAC_APP "Build the macOS WKWebView reader bundle" ${APPLE})
if(APPLE AND DYSLEXIA_BUILD_MAC_APP AND NOT DYSLEXIA_BUILD_COMMON)
    message(FATAL_ERROR "DYSLEXIA_BUILD_MAC_APP requires DYSLEXIA_BUILD_COMMON=ON.")
endif()


# ==============================================================================
# 1. Dependinte Tesseract OCR & Leptonica (Cross-Platform)
# ==============================================================================
set(DYSLEXIA_OCR_INCLUDE_DIRS "")
set(DYSLEXIA_OCR_LINK_DIRS "")
set(DYSLEXIA_TESSERACT_TARGET "")
set(DYSLEXIA_LEPTONICA_TARGET "")

if(DYSLEXIA_ENABLE_TESSERACT)
    find_package(PkgConfig QUIET)

    if(PkgConfig_FOUND)
        pkg_check_modules(TESSERACT QUIET IMPORTED_TARGET tesseract)
        pkg_check_modules(LEPTONICA QUIET IMPORTED_TARGET lept)
    endif()

    if(TARGET PkgConfig::TESSERACT)
        set(DYSLEXIA_TESSERACT_TARGET PkgConfig::TESSERACT)
    else()
        find_package(Tesseract CONFIG QUIET)
        if(NOT Tesseract_FOUND)
            find_package(Tesseract REQUIRED)
        endif()
        if(TARGET Tesseract::libtesseract)
            set(DYSLEXIA_TESSERACT_TARGET Tesseract::libtesseract)
        elseif(TARGET Tesseract::tesseract)
            set(DYSLEXIA_TESSERACT_TARGET Tesseract::tesseract)
        else()
            message(FATAL_ERROR "Tesseract package found, but no CMake target was exported.")
        endif()
    endif()

    if(TARGET PkgConfig::LEPTONICA)
        set(DYSLEXIA_LEPTONICA_TARGET PkgConfig::LEPTONICA)
    else()
        find_package(Leptonica CONFIG QUIET)
        if(NOT Leptonica_FOUND)
            find_package(Leptonica REQUIRED)
        endif()
        if(TARGET Leptonica::leptonica)
            set(DYSLEXIA_LEPTONICA_TARGET Leptonica::leptonica)
        elseif(TARGET Leptonica::Leptonica)
            set(DYSLEXIA_LEPTONICA_TARGET Leptonica::Leptonica)
        elseif(TARGET leptonica)
            set(DYSLEXIA_LEPTONICA_TARGET leptonica)
        elseif(DEFINED LEPTONICA_LIBRARIES)
            set(DYSLEXIA_LEPTONICA_TARGET ${LEPTONICA_LIBRARIES})
        endif()
    endif()

    if(APPLE)
        # Use the selected architecture's package directories, not a fixed
        # Apple Silicon Homebrew prefix (which would break an Intel build).
        # pkg_check_modules also exposes the selected package's includedir,
        # even when pkgconf removes an implicit system include from its flags.
        set(_mac_ocr_include_dirs ${TESSERACT_INCLUDE_DIRS} ${LEPTONICA_INCLUDE_DIRS}
            ${TESSERACT_INCLUDEDIR} ${LEPTONICA_INCLUDEDIR})
        foreach(_include_dir IN LISTS _mac_ocr_include_dirs)
            if(IS_DIRECTORY "${_include_dir}")
                list(APPEND DYSLEXIA_OCR_INCLUDE_DIRS "${_include_dir}")
                get_filename_component(_include_parent "${_include_dir}" DIRECTORY)
                if(EXISTS "${_include_parent}/leptonica/allheaders.h" OR
                   EXISTS "${_include_parent}/tesseract/baseapi.h")
                    list(APPEND DYSLEXIA_OCR_INCLUDE_DIRS "${_include_parent}")
                endif()
            endif()
        endforeach()
        list(REMOVE_DUPLICATES DYSLEXIA_OCR_INCLUDE_DIRS)
    endif()

    if(TESSERACT_LIBRARY_DIRS)
        list(APPEND DYSLEXIA_OCR_LINK_DIRS ${TESSERACT_LIBRARY_DIRS})
    endif()
    if(LEPTONICA_LIBRARY_DIRS)
        list(APPEND DYSLEXIA_OCR_LINK_DIRS ${LEPTONICA_LIBRARY_DIRS})
    endif()
endif()

# ==============================================================================
# 2. Descarcare automata a modelelor OCR (eng.traineddata & ron.traineddata)
#    Folosim tessdata_best pentru ambele limbi (EN + RO + simboluri precum &)
#    pentru echilibru optim in modul bilingv ron+eng si acuratete maxima la
#    diacriticele romanesti (ă, â, î, ș, ț).
# ==============================================================================
if(DYSLEXIA_ENABLE_TESSERACT)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tessdata")
    foreach(_ocr_lang IN ITEMS eng ron)
        set(_ocr_model_path "${CMAKE_BINARY_DIR}/tessdata/${_ocr_lang}.traineddata")
        set(_need_download FALSE)
        if(NOT EXISTS "${_ocr_model_path}")
            set(_need_download TRUE)
        else()
            file(SIZE "${_ocr_model_path}" _ocr_model_size)
            if(_ocr_model_size LESS 8000000)
                message(STATUS "[OCR] Upgrade ${_ocr_lang}.traineddata de la tessdata_fast (${_ocr_model_size} B) la tessdata_best...")
                set(_need_download TRUE)
            endif()
        endif()

        if(_need_download)
            set(_ocr_model_url "https://github.com/tesseract-ocr/tessdata_best/raw/main/${_ocr_lang}.traineddata")
            message(STATUS "[OCR] Se descarca modelul de limba (${_ocr_lang}.traineddata)...")
            file(DOWNLOAD
                "${_ocr_model_url}"
                "${_ocr_model_path}"
                SHOW_PROGRESS
                STATUS _traineddata_status
            )
            list(GET _traineddata_status 0 _traineddata_code)
            if(NOT _traineddata_code EQUAL 0)
                file(REMOVE "${_ocr_model_path}")
                list(GET _traineddata_status 1 _traineddata_error)
                message(WARNING "[OCR] Descarcarea ${_ocr_lang}.traineddata a esuat (${_traineddata_error}).")
            endif()
        endif()
    endforeach()
endif()

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(resources/ocr_build_paths.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/generated/ocr_build_paths.hpp" @ONLY)

# ==============================================================================
# 3. Modulele Core si OCR
# ==============================================================================
add_library(dyslexia_reader_core
    src/caching_cloud_speech_client.cpp
    src/common/syllables.cpp
    src/paragraph_rebuilder.cpp
)
target_include_directories(dyslexia_reader_core PUBLIC include)
target_compile_features(dyslexia_reader_core PUBLIC cxx_std_17)

if(WIN32)
    set(OCR_SRC src/windows/ocr_service.cpp)
elseif(APPLE)
    set(OCR_SRC src/mac/ocr_service.cpp)
elseif(DYSLEXIA_BUILD_LINUX_APP)
    set(OCR_SRC src/linux/ocr_service.cpp)
else()
    set(OCR_SRC "")
endif()
if(DYSLEXIA_ENABLE_TESSERACT)
    list(APPEND OCR_SRC src/tesseract_ocr.cpp)
endif()
list(APPEND OCR_SRC src/tesseract_ocr_engine.cpp)

add_library(dyslexia_reader_ocr ${OCR_SRC})
target_include_directories(dyslexia_reader_ocr
    PUBLIC include
    PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
if(DYSLEXIA_OCR_INCLUDE_DIRS)
    target_include_directories(dyslexia_reader_ocr PRIVATE ${DYSLEXIA_OCR_INCLUDE_DIRS})
endif()
if(DYSLEXIA_OCR_LINK_DIRS)
    target_link_directories(dyslexia_reader_ocr PRIVATE ${DYSLEXIA_OCR_LINK_DIRS})
endif()
target_compile_features(dyslexia_reader_ocr PUBLIC cxx_std_17)
target_link_libraries(dyslexia_reader_ocr PUBLIC dyslexia_reader_core)
if(APPLE)
    if(TARGET dyslexia_reader_common)
        target_link_libraries(dyslexia_reader_ocr PUBLIC dyslexia_reader_common)
    else()
        target_sources(dyslexia_reader_ocr PRIVATE src/common/utf.cpp)
    endif()
endif()
if(UNIX AND NOT APPLE AND DYSLEXIA_BUILD_LINUX_APP)
    target_link_libraries(dyslexia_reader_ocr PUBLIC dyslexia_reader_linux)
endif()

if(DYSLEXIA_ENABLE_TESSERACT)
    target_link_libraries(dyslexia_reader_ocr PRIVATE ${DYSLEXIA_TESSERACT_TARGET} ${DYSLEXIA_LEPTONICA_TARGET})
    target_compile_definitions(dyslexia_reader_ocr PUBLIC DYSLEXIA_HAS_TESSERACT=1)
    if(UNIX AND NOT APPLE AND DYSLEXIA_BUILD_LINUX_APP)
        target_link_libraries(dyslexia_reader_linux PUBLIC ${DYSLEXIA_LEPTONICA_TARGET})
        target_compile_definitions(dyslexia_reader_linux PRIVATE DYSLEXIA_HAS_LEPTONICA=1)
    endif()
endif()

if(UNIX AND NOT APPLE AND DYSLEXIA_BUILD_LINUX_APP)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(WEBKITGTK QUIET IMPORTED_TARGET webkit2gtk-4.1)
        pkg_check_modules(GTK3 QUIET IMPORTED_TARGET gtk+-3.0)
    endif()

    if(TARGET PkgConfig::WEBKITGTK AND TARGET PkgConfig::GTK3)
        include(FetchContent)
        set(WEBVIEW_WEBKITGTK_API "4.1")
        set(WEBVIEW_BUILD_DOCS OFF)
        set(WEBVIEW_BUILD_EXAMPLES OFF)
        set(WEBVIEW_BUILD_TESTS OFF)
        set(WEBVIEW_ENABLE_CHECKS OFF)
        set(WEBVIEW_INSTALL_TARGETS OFF)
        set(WEBVIEW_BUILD_SHARED_LIBRARY OFF)
        set(WEBVIEW_BUILD_STATIC_LIBRARY OFF)
        FetchContent_Declare(
            webview
            GIT_REPOSITORY https://github.com/webview/webview.git
            GIT_TAG 0.12.0
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(webview)

        add_executable(dyslexia_reader_app src/linux/reader_app.cpp)
        target_compile_features(dyslexia_reader_app PRIVATE cxx_std_17)
        target_link_libraries(dyslexia_reader_app PRIVATE
            dyslexia_reader_common
            dyslexia_reader_linux
            dyslexia_reader_ocr
            webview::core
        )
        target_compile_options(dyslexia_reader_app PRIVATE
            $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Werror;-pedantic>
        )
        add_custom_command(TARGET dyslexia_reader_app POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                    "${CMAKE_CURRENT_SOURCE_DIR}/assets/linux-reader"
                    "$<TARGET_FILE_DIR:dyslexia_reader_app>/ui"
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                    "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts"
                    "$<TARGET_FILE_DIR:dyslexia_reader_app>/fonts"
            VERBATIM
        )
    else()
        message(WARNING
            "DYSLEXIA_BUILD_LINUX_APP is ON, but WebKitGTK 4.1 and GTK 3 development files are missing; the native reader app target will be skipped."
        )
    endif()
endif()

# macOS native reader shell (keeps the existing CLI target available).
if(APPLE AND DYSLEXIA_BUILD_MAC_APP)
    enable_language(OBJCXX)
    include(FetchContent)
    set(WEBVIEW_BUILD_DOCS OFF)
    set(WEBVIEW_BUILD_EXAMPLES OFF)
    set(WEBVIEW_BUILD_TESTS OFF)
    set(WEBVIEW_ENABLE_CHECKS OFF)
    set(WEBVIEW_INSTALL_TARGETS OFF)
    set(WEBVIEW_BUILD_SHARED_LIBRARY OFF)
    set(WEBVIEW_BUILD_STATIC_LIBRARY OFF)
    FetchContent_Declare(
        webview
        GIT_REPOSITORY https://github.com/webview/webview.git
        GIT_TAG 0.12.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(webview)

    find_library(DYSLEXIA_MAC_APPKIT AppKit REQUIRED)
    find_library(DYSLEXIA_MAC_WEBKIT WebKit REQUIRED)
    find_library(DYSLEXIA_MAC_AVFOUNDATION AVFoundation REQUIRED)
    find_library(DYSLEXIA_MAC_CARBON Carbon REQUIRED)
    add_executable(dyslexia_reader_app MACOSX_BUNDLE
        src/mac/reader_app.mm src/mac/speech_engine.mm src/mac/cloud_speech.mm)
    # ARC only for our native speech adapter; do not change WebView compilation.
    set_source_files_properties(src/mac/speech_engine.mm src/mac/cloud_speech.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(dyslexia_reader_app PROPERTIES
        OUTPUT_NAME DyslexiaReader
        OBJCXX_STANDARD 17
        OBJCXX_STANDARD_REQUIRED YES
        OBJCXX_EXTENSIONS NO
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_Info.plist.in"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.dyslexia-project.reader"
        MACOSX_BUNDLE_BUNDLE_NAME "Dyslexia Reader"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "0.1.0"
        MACOSX_BUNDLE_BUNDLE_VERSION "1"
    )
    target_link_libraries(dyslexia_reader_app PRIVATE
        dyslexia_reader_common dyslexia_reader_ocr webview::core
        "${DYSLEXIA_MAC_APPKIT}" "${DYSLEXIA_MAC_WEBKIT}" "${DYSLEXIA_MAC_AVFOUNDATION}"
        "${DYSLEXIA_MAC_CARBON}"
    )

    # Preserve the shared UI's relative ../fonts paths inside Contents/Resources.
    foreach(_asset_dir IN ITEMS ui fonts)
        if(_asset_dir STREQUAL "ui")
            set(_asset_source "${CMAKE_CURRENT_SOURCE_DIR}/assets/linux-reader")
        else()
            set(_asset_source "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts")
        endif()
        file(GLOB _assets CONFIGURE_DEPENDS "${_asset_source}/*")
        set_source_files_properties(${_assets} PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources/${_asset_dir}"
            HEADER_FILE_ONLY TRUE
        )
        target_sources(dyslexia_reader_app PRIVATE ${_assets})
    endforeach()
    if(DYSLEXIA_ENABLE_TESSERACT)
        foreach(_lang IN ITEMS eng ron)
            set(_model "${CMAKE_BINARY_DIR}/tessdata/${_lang}.traineddata")
            if(NOT EXISTS "${_model}")
                message(FATAL_ERROR "Missing OCR model: ${_model}")
            endif()
            set_source_files_properties("${_model}" PROPERTIES
                MACOSX_PACKAGE_LOCATION "Resources/tessdata"
                HEADER_FILE_ONLY TRUE)
            target_sources(dyslexia_reader_app PRIVATE "${_model}")
        endforeach()
    endif()
endif()

# ==============================================================================
# 4. Teste si Executabile Smoke
# ==============================================================================
add_executable(contracts_smoke tests/contracts_smoke.cpp)
target_include_directories(contracts_smoke PRIVATE include)
target_compile_features(contracts_smoke PRIVATE cxx_std_17)

add_executable(cloud_speech_cache_smoke tests/cloud_speech_cache_smoke.cpp)
target_link_libraries(cloud_speech_cache_smoke PRIVATE dyslexia_reader_core)

enable_testing()
add_test(NAME contracts_smoke COMMAND contracts_smoke)
add_test(NAME cloud_speech_cache_smoke COMMAND cloud_speech_cache_smoke)

if(DYSLEXIA_BUILD_COMMON)
    add_executable(common_smoke tests/common_smoke.cpp)
    target_compile_features(common_smoke PRIVATE cxx_std_17)
    target_link_libraries(common_smoke PRIVATE dyslexia_reader_common dyslexia_reader_core)

    target_compile_definitions(common_smoke PRIVATE
        DYSLEXIA_PLATFORM_OPENAPI_PATH=\"${CMAKE_CURRENT_SOURCE_DIR}/contracts/platform-openapi-v1.json\"
    )

    target_compile_options(common_smoke PRIVATE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Werror;-pedantic>
    )
    add_test(NAME common_smoke COMMAND common_smoke)
endif()

add_executable(paragraph_rebuilder_smoke tests/paragraph_rebuilder_smoke.cpp)
target_link_libraries(paragraph_rebuilder_smoke PRIVATE dyslexia_reader_ocr)
target_include_directories(paragraph_rebuilder_smoke PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
if(DYSLEXIA_ENABLE_TESSERACT)
    target_include_directories(paragraph_rebuilder_smoke PRIVATE ${DYSLEXIA_OCR_INCLUDE_DIRS})
    target_link_libraries(paragraph_rebuilder_smoke PRIVATE ${DYSLEXIA_LEPTONICA_TARGET})
endif()
add_test(NAME paragraph_rebuilder_smoke COMMAND paragraph_rebuilder_smoke)

# ==============================================================================
# 5. Target Demo Tesseract pe macOS / Non-Windows si CLI OCR pe Windows
# ==============================================================================
if(DYSLEXIA_ENABLE_TESSERACT)
    if(WIN32)
        add_executable(ocr_cli_demo src/main.cpp)
        target_compile_features(ocr_cli_demo PRIVATE cxx_std_17)
        target_include_directories(ocr_cli_demo PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_link_libraries(ocr_cli_demo PRIVATE dyslexia_reader_ocr)
    else()
        add_executable(dyslexia_reader_demo src/main.cpp)
        target_compile_features(dyslexia_reader_demo PRIVATE cxx_std_17)
        target_include_directories(dyslexia_reader_demo PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
        target_link_libraries(dyslexia_reader_demo PRIVATE dyslexia_reader_ocr)
    endif()
endif()

# ==============================================================================
# 6. Target-uri specifice pentru Windows (Visual Studio / Direct2D)
# ==============================================================================
if(WIN32)
    enable_language(RC)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/docs/contracts/color-themes.json" theme_json)
    foreach(theme_name IN ITEMS warm-cream sepia dark-high-contrast)
        string(TOUPPER "${theme_name}" theme_variable)
        string(REPLACE "-" "_" theme_variable "${theme_variable}")
        foreach(token IN ITEMS background text surface border focus sentenceHighlight wordHighlightBorder rulerHighlight)
            string(TOUPPER "${token}" token_variable)
            string(JSON palette_value GET "${theme_json}" "${theme_name}" "${token}")
            set("${theme_variable}_${token_variable}" "${palette_value}")
        endforeach()
    endforeach()

    configure_file(resources/theme_palette.hpp.in "${CMAKE_CURRENT_BINARY_DIR}/generated/theme_palette.hpp" @ONLY)
    configure_file(resources/fonts.rc.in "${CMAKE_CURRENT_BINARY_DIR}/fonts.rc" @ONLY)

    add_library(dyslexia_reader_windows
        src/windows/direct2d_text_renderer.cpp
        src/windows/uia_text_provider.cpp
        src/windows/font_resource_loader.cpp
        src/windows/in_memory_font_collection.cpp
        src/windows/reading_aids.cpp
        src/windows/speech_synthesizer.cpp
        src/windows/cloud_speech_client.cpp
        src/windows/document_import_client.cpp
        src/windows/pkce_auth_client.cpp
        src/windows/platform_profile_client.cpp
        src/windows/word_insights.cpp
        src/windows/audio_cache.cpp
    )
    target_include_directories(dyslexia_reader_windows PUBLIC include PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_compile_features(dyslexia_reader_windows PUBLIC cxx_std_17)
    target_compile_definitions(dyslexia_reader_windows PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX WINVER=0x0A00 _WIN32_WINNT=0x0A00 _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS)
    target_sources(dyslexia_reader_windows PRIVATE
        src/windows/profile_store.cpp
        src/windows/screen_capturer.cpp
        src/windows/tray_shell.cpp
    )
    target_link_libraries(dyslexia_reader_windows
        PUBLIC dyslexia_reader_core advapi32 bcrypt comctl32 crypt32 d2d1 dwrite gdi32 ole32 oleaut32 shell32 user32 uiautomationcore windowscodecs windowsapp winhttp ws2_32
        PRIVATE nlohmann_json::nlohmann_json
    )
    target_compile_options(dyslexia_reader_windows PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4> $<$<CXX_COMPILER_ID:MSVC>:/permissive-> $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)

    add_executable(dyslexia_reader_demo WIN32 examples/windows_reader_demo.cpp ${CMAKE_CURRENT_BINARY_DIR}/fonts.rc)
    target_compile_features(dyslexia_reader_demo PRIVATE cxx_std_17)
    target_link_libraries(dyslexia_reader_demo PRIVATE dyslexia_reader_windows dyslexia_reader_ocr)

    add_executable(windows_reading_aids_smoke tests/windows_reading_aids.cpp)
    target_link_libraries(windows_reading_aids_smoke PRIVATE dyslexia_reader_windows)
    add_test(NAME windows_reading_aids_smoke COMMAND windows_reading_aids_smoke)

    add_executable(profile_store_smoke tests/profile_store_smoke.cpp)
    target_link_libraries(profile_store_smoke PRIVATE dyslexia_reader_windows)
    add_test(NAME profile_store_smoke COMMAND profile_store_smoke)

    add_executable(windows_renderer_smoke tests/windows_renderer_smoke.cpp ${CMAKE_CURRENT_BINARY_DIR}/fonts.rc)
    target_link_libraries(windows_renderer_smoke PRIVATE dyslexia_reader_windows)
    add_test(NAME windows_renderer_smoke COMMAND windows_renderer_smoke)

    add_executable(windows_cloud_speech_smoke tests/windows_cloud_speech_smoke.cpp)
    target_link_libraries(windows_cloud_speech_smoke PRIVATE dyslexia_reader_windows)
    add_test(NAME windows_cloud_speech_smoke COMMAND windows_cloud_speech_smoke)
    # Hosted Windows runners may have no default audio device (Desktop issue #9).
    # Keep contract/cache checks mandatory; only actual playback can be skipped.
    add_test(NAME windows_cloud_speech_playback COMMAND windows_cloud_speech_smoke --playback)
    set_tests_properties(windows_cloud_speech_playback PROPERTIES SKIP_RETURN_CODE 77 LABELS "requires-audio")

    add_executable(platform_profile_smoke tests/platform_profile_smoke.cpp)
    target_link_libraries(platform_profile_smoke PRIVATE dyslexia_reader_windows)
    add_test(NAME platform_profile_smoke COMMAND platform_profile_smoke)

    add_executable(word_insights_smoke tests/word_insights_smoke.cpp)
    target_link_libraries(word_insights_smoke PRIVATE dyslexia_reader_windows)
    add_test(NAME word_insights_smoke COMMAND word_insights_smoke)
endif()
