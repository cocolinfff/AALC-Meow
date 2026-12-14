# AALC-Android — native core build (RFC-001 §7).
#
# Two targets from one source tree:
#
#   Android  : SHARED library "aalc_core" (JNI, links android log)
#   Host     : static library "aalc_core_static" + aalc_smoke_demo + CTest suite
#
# Optional acceleration hooks (never required to build):
#   -DAALC_OPENCV_DIR=<prefix>        enables the AALC_WITH_OPENCV matcher path
#   -DAALC_ONNXRUNTIME_DIR=<prefix>   exposes AALC_WITH_ONNXRUNTIME for future
#                                     model-based screen understanding
#
# Host quick start (Windows / MSYS2 ucrt64):
#   cmake -S . -B build -G Ninja \
#         -DCMAKE_CXX_COMPILER=C:/msys64/ucrt64/bin/g++.exe -DCMAKE_BUILD_TYPE=Release
#   cmake --build build && ctest --test-dir build --output-on-failure

cmake_minimum_required(VERSION 3.22.1)

project(aalc_core LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Single-config generators (Ninja / Makefiles) default to Release so the smoke
# benchmark measures optimised code instead of unoptimised debug code.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(AALC_PUBLIC_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(AALC_CORE_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vision.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/smoke_engine.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/json_lite.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/aalc_anchor_engine.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/task_flow.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mirror_shop.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/aalc_task_runner.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ocr_engine.cpp")

# ---------------------------------------------------------------------------
# Optional acceleration hooks
# ---------------------------------------------------------------------------
set(AALC_OPTIONAL_DEFINITIONS "")
set(AALC_OPTIONAL_INCLUDE_DIRS "")
set(AALC_OPTIONAL_LIBRARIES "")
set(AALC_OPTIONAL_TARGETS "")

# ---------------------------------------------------------------------------
# Android: real OpenCV 4 (AGP Prefab) + real ONNX Runtime Mobile
# ---------------------------------------------------------------------------
if(ANDROID)
    # :core-native depends on org.opencv:opencv and sets buildFeatures.prefab,
    # so AGP stages the AAR's Prefab metadata and prepends it to the CMake root
    # path. The AAR declares one package ("OpenCV") with module `opencv_java4`,
    # i.e. the generated imported target is OpenCV::opencv_java4.
    find_package(OpenCV CONFIG REQUIRED)
    list(APPEND AALC_OPTIONAL_DEFINITIONS "AALC_WITH_OPENCV=1")
    list(APPEND AALC_OPTIONAL_TARGETS OpenCV::opencv_java4)
    message(STATUS "AALC: OpenCV prefab module OpenCV::opencv_java4 enabled")

    # The ONNX Runtime AAR ships no Prefab metadata, so Gradle unpacks its
    # `headers/` + per-ABI `libonnxruntime.so` into AALC_ONNXRUNTIME_DIR.
    if(AALC_ONNXRUNTIME_DIR)
        set(AALC_ORT_INCLUDE "${AALC_ONNXRUNTIME_DIR}/include")
        set(AALC_ORT_LIBRARY "${AALC_ONNXRUNTIME_DIR}/lib/${ANDROID_ABI}/libonnxruntime.so")
        if(EXISTS "${AALC_ORT_INCLUDE}/onnxruntime_cxx_api.h" AND EXISTS "${AALC_ORT_LIBRARY}")
            list(APPEND AALC_OPTIONAL_DEFINITIONS "AALC_WITH_ONNXRUNTIME=1")
            list(APPEND AALC_OPTIONAL_INCLUDE_DIRS "${AALC_ORT_INCLUDE}")
            list(APPEND AALC_OPTIONAL_LIBRARIES "${AALC_ORT_LIBRARY}")
            message(STATUS "AALC: ONNX Runtime Mobile enabled (${AALC_ORT_LIBRARY})")
        else()
            message(WARNING
                "AALC: ONNX Runtime headers/libs missing under ${AALC_ONNXRUNTIME_DIR}; "
                "OCR + node detector stay disabled.")
        endif()
    else()
        message(WARNING "AALC: AALC_ONNXRUNTIME_DIR not set; ONNX inference stays disabled.")
    endif()
elseif(AALC_OPENCV_DIR)
    find_package(OpenCV QUIET PATHS "${AALC_OPENCV_DIR}" NO_DEFAULT_PATH)
    if(OpenCV_FOUND)
        list(APPEND AALC_OPTIONAL_DEFINITIONS "AALC_WITH_OPENCV=1")
        list(APPEND AALC_OPTIONAL_INCLUDE_DIRS "${OpenCV_INCLUDE_DIRS}")
        list(APPEND AALC_OPTIONAL_LIBRARIES opencv_core opencv_imgproc opencv_imgcodecs)
        message(STATUS "AALC: OpenCV acceleration enabled (${OpenCV_VERSION})")
    else()
        message(WARNING
            "AALC: AALC_OPENCV_DIR was set but OpenCV was not found there; "
            "falling back to the built-in pure C++ vision path.")
    endif()
endif()

if(NOT ANDROID AND AALC_ONNXRUNTIME_DIR)
    find_path(AALC_ONNXRUNTIME_INCLUDE_DIR
        NAMES onnxruntime_cxx_api.h
        PATHS "${AALC_ONNXRUNTIME_DIR}/include"
              "${AALC_ONNXRUNTIME_DIR}/Headers"
              "${AALC_ONNXRUNTIME_DIR}"
        NO_DEFAULT_PATH)
    find_library(AALC_ONNXRUNTIME_LIBRARY
        NAMES onnxruntime
        PATHS "${AALC_ONNXRUNTIME_DIR}/lib"
              "${AALC_ONNXRUNTIME_DIR}/lib64"
              "${AALC_ONNXRUNTIME_DIR}"
        NO_DEFAULT_PATH)
    if(AALC_ONNXRUNTIME_INCLUDE_DIR AND AALC_ONNXRUNTIME_LIBRARY)
        list(APPEND AALC_OPTIONAL_DEFINITIONS "AALC_WITH_ONNXRUNTIME=1")
        list(APPEND AALC_OPTIONAL_INCLUDE_DIRS "${AALC_ONNXRUNTIME_INCLUDE_DIR}")
        list(APPEND AALC_OPTIONAL_LIBRARIES "${AALC_ONNXRUNTIME_LIBRARY}")
        message(STATUS "AALC: ONNX Runtime hook enabled (${AALC_ONNXRUNTIME_LIBRARY})")
    else()
        message(WARNING
            "AALC: AALC_ONNXRUNTIME_DIR was set but headers/libs were not found; "
            "ONNX inference stays disabled.")
    endif()
endif()

function(aalc_apply_optional target)
    if(AALC_OPTIONAL_DEFINITIONS)
        target_compile_definitions(${target} PRIVATE ${AALC_OPTIONAL_DEFINITIONS})
    endif()
    if(AALC_OPTIONAL_INCLUDE_DIRS)
        target_include_directories(${target} SYSTEM PRIVATE ${AALC_OPTIONAL_INCLUDE_DIRS})
    endif()
    if(AALC_OPTIONAL_LIBRARIES)
        target_link_libraries(${target} PRIVATE ${AALC_OPTIONAL_LIBRARIES})
    endif()
    if(AALC_OPTIONAL_TARGETS)
        target_link_libraries(${target} PRIVATE ${AALC_OPTIONAL_TARGETS})
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Android: JNI shared library consumed by :app / :daemon
# ---------------------------------------------------------------------------
if(ANDROID)
    add_library(aalc_core SHARED
        ${AALC_CORE_SOURCES}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/jni/jni_bridge.cpp")

    target_include_directories(aalc_core PUBLIC ${AALC_PUBLIC_INCLUDE_DIR})
    target_compile_definitions(aalc_core PRIVATE AALC_WITH_JNI=1)
    target_compile_options(aalc_core PRIVATE
        -Wall -Wextra -Wpedantic -fno-omit-frame-pointer)
    set_target_properties(aalc_core PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        ANDROID_STL c++_shared)

    find_library(AALC_ANDROID_LOG_LIB log REQUIRED)
    target_link_libraries(aalc_core PRIVATE ${AALC_ANDROID_LOG_LIB})

    aalc_apply_optional(aalc_core)
    message(STATUS "AALC: Android JNI target aalc_core configured")
else()
# ---------------------------------------------------------------------------
# Host: static core + runnable smoke demo + CTest suite
# ---------------------------------------------------------------------------
add_library(aalc_core_static STATIC ${AALC_CORE_SOURCES})
add_library(aalc::core ALIAS aalc_core_static)
target_include_directories(aalc_core_static PUBLIC ${AALC_PUBLIC_INCLUDE_DIR})
set_target_properties(aalc_core_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(aalc_core_static PRIVATE -Wall -Wextra -Wpedantic)
endif()
aalc_apply_optional(aalc_core_static)

option(AALC_BUILD_TESTS "Build the host smoke demo and the CTest suite" ON)

if(AALC_BUILD_TESTS)
    enable_testing()

    add_executable(aalc_smoke_demo "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_demo.cpp")
    target_link_libraries(aalc_smoke_demo PRIVATE aalc::core)
    target_include_directories(aalc_smoke_demo PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(aalc_smoke_demo PRIVATE -Wall -Wextra)
    endif()

    add_executable(aalc_unit_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit_tests.cpp")
    target_link_libraries(aalc_unit_tests PRIVATE aalc::core)
    target_include_directories(aalc_unit_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(aalc_unit_tests PRIVATE -Wall -Wextra)
    endif()

    add_executable(aalc_shop_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/shop_tests.cpp")
    target_link_libraries(aalc_shop_tests PRIVATE aalc::core)
    target_include_directories(aalc_shop_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(aalc_shop_tests PRIVATE -Wall -Wextra)
    endif()

    # MinGW: link the C++ runtime statically so `ctest` works without PATH juggling.
    if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        foreach(tgt aalc_smoke_demo aalc_unit_tests aalc_shop_tests)
            target_link_options(${tgt} PRIVATE -static-libgcc -static-libstdc++)
        endforeach()
    endif()

    add_test(NAME aalc_unit_tests COMMAND aalc_unit_tests)
    add_test(NAME aalc_shop_tests COMMAND aalc_shop_tests)
    add_test(NAME aalc_smoke_demo COMMAND aalc_smoke_demo)
    set_tests_properties(aalc_smoke_demo PROPERTIES TIMEOUT 120)

    message(STATUS "AALC: host tests enabled (aalc_smoke_demo, aalc_unit_tests)")
endif()  # AALC_BUILD_TESTS
endif()  # ANDROID
