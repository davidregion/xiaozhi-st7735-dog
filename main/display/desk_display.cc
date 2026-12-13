#include "desk_display.h"

#include "board.h"
#include "mcp_server.h"
#include "alarm_clock.h"
#include "application.h"
#include "device_state.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#define TAG "DeskDisplay"

// 七段数码管段码：bit0=a(上) bit1=b(右上) bit2=c(右下) bit3=d(下)
//                 bit4=e(左下) bit5=f(左上) bit6=g(中)
static const uint8_t kSevenSegDigits[10] = {
    0x3F,  // 0: abcdef
    0x06,  // 1: bc
    0x5B,  // 2: abdeg
    0x4F,  // 3: abcdg
    0x66,  // 4: bcfg
    0x6D,  // 5: acdfg
    0x7D,  // 6: acdefg
    0x07,  // 7: abc
    0x7F,  // 8: abcdefg
    0x6F,  // 9: abcdfg
};

// ---------- 共享状态 ----------
DeskWeather& GetDeskWeather() {
    static DeskWeather w;
    return w;
}

std::atomic<int64_t> g_display_activity_ms{0};

void MarkDisplayActivity() {
    g_display_activity_ms.store(esp_timer_get_time() / 1000);
}

// ---------- 天气拉取（潍坊，免密钥 Open-Meteo）----------
static const char* kWmoText(uint8_t code) {
    if (code == 0) return "晴";
    if (code <= 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code >= 61 && code <= 67) return "雨";
    if (code >= 71 && code <= 77) return "雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code >= 85 && code <= 86) return "阵雪";
    if (code >= 95) return "雷雨";
    return "云";
}

// 判断网络栈是否就绪。设备进入 Idle 说明 WiFi 已连、协议已启动、lwIP 已初始化，
// 此时调用 HTTP 客户端才安全。在 Starting/WifiConfiguring 阶段调用会触发
// "tcpip_send_msg_wait_sem Invalid mbox" 断言导致重启。
static bool NetworkReady() {
    auto state = Application::GetInstance().GetDeviceState();
    return state >= kDeviceStateIdle;
}

