#include "alarm_clock.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <time.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "application.h"
#include "board.h"
#include "audio/audio_codec.h"
#include "settings.h"
#include "mcp_server.h"

#define TAG "AlarmClock"

namespace {

// 注意：ota.cc 对表时已把东八区偏移(+8h)加进系统时间（settimeofday），
// 因此 epoch 刻度本身就是北京时间；历史固件在此又加了一次 kCstOffsetSec，
// 导致时间快 8 小时、闹钟永远匹配不上。现已统一为「epoch = 北京时间刻度」。

// 从 NVS 读到的最后时间戳对应的开机时间基准（用于未校时时推算）
// Settings key 设计：
//   alarm_n      闹钟数量
//   alarm{i}_en  0/1
//   alarm{i}_h   小时
//   alarm{i}_m   分钟
//   alarm{i}_r   repeat_mask
//   alarm{i}_l   label
//   last_sync    最后同步的 Unix 时间戳(秒，已含时区)
//   sync_uptime  同步时的开机微秒(用于推算)

struct TmBeijing {
    int year;
    int mon;   // 1-12
    int day;   // 1-31
    int hour;  // 0-23
    int min;   // 0-59
    int sec;   // 0-59
    int wday;  // 0=周日, 1=周一 ... 6=周六
};

// 用 civil_from_days 算法把 Unix 秒转成北京时间，不依赖 localtime_r（时区未配置也准）
TmBeijing CivilFromEpoch(uint64_t epoch_sec) {
    // epoch 已是北京时间刻度（ota 对表时加过 +8h），不能再加偏移。
    int64_t t = (int64_t)epoch_sec;
    int64_t days = t / 86400;
    int64_t sod = t % 86400;
    if (sod < 0) { sod += 86400; days -= 1; }

    // Howard Hinnant's civil_from_days: days since 1970-01-01 -> Y/M/D
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;                    // [0, 146096]
    int64_t yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;  // [0, 399]
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365*yoe + yoe/4 - yoe/100);   // [0, 365]
    int64_t mp = (5*doy + 2) / 153;                     // [0, 11]
    int64_t d = doy - (153*mp+2)/5 + 1;                 // [1, 31]
    int64_t m = mp + (mp < 10 ? 3 : -9);                // [1, 12]
    y += (m <= 2);

    TmBeijing r;
    r.year = (int)y;
    r.mon = (int)m;
    r.day = (int)d;
    r.hour = (int)(sod / 3600);
    r.min = (int)((sod % 3600) / 60);
    r.sec = (int)(sod % 60);
    // 1970-01-01 是周四 => wday=4
    int64_t wd = (days % 7 + 4) % 7;
    if (wd < 0) wd += 7;
    r.wday = (int)wd;
    return r;
}

std::string KeyFor(const char* prefix, int index, const char* suffix) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s%d_%s", prefix, index, suffix);
    return std::string(buf);
}

} // namespace

AlarmClock::AlarmClock() = default;
AlarmClock::~AlarmClock() = default;

void AlarmClock::Initialize() {
    Load();
    for (int i = 0; i < kMaxAlarms; ++i) {
        last_fired_minute_[i] = kNeverFired;
    }

    // 如果系统时间已经被 OTA 设置过，把它当作一次同步记录
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    if (tv.tv_sec > 1600000000) {
        uint64_t now = (uint64_t)tv.tv_sec;
        if (last_sync_epoch_ == 0 || now > last_sync_epoch_) {
            last_sync_epoch_ = now;
            last_sync_uptime_us_ = esp_timer_get_time();
        }
        time_valid_ = true;
    } else if (last_sync_epoch_ > 0) {
        // 未校时但有 NVS 保存的时间，继续用
        time_valid_ = true;
    }

    ESP_LOGI(TAG, "闹钟初始化: %d 个, 时间有效=%d, 最后同步=%llu",
             (int)alarms_.size(), time_valid_ ? 1 : 0,
             (unsigned long long)last_sync_epoch_);
}

