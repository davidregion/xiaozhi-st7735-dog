#include "alarm_clock.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <time.h>
#include <cstdio>
#include <cstdint>

#include "application.h"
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
    char prompt[256];
    const char* label = alarm.label.empty() ? "闹钟" : alarm.label.c_str();
    snprintf(prompt, sizeof(prompt),
             "现在是北京时间 %d 点 %02d 分，你的「%s」时间到了。请用简短、自然、带一点提醒语气的中文播报一次，不要提问。",
             alarm.hour, alarm.minute, label);

    ESP_LOGI(TAG, "闹钟触发 #%d: %s", index, prompt);

    // 统一排队：主循环每秒都会调用 OnTick，紧跟其后的 FlushPendingAnnouncement
    // 在确认 Idle 时同步补播。这样无论到点瞬间设备忙闲都不会丢，也避开
    // WakeWordInvoke 在 Speaking/Listening 时只 abort 不播报的问题。
    auto state = Application::GetInstance().GetDeviceState();
    ESP_LOGI(TAG, "闹钟播报排队(到点时 state=%d)，等 Idle 补播", (int)state);
    pending_prompt_ = std::string(prompt);
}

void AlarmClock::FlushPendingAnnouncement() {
    if (pending_prompt_.empty()) return;
    std::string prompt = std::move(pending_prompt_);
    pending_prompt_.clear();
    ESP_LOGI(TAG, "补播排队的闹钟: %s", prompt.c_str());
    Application::GetInstance().WakeWordInvoke(prompt);
}

int AlarmClock::SetAlarm(int index, int hour, int minute, int repeat_mask,
                         const std::string& label) {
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
    if (index < 0 || index >= (int)alarms_.size()) return false;
    alarms_[index].enabled = false;
    Save();
    return true;
}

void AlarmClock::CancelAll() {
    for (auto& a : alarms_) a.enabled = false;
    Save();
}

std::vector<AlarmEntry> AlarmClock::GetAlarms() const { return alarms_; }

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

    ESP_LOGI(TAG, "闹钟 MCP 工具注册完成（set/cancel/list/now）");
}
