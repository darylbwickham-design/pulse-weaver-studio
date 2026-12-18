cmake_minimum_required(VERSION 3.28...3.30)

if(NOT WIN32)
  find_package(zstd CONFIG REQUIRED)
endif()

find_package(FFmpeg REQUIRED avcodec avdevice avutil avformat)

add_library(media-playback INTERFACE)
add_library(OBS::media-playback ALIAS media-playback)

target_sources(
  media-playback
  INTERFACE
    media-playback/cache.c
    media-playback/cache.h
    media-playback/closest-format.h
    media-playback/decode.c
    media-playback/decode.h
    media-playback/media-playback.c
    media-playback/media-playback.h
    media-playback/media.c
    media-playback/media.h
)

target_include_directories(media-playback INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(media-playback INTERFACE FFmpeg::avcodec FFmpeg::avdevice FFmpeg::avutil FFmpeg::avformat)
if(WIN32)
  target_link_libraries(media-playback INTERFACE cabinet)
else()
  target_link_libraries(media-playback INTERFACE zstd::libzstd_static)
endif()
