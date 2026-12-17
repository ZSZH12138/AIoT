#include "prechin_display.h"
#include "../prechin-common/kaomoji_font.h"
#include "display/lvgl_display/lvgl_image.h"

#include "assets/lang_config.h"
#include "config.h"
#include "mcp_server.h"
#include "vibration_reaction.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr const char* kEmotionNames =
    "neutral, happy, laughing, funny, sad, angry, crying, loving, embarrassed, surprised, "
    "shocked, thinking, winking, cool, relaxed, delicious, kissy, confident, sleepy, silly, "
    "confused";

// Reject malformed UTF-8 and terminal/control characters before handing remote text to LVGL.
bool ValidText(const std::string& text) {
    if (text.size() > 512) {
        return false;
    }
    for (size_t i = 0; i < text.size();) {
        auto first = static_cast<unsigned char>(text[i++]);
        if (first < 0x80) {
            if ((first < 0x20 && first != '\n' && first != '\t') || first == 0x7f) {
                return false;
            }
            continue;
        }
        int count;
        uint32_t value;
        uint32_t minimum;
        if (first >= 0xc2 && first <= 0xdf) {
            count = 1;
            value = first & 0x1f;
            minimum = 0x80;
        } else if (first >= 0xe0 && first <= 0xef) {
            count = 2;
            value = first & 0x0f;
            minimum = 0x800;
        } else if (first >= 0xf0 && first <= 0xf4) {
            count = 3;
            value = first & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + count > text.size()) {
            return false;
        }
        while (count--) {
            auto next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xc0) != 0x80) {
                return false;
            }
            value = (value << 6) | (next & 0x3f);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
            return false;
        }
    }
    return true;
}
}  // namespace

const char* ScreenToolsJson() {
    // Keep these names/limits in sync with RegisterScreenTools below.
    return R"json([
{"name":"self.screen.set_emotion","description":"Show an emotion kaomoji on the ESP32 screen. Valid emotions: neutral, happy, laughing, funny, sad, angry, crying, loving, embarrassed, surprised, shocked, thinking, winking, cool, relaxed, delicious, kissy, confident, sleepy, silly, confused. The next voice reply resumes automatic emotion display.","inputSchema":{"type":"object","properties":{"emotion":{"type":"string","maxLength":24}},"required":["emotion"],"additionalProperties":false}},
{"name":"self.screen.show_text","description":"Show text on the ESP32 screen, up to 512 UTF-8 bytes. Optional emotion selects a kaomoji; omit or use empty string to keep the current face. The next voice message replaces this text. Chinese requires an available font glyph.","inputSchema":{"type":"object","properties":{"text":{"type":"string","maxLength":512},"emotion":{"type":"string","maxLength":24,"default":""}},"required":["text"],"additionalProperties":false}},
{"name":"self.screen.get_state","description":"Read the current screen emotion, kaomoji, text and dimensions.","inputSchema":{"type":"object","properties":{},"additionalProperties":false}}
])json";
}

PrechinDisplay::PrechinDisplay(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel)
    : SpiLcdDisplay(io, panel, DISPLAY_WIDTH, DISPLAY_HEIGHT, 0, 0, false, false, false) {}

void PrechinDisplay::SetupUI() {
    if (IsSetupUICalled()) {
        return;
    }
    SpiLcdDisplay::SetupUI();
    DrawFace(prechin::kEmotionFaces[0], "startup");
    SetupMusicUI();
}

bool PrechinDisplay::DrawFace(const prechin::EmotionFace& requested, const char* source) {
    DisplayLockGuard lock(this);
    if (!lock || !emoji_label_) {
        return false;
    }
    const auto* reaction = vibration_face_ ? prechin::FindEmotion("confused") : nullptr;
    const auto& face = reaction ? *reaction : requested;
    if (gif_controller_) {
        gif_controller_->Stop();
        gif_controller_.reset();
    }
    lv_obj_set_style_text_font(emoji_label_, &prechin::face_font::kFont, 0);
    lv_obj_set_style_text_letter_space(emoji_label_, 0, 0);
    lv_label_set_text(emoji_label_, face.face);
    emotion_ = face.emotion;
    face_ = face.face;
    source_ = source;
    emotion_uses_image_ = false;
    if (music_visible_) {
        if (emoji_box_)
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        ShowEmotion();
    }
    ESP_LOGI("PrechinDisplay", "emotion=%s source=%s", emotion_.c_str(), source);
    return true;
}

