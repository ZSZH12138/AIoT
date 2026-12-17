#pragma once

#include <string_view>

namespace prechin {
struct EmotionFace {
    std::string_view emotion;
    const char* face;
};

// These UTF-8 strings also supply the character set for the embedded face font.
inline constexpr EmotionFace kEmotionFaces[] = {
    {"neutral", "o(=•ェ•=)m"},
    {"happy", "(≧▽≦)"},
    {"laughing", "ヽ(o^ ^o)ﾉ"},
    {"funny", "(=｀ェ´=)"},
    {"sad", "( ´•︵•` )"},
    {"angry", "(╬ Ò 益 Ó)"},
    {"crying", "(╥﹏╥)"},
    {"loving", "(๑♡3♡๑)"},
    {"embarrassed", "(⁄ ⁄•⁄ω⁄•⁄ ⁄)"},
    {"surprised", "(ﾟДﾟ;)"},
    {"shocked", "(lllﾟДﾟ)"},
    {"thinking", "(｡･ω･｡)？"},
    {"winking", "(^_~)☆"},
    {"cool", "(⌐■_■)"},
    {"relaxed", "( ´ ▽ ` )ﾉ"},
    {"delicious", "(๑´ڡ`๑)"},
    {"kissy", "( ˘ ³˘)♥"},
    {"confident", "(ง •̀_•́)ง"},
    {"sleepy", "(－ω－) zzZ"},
    {"silly", "ヾ(≧▽≦*)o"},
    {"confused", "(・_・;)?"},
};

inline constexpr const EmotionFace* FindEmotion(std::string_view name) {
    for (const auto& entry : kEmotionFaces) {
        if (entry.emotion == name) {
            return &entry;
        }
    }
    return nullptr;
}
}  // namespace prechin
