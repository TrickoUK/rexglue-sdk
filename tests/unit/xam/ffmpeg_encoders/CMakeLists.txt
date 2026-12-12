# Test-only FFmpeg encoder and muxer: the XMP decoder tests make a WMA song in memory with them.
set(FFMPEG_DIR "${PROJECT_SOURCE_DIR}/thirdparty/FFmpeg")
add_library(
  rex_test_ffmpeg_encoders STATIC wmav2_encoder.c asf_muxer.c ${FFMPEG_DIR}/libavformat/riffenc.c
)
target_include_directories(rex_test_ffmpeg_encoders PRIVATE ${FFMPEG_DIR})
if (WIN32)
  target_include_directories(
    rex_test_ffmpeg_encoders PRIVATE ${FFMPEG_DIR}/compat/atomics/win32
  )
else ()
  target_include_directories(rex_test_ffmpeg_encoders PRIVATE ${FFMPEG_DIR}/compat/atomics/gcc)
endif ()
target_compile_definitions(rex_test_ffmpeg_encoders PRIVATE HAVE_AV_CONFIG_H _USE_MATH_DEFINES)
target_compile_options(rex_test_ffmpeg_encoders PRIVATE -w)
target_link_libraries(rex_test_ffmpeg_encoders PUBLIC libavformat libavcodec libavutil)