void PrechinDisplay::SetVibrationFace(bool active) {
    vibration_face_ = active;
    if (active)
        SetEmotion("confused");
}

bool PrechinDisplay::SetEmotion(const char* emotion) {
    if (!emotion) {
        return false;
    }
    // The application resets neutral immediately after a listening/idle status change.
    // Keep the last reply visible, but accept genuine neutral LLM messages afterwards.
    if (suppress_status_neutral_ && strcmp(emotion, "neutral") == 0) {
        suppress_status_neutral_ = false;
        return true;
    }
    suppress_status_neutral_ = false;
    const auto* face = prechin::FindEmotion(emotion);
    bool shown = DrawFace(face ? *face : prechin::kEmotionFaces[0], "automatic");
    if (shown) {
        received_reply_emotion_ = true;
    }
    return shown;
}

void PrechinDisplay::SetStatus(const char* status) {
    if (!status) {
        return;
    }
    suppress_status_neutral_ = strcmp(status, Lang::Strings::STANDBY) == 0 ||
                               strcmp(status, Lang::Strings::LISTENING) == 0 ||
                               strcmp(status, Lang::Strings::CONNECTING) == 0;
    if (suppress_status_neutral_) {
        received_reply_emotion_ = false;
    }
    SpiLcdDisplay::SetStatus(status);
    // The first listening window carries the card prompt, not microphone audio.
    if ((strcmp(status, Lang::Strings::CONNECTING) == 0 ||
         strcmp(status, Lang::Strings::LISTENING) == 0) &&
        RfidGreetingPending()) {
        ShowNotification("刷卡唤醒中", 6500);
    }
}

void PrechinDisplay::SetChatMessage(const char* role, const char* content) {
    if (!role || !content) {
        return;
    }
    if (strcmp(role, "user") == 0) {
        received_reply_emotion_ = false;
    } else if (strcmp(role, "assistant") == 0 && !received_reply_emotion_) {
        DrawFace(prechin::kEmotionFaces[0], "reply_fallback");
    }
    text_ = content;
    SpiLcdDisplay::SetChatMessage(role, content);
}

void PrechinDisplay::ClearChatMessages() {
    text_.clear();
    SpiLcdDisplay::ClearChatMessages();
}

void PrechinDisplay::SetTheme(Theme* theme) {
    SpiLcdDisplay::SetTheme(theme);
    const auto* face = prechin::FindEmotion(emotion_);
    std::string source = source_;
    DrawFace(face ? *face : prechin::kEmotionFaces[0], source.c_str());
    DisplayLockGuard lock(this);
    if (lock && music_page_) {
        RenderMusicView();
    }
}

std::string PrechinDisplay::StateJson() {
    DisplayLockGuard lock(this);
    if (!lock)
        return "{}";
    CJsonUniquePtr state(cJSON_CreateObject());
    if (!state) {
        return "{}";
    }
    cJSON_AddStringToObject(state.get(), "emotion", emotion_.c_str());
    cJSON_AddStringToObject(state.get(), "face", face_.c_str());
    cJSON_AddStringToObject(state.get(), "text", text_.c_str());
    cJSON_AddStringToObject(state.get(), "source", source_.c_str());
    cJSON_AddNumberToObject(state.get(), "width", width());
    cJSON_AddNumberToObject(state.get(), "height", height());
    cJSON_AddBoolToObject(state.get(), "music_visible", music_visible_);
    auto music = cJSON_AddObjectToObject(state.get(), "music");
    cJSON_AddStringToObject(music, "track", music_view_.track.c_str());
    cJSON_AddStringToObject(music, "title", music_view_.title.c_str());
    cJSON_AddStringToObject(music, "artist", music_view_.artist.c_str());
    cJSON_AddStringToObject(music, "lyric", music_view_.lyric.c_str());
    cJSON_AddStringToObject(music, "clock", music_view_.clock.c_str());
    cJSON_AddNumberToObject(music, "position_ms", music_view_.position_ms);
    cJSON_AddNumberToObject(music, "duration_ms", music_view_.duration_ms);
    cJSON_AddBoolToObject(music, "cover_visible", music_visible_ && music_cover_cached_ != nullptr);
    CJsonStringUniquePtr result(cJSON_PrintUnformatted(state.get()));
    return result ? std::string(result.get()) : "{}";
}

