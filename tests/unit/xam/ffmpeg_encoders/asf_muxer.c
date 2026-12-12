// The FFmpeg ASF muxer, which the SDK build leaves out, built for the XMP decoder tests only.
#include "config.h"
#undef CONFIG_ASF_MUXER
#define CONFIG_ASF_MUXER 1
#undef CONFIG_ASF_STREAM_MUXER
#define CONFIG_ASF_STREAM_MUXER 0
#include "libavformat/asfenc.c"

const AVOutputFormat* rex_test_asf_muxer(void) {
  return &ff_asf_muxer;
}
