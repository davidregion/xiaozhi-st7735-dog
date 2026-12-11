#ifndef DESK_DISPLAY_H
#define DESK_DISPLAY_H

#include "lvgl.h"

#include <atomic>
#include <cstdint>

// 桌显天气数据：HTTP 拉取任务或 AI(MCP) 回写都更新这里，桌显定时器读取显示。
struct DeskWeather {
    std::atomic<int16_t> temperature{0};   // 摄氏度 *10，例如 76 = 7.6℃
    std::atomic<uint8_t> humidity{0};      // 0-100
    std::atomic<uint8_t> code{0};          // WMO weather code
    std::atomic<bool> valid{false};        // 是否拿到过有效数据
    std::atomic<int64_t> updated_ms{0};    // 更新时间 (esp_timer 毫秒)
};
DeskWeather& GetDeskWeather();

// 显示"活动"时间戳（毫秒）。表情/对话/说话时刷新，超时后回桌显。
extern std::atomic<int64_t> g_display_activity_ms;
void MarkDisplayActivity();

// 天气拉取：网络可用后调用一次，内部起后台任务定时刷新（30 分钟）。
// 潍坊坐标固定，免密钥 Open-Meteo。
void StartWeatherFetch();

// 注册天气回写 MCP 工具，让 AI 播报天气时把数据写到桌显。
void RegisterDeskMcpTools();

// 桌面时钟显示（空闲时的默认界面）。
class DeskDisplay {
public:
    DeskDisplay(lv_obj_t* parent, int width, int height, const lv_font_t* font);
    ~DeskDisplay();

    void SetVisible(bool visible);
    bool IsVisible() const { return visible_; }

private:
    lv_obj_t* face_;
    lv_obj_t* time_label_;      // 七段数码管容器（绿色大号时分秒）
    lv_obj_t* date_label_;
    lv_obj_t* weather_label_;
    lv_obj_t* alarm_icon_;      // ⏰ 图标（圆+指针自绘，不依赖 emoji 字体）
    lv_obj_t* alarm_label_;     // 闹钟描述（"未设闹钟" / "N 个 · 最近"，小字）
    lv_obj_t* alarm_time_label_;// 最近闹钟时间 HH:MM（单独放大、醒目色）
    int width_;
    int height_;
    bool visible_;
    lv_timer_t* timer_;
    const lv_font_t* font_;

    // 七段数码管：6 位数字 (HHMMSS)，每位 7 段；冒号用两个小方块
    lv_obj_t* seg_[6][7];
    lv_obj_t* colon_[2];
    void SetDigit(int pos, int digit);
    void DrawClock(int hour, int minute, int second);

    static void TimerCb(lv_timer_t* timer);
    void Update();
};

#endif  // DESK_DISPLAY_H
