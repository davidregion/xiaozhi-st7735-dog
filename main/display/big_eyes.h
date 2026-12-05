#ifndef BIG_EYES_H
#define BIG_EYES_H

#include "lvgl.h"

#include <atomic>
#include <cstdint>

// 音频输出电平（0-100）与最后一次写入时间（微秒），由 audio_service 写入，
// 大眼睛定时器读取，实现“说话才张嘴”。
extern std::atomic<uint8_t> g_big_eyes_audio_level;
extern std::atomic<int64_t> g_big_eyes_audio_last_us;

// 用 LVGL 几何图形绘制的彩色大眼睛表情。
// 纯代码绘制，不占用 flash 图片资源；眨眼/张嘴只改尺寸，不用 transform_scale。
class BigEyes {
public:
    BigEyes(lv_obj_t* parent, int width, int height);
    ~BigEyes();

    // 把小智的表情名映射为眼睛形态。
    // 返回 true 表示该函数处理了这个表情（调用方应跳过原有 emoji 渲染）。
    bool SetEmotion(const char* emotion);

    // 显示/隐藏整张脸（桌显与表情互斥切换用）。
    void SetVisible(bool visible);

private:
    lv_obj_t* face_box_;      // 整块脸（深色底）
    lv_obj_t* eye_l_;         // 左眼白
    lv_obj_t* eye_r_;         // 右眼白
    lv_obj_t* pupil_l_;       // 左眼珠
    lv_obj_t* pupil_r_;       // 右眼珠
    lv_obj_t* highlight_l_;   // 左高光
    lv_obj_t* highlight_r_;   // 右高光
    lv_obj_t* mouth_;         // 嘴（默认隐藏）

    int width_;
    int height_;

    int eye_half_w_;
    int eye_half_h_;
    int eye_gap_x_;
    int pupil_d_;
    int highlight_d_;
    int mouth_w_;
    int mouth_max_h_;
    int eye_center_y_;
    int mouth_center_y_;

    float emotion_scale_;     // 当前情绪的睁开倍率
    int emotion_pupil_dy_;    // 情绪引起的眼珠垂直偏移
    bool emotion_freeze_;     // 眼珠是否定住（惊讶）
    bool mouth_override_;     // 情绪是否强制嘴型（开心/困倦）
    float mouth_override_level_; // 情绪强制的嘴张合 0-1

    float mouth_level_;       // 平滑后的嘴张合 0-1
    uint32_t blink_wait_ms_;  // 距离下次眨眼
    uint32_t blink_phase_ms_; // 眨眼动画计时，0 表示未在眨眼

    lv_timer_t* timer_;

    static void TimerCb(lv_timer_t* timer);
    void Update();

    lv_obj_t* MakeBlob(lv_obj_t* parent, int w, int h, uint32_t color);
};

#endif  // BIG_EYES_H