static void WeatherFetchTask(void* arg) {
    constexpr int kIntervalMs = 30 * 60 * 1000;
    while (true) {
        // 必须等网络就绪后再发第一个请求，否则开机阶段直接崩溃。
        while (!NetworkReady()) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }

        // 等网络就绪：最多重试几次，失败就等下一轮。
        bool ok = false;
        for (int attempt = 0; attempt < 5 && !ok; ++attempt) {
            auto network = Board::GetInstance().GetNetwork();
            if (network == nullptr) {
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
            auto http = network->CreateHttp(0);
            if (!http) {
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
            const char* url =
                "http://api.open-meteo.com/v1/forecast"
                "?latitude=36.71&longitude=119.16"
                "&current=temperature_2m,relative_humidity_2m,weather_code"
                "&timezone=Asia%2FShanghai";
            http->SetTimeout(8000);
            auto opened = http->Open("GET", url);
            if (opened) {
                auto status = http->GetStatusCode();
                if (status && *status == 200) {
                    std::string body = http->ReadAll();
                    http->Close();
                    cJSON* root = cJSON_Parse(body.c_str());
                    if (root != nullptr) {
                        cJSON* current = cJSON_GetObjectItem(root, "current");
                        if (current != nullptr) {
                            cJSON* temp = cJSON_GetObjectItem(current, "temperature_2m");
                            cJSON* hum = cJSON_GetObjectItem(current, "relative_humidity_2m");
                            cJSON* code = cJSON_GetObjectItem(current, "weather_code");
                            if (temp != nullptr && cJSON_IsNumber(temp)) {
                                auto& w = GetDeskWeather();
                                w.temperature.store(static_cast<int16_t>(temp->valuedouble * 10));
                                if (hum != nullptr && cJSON_IsNumber(hum)) {
                                    w.humidity.store(static_cast<uint8_t>(hum->valuedouble));
                                }
                                if (code != nullptr && cJSON_IsNumber(code)) {
                                    w.code.store(static_cast<uint8_t>(code->valuedouble));
                                }
                                w.updated_ms.store(esp_timer_get_time() / 1000);
                                w.valid.store(true);
                                ok = true;
                                ESP_LOGI(TAG, "Weather updated: %.1fC %d%% code=%d",
                                         temp->valuedouble,
                                         hum != nullptr ? (int)hum->valuedouble : -1,
                                         code != nullptr ? (int)code->valuedouble : -1);
                            }
                        }
                        cJSON_Delete(root);
                    }
                } else {
                    http->Close();
                }
            }
            if (!ok) {
                vTaskDelay(pdMS_TO_TICKS(5000));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(kIntervalMs));
    }
}

void StartWeatherFetch() {
    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreate(WeatherFetchTask, "weather_fetch", 4096, nullptr, 1, nullptr);
}

// ---------- 天气回写 MCP 工具 ----------
void RegisterDeskMcpTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.desk.set_weather",
        "更新桌面显示的天气信息。当用户询问天气后、或播报天气时调用，把结果写到屏幕桌显。"
        "temperature_x10 是摄氏度的10倍(如76表示7.6℃)，humidity 是湿度百分比(0-100)，"
        "code 是 WMO 天气代码(0晴,1-2多云,3阴,45/48雾,51-67雨,71-77雪,80-82阵雨,95雷雨)。",
        PropertyList({
            Property("temperature_x10", kPropertyTypeInteger, 0, -500, 600),
            Property("humidity", kPropertyTypeInteger, 0, 0, 100),
            Property("code", kPropertyTypeInteger, 0, 0, 99),
        }),
        [](const PropertyList& p) -> ReturnValue {
            auto& w = GetDeskWeather();
            int16_t t10 = static_cast<int16_t>(p["temperature_x10"].value<int>());
            w.temperature.store(t10);
            w.humidity.store(static_cast<uint8_t>(p["humidity"].value<int>()));
            w.code.store(static_cast<uint8_t>(p["code"].value<int>()));
            w.updated_ms.store(esp_timer_get_time() / 1000);
            w.valid.store(true);
            MarkDisplayActivity();
            char buf[96];
            snprintf(buf, sizeof(buf), "桌显天气已更新：%d.%d℃，%d%%湿度，%s", t10 / 10,
                     (t10 < 0 ? -t10 : t10) % 10, p["humidity"].value<int>(),
                     kWmoText(w.code.load()));
            return std::string(buf);
        });
}