void AlarmClock::Load() {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    Settings s("alarm_clock", false);
    int count = s.GetInt("n", 0);
    if (count < 0) count = 0;
    if (count > kMaxAlarms) count = kMaxAlarms;

    for (int i = 0; i < count; ++i) {
        AlarmEntry a;
        a.enabled = s.GetBool(KeyFor("alarm", i, "en").c_str(), false);
        a.hour = s.GetInt(KeyFor("alarm", i, "h").c_str(), 7);
        a.minute = s.GetInt(KeyFor("alarm", i, "m").c_str(), 0);
        a.repeat_mask = s.GetInt(KeyFor("alarm", i, "r").c_str(), 0);
        a.label = s.GetString(KeyFor("alarm", i, "l").c_str(), "");

        if (a.hour < 0 || a.hour > 23) a.hour = 7;
        if (a.minute < 0 || a.minute > 59) a.minute = 0;
        if (a.repeat_mask < 0 || a.repeat_mask > 127) a.repeat_mask = 0;
        alarms_.push_back(a);
    }

    int64_t sync = (int64_t)s.GetInt("last_sync", 0);
    // Settings 的 int32 放不下 Unix 时间戳(约 17 亿, 接近 2^31)，
    // 我们存的是"距 2020-01-01 的秒数"以规避溢出
    if (sync > 0) {
        last_sync_epoch_ = (uint64_t)(sync + 1577836800LL); // 2020-01-01 UTC
    }
    last_sync_uptime_us_ = (int64_t)s.GetInt("sync_uptime", 0);
}

void AlarmClock::Save() {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    Settings s("alarm_clock", true);
    s.SetInt("n", (int32_t)alarms_.size());
    for (int i = 0; i < (int)alarms_.size(); ++i) {
        const auto& a = alarms_[i];
        s.SetBool(KeyFor("alarm", i, "en").c_str(), a.enabled);
        s.SetInt(KeyFor("alarm", i, "h").c_str(), a.hour);
        s.SetInt(KeyFor("alarm", i, "m").c_str(), a.minute);
        s.SetInt(KeyFor("alarm", i, "r").c_str(), a.repeat_mask);
        s.SetString(KeyFor("alarm", i, "l").c_str(), a.label);
    }
    // 存相对 2020-01-01 的秒数，避免 int32 溢出
    int64_t rel = last_sync_epoch_ > 1577836800ULL
                    ? (int64_t)(last_sync_epoch_ - 1577836800ULL) : 0;
    s.SetInt("last_sync", (int32_t)rel);
    if (last_sync_uptime_us_ > INT32_MAX) last_sync_uptime_us_ = INT32_MAX;
    s.SetInt("sync_uptime", (int32_t)last_sync_uptime_us_);
}

void AlarmClock::OnServerTimeSynced(uint64_t timestamp_sec) {
    if (timestamp_sec < 1600000000ULL) return; // 明显无效，忽略
    last_sync_epoch_ = timestamp_sec;
    last_sync_uptime_us_ = esp_timer_get_time();
    time_valid_ = true;
    Save();
    ESP_LOGI(TAG, "服务器时间已记录: %llu", (unsigned long long)timestamp_sec);
}

uint64_t AlarmClock::NowEpochSec() {
    // 优先用系统时间（OTA 已 settimeofday）
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    if (tv.tv_sec > 1600000000) {
        return (uint64_t)tv.tv_sec;
    }
    // 兜底：最后同步时间 + 距同步时的开机时长
    if (time_valid_ && last_sync_epoch_ > 0) {
        int64_t elapsed = (esp_timer_get_time() - last_sync_uptime_us_) / 1000000;
        if (elapsed < 0) elapsed = 0;
        return last_sync_epoch_ + (uint64_t)elapsed;
    }
    return 0;
}

bool AlarmClock::HasValidTime() const { return time_valid_; }

void AlarmClock::BreakdownBeijing(uint64_t epoch, int& hour, int& minute, int& weekday) {
    TmBeijing t = CivilFromEpoch(epoch);
    hour = t.hour;
    minute = t.min;
    weekday = t.wday;
}