void PrechinDisplay::RegisterScreenTools() {
    auto& server = McpServer::GetInstance();
    // Keep the handlers callable, but omit them from voice-session model discovery.
    // The dedicated endpoint publishes ScreenToolsJson; publishing both causes
    // duplicate tool names when the cloud merges device and endpoint tools.
    // McpServer::DoToolCall schedules callbacks on Application's main task.
    server.AddUserOnlyTool(
        "self.screen.set_emotion",
        std::string("Show an emotion kaomoji on the screen. Valid emotions: ") + kEmotionNames +
            ". The next voice reply resumes automatic emotion display.",
        PropertyList({Property("emotion", kPropertyTypeString).SetMaxLength(24)}),
        [this](const PropertyList& properties) -> ToolResult {
            const auto* face = prechin::FindEmotion(properties["emotion"].value<std::string>());
            if (!face) {
                ESP_LOGW("PrechinDisplay", "tool=set_emotion result=invalid_emotion");
                return std::unexpected("Unsupported emotion");
            }
            if (!DrawFace(*face, "mcp")) {
                ESP_LOGW("PrechinDisplay", "tool=set_emotion result=display_not_ready");
                return std::unexpected("Display is not ready");
            }
            ESP_LOGI("PrechinDisplay", "tool=set_emotion result=ok emotion=%s", emotion_.c_str());
            return ReturnValue(StateJson());
        });
    server.AddUserOnlyTool(
        "self.screen.show_text",
        "Show text on the screen, up to 512 UTF-8 bytes. Optional emotion selects a kaomoji; "
        "empty keeps the current face. The next voice message replaces this text. "
        "Chinese requires an available font glyph.",
        PropertyList({Property("text", kPropertyTypeString).SetMaxLength(512),
                      Property("emotion", kPropertyTypeString, std::string()).SetMaxLength(24)}),
        [this](const PropertyList& properties) -> ToolResult {
            const auto& text = properties["text"].value<std::string>();
            const auto& emotion = properties["emotion"].value<std::string>();
            const auto* face = prechin::FindEmotion(emotion);
            if (!ValidText(text)) {
                ESP_LOGW("PrechinDisplay", "tool=show_text result=invalid_text");
                return std::unexpected(
                    "Text must be valid UTF-8, at most 512 bytes, without controls");
            }
            if (!emotion.empty() && !face) {
                ESP_LOGW("PrechinDisplay", "tool=show_text result=invalid_emotion");
                return std::unexpected("Unsupported emotion");
            }
            if (!IsSetupUICalled() || !chat_message_label_) {
                ESP_LOGW("PrechinDisplay", "tool=show_text result=display_not_ready");
                return std::unexpected("Display is not ready");
            }
            if (face && !DrawFace(*face, "mcp")) {
                ESP_LOGW("PrechinDisplay", "tool=show_text result=display_not_ready");
                return std::unexpected("Display is not ready");
            }
            text_ = text;
            source_ = "mcp";
            SpiLcdDisplay::SetChatMessage("system", text.c_str());
            ESP_LOGI("PrechinDisplay", "tool=show_text result=ok bytes=%u emotion=%s",
                     static_cast<unsigned>(text.size()), emotion_.c_str());
            return ReturnValue(StateJson());
        });
    server.AddUserOnlyTool(
        "self.screen.get_state", "Read the screen emotion, kaomoji, text and dimensions.",
        PropertyList(), [this](const PropertyList&) -> ReturnValue {
            ESP_LOGI("PrechinDisplay", "tool=get_state result=ok emotion=%s", emotion_.c_str());
            return StateJson();
        });
}

