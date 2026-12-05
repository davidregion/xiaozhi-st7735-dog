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

    // 大号时钟：HH:MM:SS，秒级跳动。
    // 字体不显式缓存：继承 screen 的当前主题字体。assets 刷新主题会重建字体对象，
    // 若 label 绑定旧 font_ 指针，刷新时会变成野指针并在 lv_font_get_glyph_width 崩溃。
    time_label_ = lv_label_create(face_);
    // 黑色字体 + 浅色圆角衬底：桌显底色是深蓝紫，纯黑字会看不见，
    // 故给时间单独铺一层浅色底，保证黑字清晰可读。
    lv_obj_set_style_text_color(time_label_, lv_color_black(), 0);
    lv_obj_set_style_bg_color(time_label_, lv_color_hex(0xF2F4F8), 0);
    lv_obj_set_style_bg_opa(time_label_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(time_label_, 8, 0);
    lv_obj_set_style_pad_left(time_label_, 8, 0);
    lv_obj_set_style_pad_right(time_label_, 8, 0);
    lv_obj_set_style_pad_top(time_label_, 2, 0);
    lv_obj_set_style_pad_bottom(time_label_, 2, 0);
    lv_label_set_text(time_label_, "--:--:--");
    lv_obj_align(time_label_, LV_ALIGN_TOP_MID, 0, height_ / 10);

    // 日期 + 星期
    date_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(date_label_, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(date_label_, "----");
    lv_obj_align(date_label_, LV_ALIGN_TOP_MID, 0, height_ / 3);

    // 天气：温度 + 天气 + 湿度
    weather_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(weather_label_, lv_color_hex(0xFF7BAC), 0);
    lv_label_set_text(weather_label_, "天气获取中...");
    lv_obj_align(weather_label_, LV_ALIGN_TOP_MID, 0, height_ / 2);

    // 闹钟状态（底部）
    alarm_label_ = lv_label_create(face_);
    lv_obj_set_style_text_color(alarm_label_, lv_color_hex(0xB0A8E0), 0);
    lv_label_set_text(alarm_label_, "");
    lv_obj_align(alarm_label_, LV_ALIGN_BOTTOM_MID, 0, -height_ / 12);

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

void DeskDisplay::Update() {
    // 时间：复用闹钟模块的"当前北京时间"，自己分解出秒。
    uint64_t epoch = AlarmClock::GetInstance().NowEpochSec();

    char time_buf[32];
    char date_buf[48];
    if (epoch > 0) {
        // epoch 已是北京时间刻度：ota.cc 对表时把 +8h 加进了系统时间，
        // 历史固件这里又加一次 8h，导致显示快 8 小时（21:50 显示成次日 05:50）。
        time_t t = static_cast<time_t>(epoch);
        struct tm tm_buf;
        gmtime_r(&t, &tm_buf);
        snprintf(time_buf, sizeof(time_buf), "%02d:%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min,
                 tm_buf.tm_sec);
        static const char* wd[7] = {"日", "一", "二", "三", "四", "五", "六"};
        snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d 周%s", tm_buf.tm_year + 1900,
                 tm_buf.tm_mon + 1, tm_buf.tm_mday, wd[tm_buf.tm_wday]);
    } else {
        snprintf(time_buf, sizeof(time_buf), "--:--:--");
        snprintf(date_buf, sizeof(date_buf), "时间同步中");
    }
    lv_label_set_text(time_label_, time_buf);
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

    // 闹钟状态：显示已启用闹钟数与最近一个时间点。
    char alarm_buf[64];
    auto alarms = AlarmClock::GetInstance().GetAlarms();
    int enabled = 0;
    int next_h = -1, next_m = -1;
    for (const auto& a : alarms) {
        if (!a.enabled) continue;
        enabled++;
        if (next_h < 0 || a.hour < next_h || (a.hour == next_h && a.minute < next_m)) {
            next_h = a.hour;
            next_m = a.minute;
        }
    }
    if (enabled > 0) {
        snprintf(alarm_buf, sizeof(alarm_buf), "闹钟 %d 个 · 最近 %02d:%02d", enabled, next_h,
                 next_m);
    } else {
        snprintf(alarm_buf, sizeof(alarm_buf), "未设闹钟");
    }
    lv_label_set_text(alarm_label_, alarm_buf);
}