void AlarmClock::OnTick() {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    uint64_t now = NowEpochSec();
    if (now == 0) return;

    TmBeijing t = CivilFromEpoch(now);

    // 用绝对分钟数去重：整分钟内任意秒都检查，避免主循环恰好在 sec<=3 时忙别的
    // 而错过整分钟；同一闹钟靠 last_fired_minute_ 保证只响一次，多闹钟互不干扰。
    int64_t cur_min = (int64_t)(now / 60);

    for (int i = 0; i < (int)alarms_.size() && i < kMaxAlarms; ++i) {
        auto& a = alarms_[i];
        if (!a.enabled) continue;
        if (a.hour != t.hour || a.minute != t.min) continue;
        if (last_fired_minute_[i] == cur_min) continue;

        // repeat_mask: 0=单次，否则按星期检查
        if (a.repeat_mask != 0) {
            int bit = 1 << t.wday;
            if ((a.repeat_mask & bit) == 0) continue;
        }

        last_fired_minute_[i] = cur_min;
        Trigger(a, i);

        // 单次闹钟响过后自动关闭
        if (a.repeat_mask == 0) {
            a.enabled = false;
            Save();
        }
    }
}

void AlarmClock::Trigger(const AlarmEntry& alarm, int index) {
    const char* label = alarm.label.empty() ? "闹钟" : alarm.label.c_str();
    ESP_LOGI(TAG, "闹钟触发 #%d：%02d:%02d「%s」，开始响铃", index,
             alarm.hour, alarm.minute, label);
    // 到点后本地持续响铃，直到用户语音指令停止（不再走 AI 一次性播报）。
    StartRinging();
}

void AlarmClock::FlushPendingAnnouncement() {
    // 保留接口兼容主循环调用；响铃方案下不再需要排队播报。
    if (pending_prompt_.empty()) return;
    pending_prompt_.clear();
}

// ---------------- 持续响铃（本地合成门铃"叮咚"，无需新增音频资源）----------------
// 之前用 880Hz/660Hz 每 0.35s 不停交替，听感就是救护车警笛。
// 现在改成门铃节奏：叮(C6) -> 咚(G5) -> 静音，循环。
// 每个音用基频+泛音叠加、指数衰减包络（模拟敲击后的余音），开头 8ms 淡入防爆音。
// 在本机 codec 输出采样率下生成，音量跟随系统输出音量（Write 内部处理）。
void AlarmClock::RingTask(void* arg) {
    auto* self = static_cast<AlarmClock*>(arg);
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        ESP_LOGE(TAG, "响铃失败：无音频输出设备");
        self->ringing_.store(false);
        self->ring_task_ = nullptr;
        vTaskDelete(nullptr);
        return;
    }

    const int rate = codec->output_sample_rate() > 0 ? codec->output_sample_rate() : 24000;
    const int frames_per_chunk = rate / 50;  // 20ms 一块
    const double pi2 = 2.0 * 3.141592653589793;

    // 一个门铃周期：叮 0.30s + 咚 0.45s + 静音 1.20s ≈ 1.95s
    // 频率选 C6(1046.5Hz)/G5(784Hz)，是常见电子门铃的和谐音程，不像警笛。
    struct Tone { double freq; int duration_ms; bool strike; };
    static const Tone sequence[] = {
        {1046.5, 300, true},   // 叮：高音，敲击衰减
        {784.0,  450, true},   // 咚：低音，敲击衰减
        {0.0,   1200, false},  // 静音停顿，拉开节奏感
    };
    constexpr int kSeqLen = (int)(sizeof(sequence) / sizeof(sequence[0]));

    // 确保功放输出打开（MAX98357 SD 已接 3V3），并拉起电源保活定时器。
    Application::GetInstance().GetAudioService().KeepOutputAlive();

    std::vector<int16_t> pcm(frames_per_chunk);
    int seq_index = 0;       // 当前处于周期的哪个音
    int tone_pos = 0;        // 当前音已经过的帧数
    double phase = 0.0;      // 正弦相位
    const int16_t peak = 8500;          // 约 -9.7dB，避免过响
    const int fade_in = rate * 8 / 1000;  // 8ms 淡入

    ESP_LOGI(TAG, "响铃开始：门铃叮咚(C6/G5)，采样率 %d", rate);
    while (self->ringing_.load()) {
        const Tone& tone = sequence[seq_index];
        const int tone_frames = rate * tone.duration_ms / 1000;
        for (int i = 0; i < frames_per_chunk; ++i) {
            int16_t sample = 0;
            if (tone.strike) {
                // 指数衰减包络：敲击瞬间最响，随后自然衰减成余音
                double decay = exp(-6.0 * (double)tone_pos / (double)tone_frames);
                // 8ms 淡入防爆音
                if (tone_pos < fade_in) {
                    decay *= (double)tone_pos / fade_in;
                }
                // 基频 + 二次泛音(0.25) + 三次泛音(0.1)，更接近金属门铃音色
                double s = sin(phase)
                         + 0.25 * sin(phase * 2.0)
                         + 0.10 * sin(phase * 3.0);
                sample = (int16_t)(s * peak * decay / 1.35);  // 归一化防削波
                phase += pi2 * tone.freq / rate;
                if (phase > pi2) phase -= pi2;
            }
            // 静音段 sample 保持 0
            pcm[i] = sample;

            if (++tone_pos >= tone_frames) {
                tone_pos = 0;
                phase = 0.0;
                seq_index = (seq_index + 1) % kSeqLen;
            }
        }
        // 响铃期间输出任务不会自动播放，直接写 codec；写调用自带互斥保护
        codec->OutputData(pcm);
        // 刷新电源保活计时，避免 15s 空闲自动关闭功放切断铃声
        Application::GetInstance().GetAudioService().KeepOutputAlive();
    }
    ESP_LOGI(TAG, "响铃停止");
    self->ring_task_ = nullptr;
    vTaskDelete(nullptr);
}

