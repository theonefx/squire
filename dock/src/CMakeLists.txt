cmake_minimum_required(VERSION 3.16)

set(BROOKESIA_DEMO "${CMAKE_CURRENT_SOURCE_DIR}/../demo/examples/esp-idf/03_esp-brookesia")
if(NOT IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/managed_components" OR
   NOT EXISTS "${BROOKESIA_DEMO}/dependencies.lock")
    message(FATAL_ERROR
        "Run idf.py -C dock/demo/examples/esp-idf/03_esp-brookesia reconfigure "
        "from the repository root to prepare the shared components.")
endif()

set(EXTRA_COMPONENT_DIRS "${BROOKESIA_DEMO}/components")
set(SDKCONFIG_DEFAULTS "${BROOKESIA_DEMO}/sdkconfig.defaults;${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 沿用示例的依赖版本，共享下载目录。构建目录中的锁文件由本工程独立使用。
set(DOCK_DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
if(NOT EXISTS "${DOCK_DEPENDENCIES_LOCK}")
    configure_file("${BROOKESIA_DEMO}/dependencies.lock" "${DOCK_DEPENDENCIES_LOCK}" COPYONLY)
endif()
idf_build_set_property(DEPENDENCIES_LOCK "${DOCK_DEPENDENCIES_LOCK}")
project(squire_dock)