bool ValidMusicText(const std::string& text) { return text.size() <= 240 && ValidText(text); }
void PrechinDisplay::SetMusicText(const std::string& text) {
    auto view = music_view_;
    view.title = text;
    SetMusicView(view);
}

void PrechinDisplay::SetupMusicUI() {
    DisplayLockGuard lock(this);
    if (!lock || music_page_)
        return;
    music_page_ = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(music_page_);
    lv_obj_set_size(music_page_, width(), height());
    lv_obj_set_style_bg_color(music_page_, lv_color_hex(0x101823), 0);
    lv_obj_set_style_bg_opa(music_page_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(music_page_, lv_color_hex(0xf3f6fa), 0);
    lv_obj_remove_flag(music_page_, LV_OBJ_FLAG_SCROLLABLE);
    auto label = [this](int x, int y, int w, int h) {
        auto obj = lv_label_create(music_page_);
        lv_obj_set_pos(obj, x, y);
        lv_obj_set_size(obj, w, h);
        lv_label_set_text(obj, "");
        return obj;
    };
    auto heading = label(12, 9, 145, 18);
    lv_obj_set_style_text_font(heading, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(heading, lv_color_hex(0x85a8b5), 0);
    lv_label_set_text(heading, "NOW PLAYING");
    music_clock_ = label(171, 9, 57, 18);
    lv_obj_set_style_text_font(music_clock_, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(music_clock_, LV_TEXT_ALIGN_RIGHT, 0);
    music_placeholder_ = label(72, 36, 96, 96);
    lv_obj_set_style_bg_color(music_placeholder_, lv_color_hex(0x253444), 0);
    lv_obj_set_style_bg_opa(music_placeholder_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(music_placeholder_, 8, 0);
    lv_obj_set_style_text_align(music_placeholder_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(music_placeholder_, 35, 0);
    lv_obj_set_style_text_font(music_placeholder_, &lv_font_montserrat_14, 0);
    lv_label_set_text(music_placeholder_, "MUSIC");
    music_cover_ = lv_image_create(music_page_);
    lv_obj_set_pos(music_cover_, 72, 36);
    lv_obj_set_size(music_cover_, 96, 96);
    lv_obj_add_flag(music_cover_, LV_OBJ_FLAG_HIDDEN);
    music_title_ = label(12, 140, 216, 32);
    music_artist_ = label(12, 176, 216, 32);
    // LVGL retains this template pointer for the lifetime of the labels.
    static const lv_anim_t title_scroll = [] {
        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_delay(&anim, 2000);
        lv_anim_set_reverse_delay(&anim, 2000);
        lv_anim_set_repeat_delay(&anim, 2000);
        lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
        return anim;
    }();
    for (auto obj : {music_title_, music_artist_}) {
        lv_label_set_long_mode(obj, LV_LABEL_LONG_SCROLL);
        lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_anim_duration(obj, lv_anim_speed(35), 0);
        lv_obj_set_style_anim(obj, &title_scroll, 0);
    }
    lv_obj_set_style_text_color(music_artist_, lv_color_hex(0xa6b4c6), 0);
    music_lyric_ = label(12, 224, 216, 32);
    lv_label_set_long_mode(music_lyric_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_duration(music_lyric_, lv_anim_speed(35), 0);
    lv_obj_set_style_text_align(music_lyric_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(music_lyric_, lv_color_hex(0x8de1d0), 0);
    music_progress_ = lv_bar_create(music_page_);
    lv_obj_set_pos(music_progress_, 12, 282);
    lv_obj_set_size(music_progress_, 216, 4);
    lv_bar_set_range(music_progress_, 0, 1000);
    lv_obj_set_style_bg_color(music_progress_, lv_color_hex(0x344357), LV_PART_MAIN);
    lv_obj_set_style_bg_color(music_progress_, lv_color_hex(0x8de1d0), LV_PART_INDICATOR);
    music_elapsed_ = label(12, 295, 105, 18);
    music_duration_ = label(123, 295, 105, 18);
    for (auto obj : {music_elapsed_, music_duration_})
        lv_obj_set_style_text_font(obj, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_align(music_duration_, LV_TEXT_ALIGN_RIGHT, 0);
    RenderMusicView();
    lv_obj_add_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
}

void PrechinDisplay::RenderMusicView() {
    if (!music_page_)
        return;
    auto update = [](lv_obj_t* label, const std::string& value) {
        if (value != lv_label_get_text(label))
            lv_label_set_text(label, value.c_str());
    };
    auto single_line = [](lv_obj_t* label, std::string text) {
        for (auto& c : text)
            if (c == '\n' || c == '\r')
                c = ' ';
        // A short line must never overflow vertically and start a y animation.
        auto font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
        const int height = std::max<int>(32, lv_font_get_line_height(font));
        if (lv_obj_get_height(label) != height)
            lv_obj_set_height(label, height);
        if (text != lv_label_get_text(label)) {
            // Reset the old song/verse offset; unchanged progress updates leave
            // the current animation running, including its endpoint pauses.
            auto mode = lv_label_get_long_mode(label);
            lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
            lv_label_set_text(label, text.c_str());
            lv_label_set_long_mode(label, mode);
        }
    };
    single_line(music_title_, music_view_.title.empty() ? "音乐播放" : music_view_.title);
    single_line(music_artist_, music_view_.artist);
    single_line(music_lyric_, music_view_.lyric.empty() ? "等待歌词" : music_view_.lyric);
    update(music_clock_, music_view_.clock.empty() ? "--:--" : music_view_.clock);
    auto time = [](int64_t value) -> std::string {
        if (value < 0)
            return "--:--";
        char text[24];
        snprintf(text, sizeof(text), "%02ld:%02ld", static_cast<long>(value / 60000),
                 static_cast<long>(value / 1000 % 60));
        return text;
    };
    update(music_elapsed_, time(music_view_.position_ms));
    update(music_duration_, time(music_view_.duration_ms ? music_view_.duration_ms : -1LL));
    int value = music_view_.position_ms < 0 || music_view_.duration_ms == 0
                    ? 0
                    : std::min<int64_t>(
                          1000, int64_t(music_view_.position_ms) * 1000 / music_view_.duration_ms);
    lv_bar_set_value(music_progress_, value, LV_ANIM_OFF);
}

void PrechinDisplay::SetMusicView(const music_detail::View& view) {
    DisplayLockGuard lock(this);
    if (!lock)
        return;
    if (music_view_.track != view.track && music_cover_) {
        lv_obj_add_flag(music_cover_, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(music_cover_, nullptr);
        music_cover_cached_.reset();
        lv_obj_remove_flag(music_placeholder_, LV_OBJ_FLAG_HIDDEN);
    }
    music_view_ = view;
    RenderMusicView();
}

void PrechinDisplay::SetMusicActive(bool active) {
    DisplayLockGuard lock(this);
    if (!lock || !music_page_)
        return;
    music_visible_ = active;
    if (active) {
        if (preview_timer_)
            esp_timer_stop(preview_timer_);
        if (preview_image_)
            lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        if (emoji_box_)
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        if (emoji_label_)
            lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(music_page_);
    } else {
        lv_obj_add_flag(music_page_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(music_cover_, LV_OBJ_FLAG_HIDDEN);
        lv_image_set_src(music_cover_, nullptr);
        music_cover_cached_.reset();
        lv_obj_remove_flag(music_placeholder_, LV_OBJ_FLAG_HIDDEN);
        if (emoji_box_)
            lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        ShowEmotion();
    }
}

void PrechinDisplay::SetMusicCover(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (!lock || !music_cover_)
        return;
    lv_obj_add_flag(music_cover_, LV_OBJ_FLAG_HIDDEN);
    lv_image_set_src(music_cover_, nullptr);
    music_cover_cached_ = std::move(image);
    if (music_cover_cached_) {
        lv_image_set_src(music_cover_, music_cover_cached_->image_dsc());
        lv_image_set_scale(music_cover_, 256);
        lv_obj_remove_flag(music_cover_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(music_placeholder_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(music_placeholder_, LV_OBJ_FLAG_HIDDEN);
    }
}