void AlarmClock::StartRinging() {
    if (ringing_.load()) return;
    ringing_.store(true);
    xTaskCreate(RingTask, "alarm_ring", 4096, this, 4, &ring_task_);
}

void AlarmClock::StopRinging() {
    if (!ringing_.exchange(false)) return;
    // 让任务在下一个 20ms 块自行退出并清理句柄
}

int AlarmClock::SetAlarm(int index, int hour, int minute, int repeat_mask,
                         const std::string& label) {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) return -1;
    if (repeat_mask < 0 || repeat_mask > 127) return -1;
    if (index < 0) index = (int)alarms_.size();
    while (index >= kMaxAlarms) index--;

    AlarmEntry a;
    a.enabled = true;
    a.hour = hour;
    a.minute = minute;
    a.repeat_mask = repeat_mask;
    a.label = label;

    if (index < (int)alarms_.size()) {
        alarms_[index] = a;
    } else {
        while ((int)alarms_.size() <= index) alarms_.push_back(AlarmEntry());
        alarms_[index] = a;
    }
    Save();
    ESP_LOGI(TAG, "设置闹钟 #%d: %02d:%02d repeat=%d label=%s",
             index, hour, minute, repeat_mask, label.c_str());
    return index;
}

bool AlarmClock::CancelAlarm(int index) {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    if (index < 0 || index >= (int)alarms_.size()) return false;
    alarms_[index].enabled = false;
    Save();
    return true;
}

void AlarmClock::CancelAll() {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    for (auto& a : alarms_) a.enabled = false;
    Save();
}

std::vector<AlarmEntry> AlarmClock::GetAlarms() const {
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);
    return alarms_;
}

