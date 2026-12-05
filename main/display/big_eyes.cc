#include "big_eyes.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <cmath>
#include <cstring>

#define TAG "BigEyes"

// 音频任务写、LVGL 定时器读的跨任务通道。
std::atomic<uint8_t> g_big_eyes_audio_level{0};
std::atomic<int64_t> g_big_eyes_audio_last_us{0};

namespace {
// 彩色配色：深蓝紫底 + 白色眼壳 + 青色眼珠 + 粉色嘴。
constexpr uint32_t kFaceBg = 0x1A1535;
constexpr uint32_t kEyeWhite = 0xFFFFFF;
constexpr uint32_t kPupilColor = 0x26C6DA;
constexpr uint32_t kMouthColor = 0xFF7BAC;
}  // namespace

lv_obj_t* BigEyes::MakeBlob(lv_obj_t* parent, int w, int h, uint32_t color) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

BigEyes::BigEyes(lv_obj_t* parent, int width, int height)
    : width_(width), height_(height),
      emotion_scale_(1.0f), emotion_pupil_dy_(0), emotion_freeze_(false),
      mouth_override_(false), mouth_override_level_(0.0f),
      mouth_level_(0.0f), blink_wait_ms_(0), blink_phase_ms_(0) {
    // 屏幕是横屏 160x128，尺寸按比例缩放，避免小屏溢出。
    eye_half_w_ = width_ * 34 / 320;
    eye_half_h_ = height_ * 41 / 240;
    eye_gap_x_ = width_ * 62 / 320;
    pupil_d_ = eye_half_w_ * 26 / 34;
    highlight_d_ = pupil_d_ * 8 / 26;
    mouth_w_ = width_ * 44 / 320;
    mouth_max_h_ = height_ * 30 / 240;
    // 相对 face_box 左上角的绝对中心坐标。
    eye_center_y_ = height_ / 2 - height_ / 12;   // 眼睛中心（略偏上）
    mouth_center_y_ = height_ / 2 + height_ / 5;  // 嘴中心（偏下）

    // 整张脸：铺满可用区域，深色底。
    face_box_ = lv_obj_create(parent);
    lv_obj_remove_style_all(face_box_);
    lv_obj_set_size(face_box_, width_, height_);
    lv_obj_set_style_bg_color(face_box_, lv_color_hex(kFaceBg), 0);
    lv_obj_set_style_bg_opa(face_box_, LV_OPA_COVER, 0);
    lv_obj_clear_flag(face_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(face_box_, LV_ALIGN_CENTER, 0, 0);

    // 眼白 -> 眼珠 -> 高光，按绘制顺序叠加。
    eye_l_ = MakeBlob(face_box_, eye_half_w_ * 2, eye_half_h_ * 2, kEyeWhite);
    eye_r_ = MakeBlob(face_box_, eye_half_w_ * 2, eye_half_h_ * 2, kEyeWhite);
    pupil_l_ = MakeBlob(face_box_, pupil_d_, pupil_d_, kPupilColor);
    pupil_r_ = MakeBlob(face_box_, pupil_d_, pupil_d_, kPupilColor);
    highlight_l_ = MakeBlob(face_box_, highlight_d_, highlight_d_, kEyeWhite);
    highlight_r_ = MakeBlob(face_box_, highlight_d_, highlight_d_, kEyeWhite);

    mouth_ = MakeBlob(face_box_, mouth_w_, 4, kMouthColor);
    lv_obj_add_flag(mouth_, LV_OBJ_FLAG_HIDDEN);

    blink_wait_ms_ = 1500;
    timer_ = lv_timer_create(TimerCb, 40, this);
    ESP_LOGI(TAG, "BigEyes ready %dx%d (eye %dx%d)", width_, height_,
             eye_half_w_ * 2, eye_half_h_ * 2);
}

BigEyes::~BigEyes() {
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
}

void BigEyes::SetVisible(bool visible) {
    if (face_box_ == nullptr) {
        return;
    }
    if (visible) {
        lv_obj_remove_flag(face_box_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(face_box_, LV_OBJ_FLAG_HIDDEN);
    }
}

bool BigEyes::SetEmotion(const char* emotion) {
    if (emotion == nullptr) {
        return false;
    }
    emotion_scale_ = 1.0f;
    emotion_pupil_dy_ = 0;
    emotion_freeze_ = false;
    mouth_override_ = false;
    mouth_override_level_ = 0.0f;

    if (std::strcmp(emotion, "neutral") == 0 || std::strcmp(emotion, "idle") == 0 ||
        std::strcmp(emotion, "robot_2") == 0) {
        // 默认：正常睁眼，无嘴。
    } else if (std::strcmp(emotion, "happy") == 0 || std::strcmp(emotion, "laughing") == 0 ||
               std::strcmp(emotion, "excited") == 0 || std::strcmp(emotion, "winking") == 0) {
        emotion_scale_ = 0.72f;   // 眯眼笑
        mouth_override_ = true;
        mouth_override_level_ = 0.55f;
    } else if (std::strcmp(emotion, "sleepy") == 0 || std::strcmp(emotion, "tired") == 0 ||
               std::strcmp(emotion, "sleeping") == 0) {
        emotion_scale_ = 0.22f;   // 快闭上
        mouth_override_ = true;
        mouth_override_level_ = 0.08f;
    } else if (std::strcmp(emotion, "surprised") == 0 || std::strcmp(emotion, "shocked") == 0 ||
               std::strcmp(emotion, "scared") == 0) {
        emotion_scale_ = 1.12f;   // 瞪大
        emotion_freeze_ = true;
        mouth_override_ = true;
        mouth_override_level_ = 0.90f;
    } else if (std::strcmp(emotion, "sad") == 0 || std::strcmp(emotion, "crying") == 0 ||
               std::strcmp(emotion, "disappointed") == 0) {
        emotion_scale_ = 0.90f;   // 眼垂
        emotion_pupil_dy_ = eye_half_h_ / 4;
    } else if (std::strcmp(emotion, "angry") == 0 || std::strcmp(emotion, "mad") == 0) {
        emotion_scale_ = 0.88f;
    } else {
        return false;  // 不认识的表情交回原 emoji 渲染。
    }
    return true;
}

void BigEyes::TimerCb(lv_timer_t* timer) {
    auto self = static_cast<BigEyes*>(lv_timer_get_user_data(timer));
    if (self != nullptr) {
        self->Update();
    }
}

void BigEyes::Update() {
    const uint32_t now = lv_tick_get();
    const float t = now / 1000.0f;

    // 眨眼：一次完整眨眼 = 闭 70ms + 睁 70ms，间隔 1.5~4 秒。
    if (blink_phase_ms_ == 0 && now >= blink_wait_ms_) {
        blink_phase_ms_ = now;
    }
    float blink = 0.0f;
    if (blink_phase_ms_ != 0) {
        const uint32_t elapsed = now - blink_phase_ms_;
        if (elapsed < 70) {
            blink = static_cast<float>(elapsed) / 70.0f;
        } else if (elapsed < 140) {
            blink = 1.0f - static_cast<float>(elapsed - 70) / 70.0f;
        } else {
            blink_phase_ms_ = 0;
            blink_wait_ms_ = now + 1500 + (now % 2600);
        }
    }

    // 呼吸起伏 2%，让静止时也像活的。
    const float breathe = 1.0f + 0.02f * sinf(t * 0.9f);
    int eye_h = static_cast<int>(eye_half_h_ * 2 * emotion_scale_ * breathe *
                                 (1.0f - 0.94f * blink));
    if (eye_h < 5) {
        eye_h = 5;  // 别压到 0，留一条眼皮缝。
    }

    // 眼珠游移：两个正弦叠加，轨迹不死板。
    int dx = 0;
    int dy = emotion_pupil_dy_;
    if (!emotion_freeze_) {
        dx = static_cast<int>(eye_half_w_ * 0.42f * sinf(t * 0.55f) +
                              eye_half_w_ * 0.16f * sinf(t * 1.7f));
        dy += static_cast<int>(eye_half_h_ * 0.20f * sinf(t * 0.8f + 1.0f));
    }

    // 只改尺寸和位置，不使用 transform_scale（小屏 draw buffer 不够会花屏）。
    // 眼白以 eye_center_y_ 为垂直中心，眨眼时高度收缩但中心不动。
    lv_obj_set_size(eye_l_, eye_half_w_ * 2, eye_h);
    lv_obj_set_size(eye_r_, eye_half_w_ * 2, eye_h);
    lv_obj_align(eye_l_, LV_ALIGN_TOP_LEFT, width_ / 2 - eye_gap_x_ - eye_half_w_,
                 eye_center_y_ - eye_h / 2);
    lv_obj_align(eye_r_, LV_ALIGN_TOP_LEFT, width_ / 2 + eye_gap_x_ - eye_half_w_,
                 eye_center_y_ - eye_h / 2);

    lv_obj_set_size(pupil_l_, pupil_d_, pupil_d_);
    lv_obj_set_size(pupil_r_, pupil_d_, pupil_d_);
    lv_obj_align(pupil_l_, LV_ALIGN_TOP_LEFT,
                 width_ / 2 - eye_gap_x_ - pupil_d_ / 2 + dx,
                 eye_center_y_ - pupil_d_ / 2 + dy);
    lv_obj_align(pupil_r_, LV_ALIGN_TOP_LEFT,
                 width_ / 2 + eye_gap_x_ - pupil_d_ / 2 + dx,
                 eye_center_y_ - pupil_d_ / 2 + dy);

    lv_obj_set_size(highlight_l_, highlight_d_, highlight_d_);
    lv_obj_set_size(highlight_r_, highlight_d_, highlight_d_);
    lv_obj_align(highlight_l_, LV_ALIGN_TOP_LEFT,
                 width_ / 2 - eye_gap_x_ - pupil_d_ / 2 + dx - highlight_d_ / 3,
                 eye_center_y_ - pupil_d_ / 2 + dy - highlight_d_ / 3);
    lv_obj_align(highlight_r_, LV_ALIGN_TOP_LEFT,
                 width_ / 2 + eye_gap_x_ - pupil_d_ / 2 + dx - highlight_d_ / 3,
                 eye_center_y_ - pupil_d_ / 2 + dy - highlight_d_ / 3);

    // 嘴：优先用情绪强制嘴型；否则跟真实音频电平（350ms 内有音频才算说话）。
    const int64_t last_us = g_big_eyes_audio_last_us.load();
    const int64_t now_us = esp_timer_get_time();
    const bool speaking = (now_us - last_us) < 350000;
    const uint8_t level = speaking ? g_big_eyes_audio_level.load() : 0;
    float target = mouth_override_ ? mouth_override_level_
                                   : (speaking ? 0.20f + 0.80f * (level / 100.0f) : 0.0f);

    mouth_level_ += (target - mouth_level_) * 0.18f;  // 缓动，避免抖动。
    const int mouth_h = static_cast<int>(mouth_level_ * mouth_max_h_);
    if (mouth_h < 4) {
        lv_obj_add_flag(mouth_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(mouth_, LV_OBJ_FLAG_HIDDEN);
    const int mouth_w = static_cast<int>(mouth_w_ * (0.55f + 0.45f * mouth_level_));
    lv_obj_set_size(mouth_, mouth_w, mouth_h);
    lv_obj_align(mouth_, LV_ALIGN_TOP_LEFT, width_ / 2 - mouth_w / 2,
                 mouth_center_y_ - mouth_h / 2);
}