// ---------- 桌显 UI ----------
DeskDisplay::DeskDisplay(lv_obj_t* parent, int width, int height, const lv_font_t* font)
    : width_(width), height_(height), visible_(true), font_(font) {
    face_ = lv_obj_create(parent);
    lv_obj_remove_style_all(face_);
    lv_obj_set_size(face_, width_, height_);
    lv_obj_set_style_bg_color(face_, lv_color_hex(0x1A1535), 0);
    lv_obj_set_style_bg_opa(face_, LV_OPA_COVER, 0);
    lv_obj_clear_flag(face_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(face_, LV_ALIGN_CENTER, 0, 0);

    // 大号时钟：七段数码管风格 HH:MM:SS，绿色。
    // 用矩形拼段而非字体：字号不受 assets 主题字体限制，也不会有字体指针野指针风险。
    // 横屏 160x128：6 位数字，每位宽 16px、高 26px，段厚 3px；冒号 2 个方块。
    // 布局从上到下：日期 → 时分秒 → 天气 → 闹钟状态。
    time_label_ = lv_obj_create(face_);
    lv_obj_remove_style_all(time_label_);
    lv_obj_set_size(time_label_, 128, 26);
    lv_obj_clear_flag(time_label_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(time_label_, LV_ALIGN_CENTER, 0, 0);  // 时分秒放在屏幕正中间

    const lv_color_t seg_color = lv_color_hex(0x5CFF9D);  // 荧光绿
    const int digit_w = 16, digit_h = 26, seg_t = 3;
    // 数字起点 x：6 位数字 + 2 个冒号，均匀排布占约 126px
    // 布局: [d][d] : [d][d] : [d][d]，数字间距 2px、冒号占位 10px
    int digit_x[6];
    int x = 0;
    for (int d = 0; d < 6; ++d) {
        digit_x[d] = x;
        x += digit_w;
        if (d == 1 || d == 3) {  // 后面是冒号
            x += 11;
        } else {
            x += 2;
        }
    }
    for (int d = 0; d < 6; ++d) {
        const int bx = digit_x[d];
        // 段的相对坐标：a上 b右上 c右下 d下 e左下 f左上 g中
        const int sx[7] = {seg_t, digit_w - seg_t, digit_w - seg_t, seg_t,
                           0,     0,               seg_t};
        const int sy[7] = {0,     seg_t,           digit_h / 2 + seg_t / 2, digit_h - seg_t,
                           digit_h / 2 + seg_t / 2, seg_t, digit_h / 2 - seg_t / 2};
        const int sw[7] = {digit_w - 2 * seg_t, seg_t, seg_t, digit_w - 2 * seg_t,
                           seg_t, seg_t, digit_w - 2 * seg_t};
        const int sh[7] = {seg_t, digit_h / 2 - seg_t, digit_h / 2 - seg_t, seg_t,
                           digit_h / 2 - seg_t, digit_h / 2 - seg_t, seg_t};
        for (int s = 0; s < 7; ++s) {
            lv_obj_t* seg = lv_obj_create(time_label_);
            lv_obj_remove_style_all(seg);
            lv_obj_set_size(seg, sw[s], sh[s]);
            lv_obj_set_pos(seg, bx + sx[s], sy[s]);
            lv_obj_set_style_bg_color(seg, seg_color, 0);
            lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(seg, 1, 0);
            seg_[d][s] = seg;
        }
    }
    // 冒号：HH:MM:SS 中两个冒号，各 2 个方块
    for (int c = 0; c < 2; ++c) {
        int cx = digit_x[c * 2 + 1] + digit_w + 3;
        colon_[c] = lv_obj_create(time_label_);
        lv_obj_remove_style_all(colon_[c]);
        lv_obj_set_size(colon_[c], 3, 3);
        lv_obj_set_pos(colon_[c], cx, digit_h / 2 - 5);
        lv_obj_set_style_bg_color(colon_[c], seg_color, 0);
        lv_obj_set_style_bg_opa(colon_[c], LV_OPA_COVER, 0);
        lv_obj_t* dot2 = lv_obj_create(time_label_);
        lv_obj_remove_style_all(dot2);
        lv_obj_set_size(dot2, 3, 3);
        lv_obj_set_pos(dot2, cx, digit_h / 2 + 2);
        lv_obj_set_style_bg_color(dot2, seg_color, 0);
        lv_obj_set_style_bg_opa(dot2, LV_OPA_COVER, 0);
    }

    // 日期 + 星期：放到时钟上方（浅灰蓝，不再是白色标题）
    // y=10 -> y=22：整体文字再往下；日期行高约 16px，底部到 y≈38，
    // 时钟居中占 y=51~77，中间仍留 13px 空隙，不会重叠。
    date_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(date_label_, lv_color_hex(0xC8D4E8), 0);
    lv_label_set_text(date_label_, "----");
    lv_obj_align(date_label_, LV_ALIGN_TOP_MID, 0, 22);

    // 天气：温度 + 天气 + 湿度（时钟下方，再往下一些）
    weather_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(weather_label_, lv_color_hex(0xFF7BAC), 0);
    lv_label_set_text(weather_label_, "天气获取中...");
    lv_obj_align(weather_label_, LV_ALIGN_TOP_MID, 0, 84);  // 紧贴时钟下方

    // 闹钟状态（底部）：自绘 ⏰ 时钟图标 + 文本（纯矩形+圆，不依赖字体/图片资源）
    alarm_icon_ = lv_obj_create(face_);
    lv_obj_remove_style_all(alarm_icon_);
    lv_obj_set_size(alarm_icon_, 12, 12);
    lv_obj_set_style_radius(alarm_icon_, 6, 0);                       // 表盘圆
    lv_obj_set_style_bg_opa(alarm_icon_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(alarm_icon_, lv_color_hex(0xFFC94A), 0);  // 金黄
    lv_obj_set_style_border_width(alarm_icon_, 2, 0);
    // 图标的对齐放到 alarm_label_ 创建之后，用相对文字的垂直居中对齐，
    // 圆点中心与文字中心齐平后再上移 2px（见 alarm_label_ 创建处的 lv_obj_align_to）。
    {  // 时针（向上）+ 分针（向右），拼出 ⏰ 的指针
        lv_obj_t* hour_hand = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(hour_hand);
        lv_obj_set_size(hour_hand, 2, 4);
        lv_obj_set_pos(hour_hand, 5, 2);
        lv_obj_set_style_bg_color(hour_hand, lv_color_hex(0xFFC94A), 0);
        lv_obj_set_style_bg_opa(hour_hand, LV_OPA_COVER, 0);
        lv_obj_t* min_hand = lv_obj_create(alarm_icon_);
        lv_obj_remove_style_all(min_hand);
        lv_obj_set_size(min_hand, 4, 2);
        lv_obj_set_pos(min_hand, 5, 5);
        lv_obj_set_style_bg_color(min_hand, lv_color_hex(0xFFC94A), 0);
        lv_obj_set_style_bg_opa(min_hand, LV_OPA_COVER, 0);
    }

    alarm_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(alarm_label_, lv_color_hex(0xB0A8E0), 0);
    lv_label_set_text(alarm_label_, "");
    // 闹钟文字缩小：LVGL 9 transform_scale_x/y 以 256=100%，192≈75%。
    // 中文文本字体最小只有 14px、无更小符号可换，故用对象缩放。
    // 这是静态小 label（每秒最多改一次文字），缩放渲染区域远小于局部刷新 buffer
    // (width×20)，与 big_eyes 每帧重绘大面积导致的花屏场景不同，可安全使用。
    lv_obj_set_style_transform_scale_x(alarm_label_, 192, 0);
    lv_obj_set_style_transform_scale_y(alarm_label_, 192, 0);
    // x: 26 → 32，与 ⏰ 图标(中心 x=12+6=18)再拉开约 6px，避免图标贴字太紧。
    // y 保持 +4：与图标中心、时间 label 同一水平线。
    lv_obj_align(alarm_label_, LV_ALIGN_BOTTOM_LEFT, 32, 4);
    // ⏰ 图标：相对文字垂直居中(OUT_LEFT_MID)后再上移 2px。
    // 之前用硬编码 BOTTOM_LEFT y=7 想上移，但 LVGL 中 y 增大是往下，反而更低；
    // 改用相对文字的 MID 对齐，中心天然齐平，再减 2px 实现"再往上一点"。
    // x=-6：图标右缘与文字左缘留 6px 间距。
    lv_obj_align_to(alarm_icon_, alarm_label_, LV_ALIGN_OUT_LEFT_MID, -6, -2);

    // 最近闹钟时间 HH:MM：与描述文字统一为 75% 缩放，避免"最近"与"07:15"大小不一致。
    // transform_scale_x/y 以 256=100%，192≈75%，与 alarm_label_ 完全一致。
    // 同为静态小 label（每秒最多改一次文字），缩放渲染区域远小于局部刷新
    // buffer(width×20)，可安全使用。
    alarm_time_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(alarm_time_label_, lv_color_hex(0xFFC94A), 0);  // 金黄醒目
    lv_label_set_text(alarm_time_label_, "");
    lv_obj_set_style_transform_scale_x(alarm_time_label_, 192, 0);
    lv_obj_set_style_transform_scale_y(alarm_time_label_, 192, 0);
    // 时间紧跟描述文字：相对 alarm_label_ 右对齐，x=-5px。
    // 两个 label 同为 75% 缩放、各自以中心收缩约 12.5%，会额外留约 12px 视觉间隙，
    // 所以 x 用负值把布局框略微重叠抵消掉，最终"最近"与时间的视觉间距约一个字。
    // OUT_RIGHT_MID 的 y=0 使两者垂直中心一致、同一水平线。
    lv_obj_align_to(alarm_time_label_, alarm_label_, LV_ALIGN_OUT_RIGHT_MID, -5, 0);

    timer_ = lv_timer_create(TimerCb, 1000, this);
    Update();
    ESP_LOGI(TAG, "DeskDisplay ready %dx%d", width_, height_);
}

DeskDisplay::~DeskDisplay() {
    if (timer_ != nullptr) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }
}

void DeskDisplay::SetVisible(bool visible) {
    if (face_ == nullptr) return;
    visible_ = visible;
    if (visible) {
        lv_obj_remove_flag(face_, LV_OBJ_FLAG_HIDDEN);
        Update();
    } else {
        lv_obj_add_flag(face_, LV_OBJ_FLAG_HIDDEN);
    }
}

void DeskDisplay::TimerCb(lv_timer_t* timer) {
    auto self = static_cast<DeskDisplay*>(lv_timer_get_user_data(timer));
    if (self != nullptr && self->visible_) {
        self->Update();
    }
}

void DeskDisplay::SetDigit(int pos, int digit) {
    if (pos < 0 || pos >= 6) return;
    uint8_t mask = (digit >= 0 && digit <= 9) ? kSevenSegDigits[digit] : 0;
    for (int s = 0; s < 7; ++s) {
        if (mask & (1 << s)) {
            lv_obj_remove_flag(seg_[pos][s], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(seg_[pos][s], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void DeskDisplay::DrawClock(int hour, int minute, int second) {
    SetDigit(0, hour / 10);
    SetDigit(1, hour % 10);
    SetDigit(2, minute / 10);
    SetDigit(3, minute % 10);
    SetDigit(4, second / 10);
    SetDigit(5, second % 10);
}

void DeskDisplay::Update() {
    // 时间：复用闹钟模块的"当前北京时间"，自己分解出秒。
    uint64_t epoch = AlarmClock::GetInstance().NowEpochSec();

    char date_buf[48];
    if (epoch > 0) {
        // epoch 已是北京时间刻度：ota.cc 对表时把 +8h 加进了系统时间，
        // 历史固件这里又加一次 8h，导致显示快 8 小时（21:50 显示成次日 05:50）。
        time_t t = static_cast<time_t>(epoch);
        struct tm tm_buf;
        gmtime_r(&t, &tm_buf);
        DrawClock(tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
        static const char* wd[7] = {"日", "一", "二", "三", "四", "五", "六"};
        snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d 周%s", tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1, tm_buf.tm_mday, wd[tm_buf.tm_wday]);
    } else {
        DrawClock(-1, -1, -1);  // 全灭
        snprintf(date_buf, sizeof(date_buf), "时间同步中");
    }
    lv_label_set_text(date_label_, date_buf);

    // 天气
    auto& w = GetDeskWeather();
    char weather_buf[64];
    if (w.valid.load()) {
        int16_t t10 = w.temperature.load();
        snprintf(weather_buf, sizeof(weather_buf), "潍坊 %d.%d℃ %s 湿%d%%", t10 / 10,
                 (t10 < 0 ? -t10 : t10) % 10, kWmoText(w.code.load()), w.humidity.load());
    } else {
        snprintf(weather_buf, sizeof(weather_buf), "潍坊 天气获取中...");
    }
    lv_label_set_text(weather_label_, weather_buf);

    // 闹钟状态：只统计/显示"未过期"的闹钟，过期的一次性闹钟不再计数。
    // 描述文字（小字）与时间（大字）拆成两个 label，时间靠右且字号更大更醒目。
    char alarm_buf[32];
    char time_buf[16];
    int next_h = -1, next_m = -1;
    int active = AlarmClock::GetInstance().GetActiveAlarmSummary(next_h, next_m);
    if (active > 0 && next_h >= 0) {
        snprintf(alarm_buf, sizeof(alarm_buf), "%d 个 · 最近", active);
        snprintf(time_buf, sizeof(time_buf), "%02d:%02d", next_h, next_m);
        lv_obj_remove_flag(alarm_icon_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(alarm_time_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        snprintf(alarm_buf, sizeof(alarm_buf), "未设闹钟");
        time_buf[0] = '\0';
        lv_obj_add_flag(alarm_icon_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(alarm_time_label_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(alarm_label_, alarm_buf);
    lv_label_set_text(alarm_time_label_, time_buf);

    // lv_obj_align_to 是"静态快照式"对齐：只在调用那一刻按 alarm_label_ 当时的
    // 宽度定位，之后参照物文字变化不会自动跟随。alarm_label_ 创建时是空文字
    // (宽度≈0)，若只在那里对齐一次，时间 label 会停在 x≈35，等文字变成
    // "N 个 · 最近"(宽约 40px)后就被压在字上造成重合。
    // 因此每次设置完文字后按当前实际宽度重新对齐：图标贴文字左缘、时间贴右缘。
    lv_obj_align_to(alarm_icon_, alarm_label_, LV_ALIGN_OUT_LEFT_MID, -6, -2);
    lv_obj_align_to(alarm_time_label_, alarm_label_, LV_ALIGN_OUT_RIGHT_MID, -5, 0);
}