int AlarmClock::GetActiveAlarmSummary(int& next_hour, int& next_minute) const {
    next_hour = -1;
    next_minute = -1;

    // 桌显(LVGL 线程)与闹钟设置(MCP 线程)并发访问 alarms_，全程加锁。
    std::lock_guard<std::recursive_mutex> lock(alarms_mutex_);

    // 先统计已启用闹钟，并找出时刻最早的一个作为兜底显示。
    int enabled_count = 0;
    int earliest_h = -1, earliest_m = -1;
    for (const auto& a : alarms_) {
        if (!a.enabled) continue;
        ++enabled_count;
        int target = a.hour * 60 + a.minute;
        if (earliest_h < 0 || target < earliest_h * 60 + earliest_m) {
            earliest_h = a.hour;
            earliest_m = a.minute;
        }
    }
    if (enabled_count == 0) return 0;

    uint64_t now = const_cast<AlarmClock*>(this)->NowEpochSec();
    if (now == 0) {
        // 时间尚未同步，无法判断哪些闹钟"今天已过期"。
        // 不能再返回 0 —— 否则刚设好的闹钟在桌显上显示"未设闹钟"，
        // 要等重启后 Initialize() 从 NVS 恢复 last_sync 才正常。
        // 改为照常显示：取时刻最早的一个，数量用已启用总数。
        next_hour = earliest_h;
        next_minute = earliest_m;
        return enabled_count;
    }
    TmBeijing t = CivilFromEpoch(now);
    int now_min = t.hour * 60 + t.min;
    // 诊断日志：桌显每秒调用，这里只在 Level>=Debug 时才实际输出，
    // 排障时把日志级别调到 Debug 即可看到"读回几个闹钟 / 现在几点 / 每个闹钟的判定"，
    // 不必再靠现象反推。返回前统一打一次汇总。
    ESP_LOGD(TAG, "闹钟摘要: now=%llu 现在=%02d:%02d N=%d",
             (unsigned long long)now, t.hour, t.min, enabled_count);

    int active = 0;
    int best_delta = -1;
    for (const auto& a : alarms_) {
        if (!a.enabled) continue;
        int target_min = a.hour * 60 + a.minute;
        int delta = -1;  // 距下一次触发的分钟数

        if (a.repeat_mask == 0) {
            // 单次闹钟：时间点已过不代表过期——最常见场景就是"晚上设明早闹钟"。
            // 若今天时间点已过（含当前分钟），顺延到明天（+1440 分钟）作为"下一个该时刻"，
            // 保证设置后立刻显示、明早到点仍会触发。
            // 真正的"响过一次后消失"由 OnTick 触发后置 enabled=false 保证，
            // 不能用时间点比较来判断过期，否则晚上设的闹钟会被误判而显示"未设闹钟"。
            int cand = target_min - now_min;
            if (cand <= 0) cand += 1440;
            delta = cand;
        } else {
            // 重复闹钟：从今天起找下一个匹配的星期，今天若时间点已过则顺延
            for (int d = 0; d < 7; ++d) {
                int wday = (t.wday + d) % 7;
                if ((a.repeat_mask & (1 << wday)) == 0) continue;
                int cand = d * 1440 + target_min - now_min;
                if (cand > 0) {
                    delta = cand;
                    break;
                }
            }
        }

        ESP_LOGD(TAG, "  闹钟#%d %02d:%02d repeat=%d 下次=%d分钟",
                 (int)(&a - &alarms_[0]), a.hour, a.minute, a.repeat_mask, delta);
        if (delta < 0) continue;  // 已过期，跳过
        ++active;
        if (best_delta < 0 || delta < best_delta) {
            best_delta = delta;
            next_hour = a.hour;
            next_minute = a.minute;
        }
    }

    // 所有 enabled 的闹钟都计入 active；时间点已过的会顺延到明天，
    // 真正的"响过一次后消失"由 OnTick 触发后置 enabled=false 保证。
    ESP_LOGD(TAG, "闹钟摘要结果: active=%d next=%02d:%02d", active, next_hour, next_minute);
    return active;
}

void InitializeAlarmClock() {
    AlarmClock::GetInstance().Initialize();
}

// 把 repeat_mask 转成易读字符串，供 AI 回读确认
static std::string RepeatText(int mask) {
    if (mask == 0) return "仅一次";
    static const char* names[7] = {"日", "一", "二", "三", "四", "五", "六"};
    std::string s = "每周";
    for (int i = 0; i < 7; ++i) {
        if (mask & (1 << i)) s += names[i];
    }
    return s;
}

