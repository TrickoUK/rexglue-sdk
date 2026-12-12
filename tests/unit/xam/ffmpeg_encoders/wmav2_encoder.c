// The FFmpeg WMA v2 encoder, which the SDK build leaves out, built for the XMP decoder tests only.
// The tests encode a made-up tone with it, so no audio file is stored in the repository.
#include "config.h"
#undef CONFIG_WMAV1_ENCODER
#define CONFIG_WMAV1_ENCODER 0
#undef CONFIG_WMAV2_ENCODER
#define CONFIG_WMAV2_ENCODER 1
#include "libavcodec/wmaenc.c"

const AVCodec* rex_test_wmav2_encoder(void) {
  return &ff_wmav2_encoder;
}
