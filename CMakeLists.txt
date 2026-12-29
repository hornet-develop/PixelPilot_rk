cmake_minimum_required(VERSION 3.1)

project(pixelpilot VERSION 1.6.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(SOURCE_FILES 
        src/display/drm.cpp
        src/osd/osd_publish.cpp
        src/osd/osd_service.cpp
        src/receiver/rtp_codec_detector.cpp
        src/receiver/rtp_receiver.cpp
        src/encoding/restream/video_restreamer.hpp
        src/encoding/restream/video_restreamer.cpp
        src/encoding/dvr/dvr_common.h
        src/encoding/encoder/encoder_common.h
        src/encoding/stream_consumer.h
        src/encoding/encoder/mpp_encoder.h
        src/encoding/encoder/mpp_encoder.cpp
        src/encoding/encoder/video_encoder.h
        src/encoding/encoder/video_encoder.cpp
        src/encoding/dvr/ts_writer.h
        src/encoding/dvr/ts_writer.cpp
        src/encoding/dvr/storage_guard.cpp
        src/encoding/dvr/dvr.cpp
        src/main.cpp
        src/app/application.cpp
        src/receiver/frame_buffers.cpp
        src/receiver/video_receiver.cpp
        src/display/display.cpp
        src/display/writeback_capture.cpp
        src/encoding/encoding_pipeline.cpp
        src/osd/wfbcli.cpp
        src/network/socket_handler.cpp
        src/config/command_line.cpp
        src/config/config.cpp
        )
file(GLOB ICONS src/icons/*.png)
file(GLOB OSD_CONFIGS *_osd.json)

# Autodetect include/library paths for target system
find_package(PkgConfig REQUIRED)

pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(SPDLOG REQUIRED IMPORTED_TARGET spdlog)
pkg_check_modules(MSGPACK REQUIRED IMPORTED_TARGET msgpack)

include_directories(${PROJECT_NAME}
        ${CMAKE_SOURCE_DIR}/lib/librtp/include
)

add_subdirectory(${CMAKE_SOURCE_DIR}/lib/inih)
add_subdirectory(${CMAKE_SOURCE_DIR}/lib/librtp)
add_subdirectory(${CMAKE_SOURCE_DIR}/lib/libosd)

add_executable(${PROJECT_NAME} ${SOURCE_FILES})

target_link_libraries(${PROJECT_NAME} PRIVATE 
        rtp osd inih
        PkgConfig::LIBDRM
        PkgConfig::CAIRO
        PkgConfig::SPDLOG
        PkgConfig::MSGPACK
        rockchip_mpp pthread m rt
)

if(CMAKE_BUILD_TYPE MATCHES "Debug")
  add_compile_definitions(SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror -fsanitize=undefined -fsanitize=address")
  target_link_options(${PROJECT_NAME}
          BEFORE PUBLIC -fsanitize=undefined PUBLIC -fsanitize=address
  )
endif()

target_include_directories(${PROJECT_NAME}
        PUBLIC "${PROJECT_BINARY_DIR}"
)
target_include_directories(${PROJECT_NAME}
        PRIVATE "${CMAKE_SOURCE_DIR}/src"
)

configure_file("${PROJECT_NAME}_config.h.in" "${PROJECT_NAME}_config.h")

include(GNUInstallDirs)
install(TARGETS ${PROJECT_NAME}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES ${ICONS}
        DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/${PROJECT_NAME}
)
install(FILES ${OSD_CONFIGS}
        DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/${PROJECT_NAME}
)
