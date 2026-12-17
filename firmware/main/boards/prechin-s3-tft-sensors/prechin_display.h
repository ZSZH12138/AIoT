#pragma once

#include "display/lcd_display.h"
#include "kaomoji.h"
#include "music_policy.h"

#include <string>

// JSON array used by the endpoint's restricted tools/list response.
const char* ScreenToolsJson();
bool ValidMusicText(const std::string& text);

class PrechinDisplay : public SpiLcdDisplay {
public:
    PrechinDisplay(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel);
    void SetupUI() override;
    bool SetEmotion(const char* emotion) override;
    void SetStatus(const char* status) override;
    void SetChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;
    void SetTheme(Theme* theme) override;
    void RegisterScreenTools();
    void SetMusicText(const std::string& text);
    void SetMusicView(const music_detail::View& view);
    void SetMusicActive(bool active);
    void SetVibrationFace(bool active);
    void SetMusicCover(std::unique_ptr<LvglImage> image);

private:
    bool DrawFace(const prechin::EmotionFace& face, const char* source);
    std::string StateJson();
    void SetupMusicUI();
    void RenderMusicView();
    std::string emotion_ = "neutral";
    std::string face_ = prechin::kEmotionFaces[0].face;
    std::string text_;
    std::string source_ = "startup";
    bool suppress_status_neutral_ = false;
    bool received_reply_emotion_ = false;
    bool vibration_face_ = false;
    bool music_visible_ = false;
    music_detail::View music_view_;
    lv_obj_t* music_page_ = nullptr;
    lv_obj_t* music_cover_ = nullptr;
    lv_obj_t* music_placeholder_ = nullptr;
    lv_obj_t* music_title_ = nullptr;
    lv_obj_t* music_artist_ = nullptr;
    lv_obj_t* music_lyric_ = nullptr;
    lv_obj_t* music_clock_ = nullptr;
    lv_obj_t* music_elapsed_ = nullptr;
    lv_obj_t* music_duration_ = nullptr;
    lv_obj_t* music_progress_ = nullptr;
    std::unique_ptr<LvglImage> music_cover_cached_;
};
