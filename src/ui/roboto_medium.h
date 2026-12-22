#pragma once

#include <span>

#include <rex/types.h>

namespace rex::ui {

/** Roboto-Medium.ttf, compressed for ImFontAtlas::AddFontFromMemoryCompressedTTF. */
std::span<const u8> GetRobotoMediumCompressed();

}  // namespace rex::ui