void RegisterAlarmMcpTools() {
    auto& mcp = McpServer::GetInstance();

    // 设置闹钟：用户说"设个闹钟7点半"/"每天早上7点叫我起床"
    mcp.AddTool("self.alarm.set",
        "设置闹钟。用户说设闹钟、定闹钟、几点叫我、早上几点提醒时调用。"
        "hour 是小时(0-23)，minute 是分钟(0-59)，repeat 是重复：0=仅一次，"
        "1=周日,2=周一,4=周二,8=周三,16=周四,32=周五,64=周六，"
        "每天=127，工作日=62。label 是备注。index 不传则自动新建。",
        PropertyList({
            Property("hour", kPropertyTypeInteger, 7, 0, 23),
            Property("minute", kPropertyTypeInteger, 0, 0, 59),
            Property("repeat", kPropertyTypeInteger, 0, 0, 127),
            Property("label", kPropertyTypeString, std::string("闹钟")),
            Property("index", kPropertyTypeInteger, -1, -1, 7),
        }),
        [](const PropertyList& p) -> ReturnValue {
            int idx = AlarmClock::GetInstance().SetAlarm(
                p["index"].value<int>(),
                p["hour"].value<int>(),
                p["minute"].value<int>(),
                p["repeat"].value<int>(),
                p["label"].value<std::string>());
            if (idx < 0) return std::string("闹钟时间无效");
            char buf[128];
            snprintf(buf, sizeof(buf), "已设置闹钟 #%d：%02d:%02d，%s",
                     idx, p["hour"].value<int>(), p["minute"].value<int>(),
                     RepeatText(p["repeat"].value<int>()).c_str());
            return std::string(buf);
        });

    // 取消闹钟
    mcp.AddTool("self.alarm.cancel",
        "取消闹钟。用户说取消闹钟、关掉闹钟、不要闹铃时调用。index 为闹钟编号(从0开始)，"
        "不传则取消全部。",
        PropertyList({
            Property("index", kPropertyTypeInteger, -1, -1, 7),
        }),
        [](const PropertyList& p) -> ReturnValue {
            int idx = p["index"].value<int>();
            if (idx < 0) {
                AlarmClock::GetInstance().CancelAll();
                return std::string("已取消全部闹钟");
            }
            bool ok = AlarmClock::GetInstance().CancelAlarm(idx);
            char buf[64];
            snprintf(buf, sizeof(buf), ok ? "已取消闹钟 #%d" : "没有找到闹钟 #%d", idx);
            return std::string(buf);
        });

    // 停止正在响的闹钟铃声
    mcp.AddTool("self.alarm.stop",
        "停止正在响的闹钟铃声。用户说停止闹钟、关掉闹钟、别响了、安静时调用。"
        "只停铃声，不删除已设置的闹钟。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            bool was = AlarmClock::GetInstance().IsRinging();
            AlarmClock::GetInstance().StopRinging();
            return std::string(was ? "闹钟铃声已停止" : "当前没有正在响的闹钟");
        });

    // 列出所有闹钟
    mcp.AddTool("self.alarm.list",
        "查看所有闹钟。用户问我有哪些闹钟、定了几个闹钟、查看闹钟时调用。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            auto alarms = AlarmClock::GetInstance().GetAlarms();
            std::string out = "闹钟列表：";
            int count = 0;
            for (int i = 0; i < (int)alarms.size(); ++i) {
                if (!alarms[i].enabled) continue;
                char buf[96];
                snprintf(buf, sizeof(buf), " #%d %02d:%02d %s(%s)",
                         i, alarms[i].hour, alarms[i].minute,
                         alarms[i].label.c_str(), RepeatText(alarms[i].repeat_mask).c_str());
                out += buf;
                count++;
            }
            if (count == 0) out = "当前没有设置闹钟";
            return out;
        });

    // 查询当前时间
    mcp.AddTool("self.alarm.now",
        "查询当前时间。用户问几点了、现在几点、报时的时候调用。",
        PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            uint64_t now = AlarmClock::GetInstance().NowEpochSec();
            if (now == 0) return std::string("时间尚未同步，请稍后再试");
            int hour, minute, weekday;
            AlarmClock::BreakdownBeijing(now, hour, minute, weekday);
            static const char* wd[7] = {"日", "一", "二", "三", "四", "五", "六"};
            char buf[96];
            snprintf(buf, sizeof(buf), "现在北京时间 %d 点 %02d 分，星期%s",
                     hour, minute, wd[weekday]);
            return std::string(buf);
        });

    ESP_LOGI(TAG, "闹钟 MCP 工具注册完成（set/cancel/stop/list/now）");
}
