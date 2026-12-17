#pragma once

#include <lvgl.h>
#include <iterator>

#include "kaomoji_glyphs.h"

namespace prechin::face_font {
// Only the characters in kEmotionFaces are stored. The offsets are sorted by code point.
inline constexpr lv_font_fmt_txt_cmap_t kMap = {
    kStart, kRange, 1, kOffsets, nullptr, std::size(kOffsets), LV_FONT_FMT_TXT_CMAP_SPARSE_TINY,
};

inline constexpr auto kDescriptor = [] {
    lv_font_fmt_txt_dsc_t dsc{};
    dsc.glyph_bitmap = kBitmap;
    dsc.glyph_dsc = kGlyphs;
    dsc.cmaps = &kMap;
    dsc.cmap_num = 1;
    dsc.bpp = 4;
    dsc.bitmap_format = LV_FONT_FMT_TXT_PLAIN;
    return dsc;
}();

inline constexpr auto kFont = [] {
    lv_font_t font{};
    font.get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt;
    font.get_glyph_bitmap = lv_font_get_bitmap_fmt_txt;
    font.line_height = kHeight;
    font.base_line = kBaseline;
    font.dsc = &kDescriptor;
    return font;
}();
}  // namespace prechin::face_font
