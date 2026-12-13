#ifndef ALARM_CLOCK_H
#define ALARM_CLOCK_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>

// 单个闹钟配置
struct AlarmEntry {
    bool enabled = false;
    int hour = 7;        // 0-23
    int minute = 0;      // 0-59
    int repeat_mask = 0; // bit0=周日, bit1=周一 ... bit6=周六; 0=单次
    std::string label;   // 备注，如"起床"
};

// 到点播报的文本由 AI 生成，这里只负责拼好提示语
class AlarmClock {
public:
    static constexpr int kMaxAlarms = 8;

    static AlarmClock& GetInstance() {
        static AlarmClock instance;
        return instance;
    }

    AlarmClock(const AlarmClock&) = delete;
    AlarmClock& operator=(const AlarmClock&) = delete;

    void Initialize();

    // 每秒由主循环调用，检查是否有闹钟到点（不再限制 Idle，避免忙时错过整分钟）
    void OnTick();

    // 设备回到 Idle 时调用：把忙时排队的播报请求补发出去。
    // 到点时若正在说话/聆听/连接，直接 WakeWordInvoke 会被丢弃，故先排队。
    void FlushPendingAnnouncement();

    // 服务器时间同步成功后调用，保存时间戳到 NVS
    void OnServerTimeSynced(uint64_t timestamp_sec);

    // 获取"当前本地时间"（秒）。优先系统时间，未校时则用 NVS 最后时间+开机时长推算
    uint64_t NowEpochSec();
    bool HasValidTime() const;

    // 设置/取消/查询
    int SetAlarm(int index, int hour, int minute, int repeat_mask, const std::string& label);
    bool CancelAlarm(int index);
    void CancelAll();
    std::vector<AlarmEntry> GetAlarms() const;

    // 统计"有效"的闹钟数量，并取其中最近一次的时间（用于桌显）。
    // 所有 enabled 的闹钟都有效；时间点今天已过的会顺延到明天作为"下一个该时刻"
    // （单次与重复均如此），确保晚上设的明早闹钟也能正常显示。
    // 响过一次后由 OnTick 置 enabled=false，才不再统计。
    // 返回有效数量；next_hour/next_minute 为最近一次（无有效闹钟时置 -1）。
    int GetActiveAlarmSummary(int& next_hour, int& next_minute) const;

    // 北京时间（UTC+8）分解
    static void BreakdownBeijing(uint64_t epoch, int& hour, int& minute, int& weekday);

    // 持续响铃控制：到点后循环播放本地合成的"叮咚"声，直到语音指令停止。
    // 供 application.cc（唤醒词）与 MCP 工具 self.alarm.stop 从外部调用。
    void StartRinging();
    void StopRinging();
    bool IsRinging() const { return ringing_.load(); }

private:
    AlarmClock();
    ~AlarmClock();

    void Load();
    void Save();
    bool IsTimeValid() const;
    void Trigger(const AlarmEntry& alarm, int index);

    // 闹钟由 MCP/语音线程写(SetAlarm/Cancel)、桌显 LVGL 线程与 OnTick 主线程读，
    // 必须加锁保护，避免 vector 扩容/赋值时被并发读到半更新状态。
    mutable std::recursive_mutex alarms_mutex_;
    std::vector<AlarmEntry> alarms_;
    uint64_t last_sync_epoch_ = 0;   // 最后同步的 Unix 时间戳(秒)
    int64_t  last_sync_uptime_us_ = 0; // 同步时的 esp_timer 值
    bool time_valid_ = false;

    // 每个闹钟记录上次触发的绝对分钟数(now/60)，防止同一分钟重复触发。
    // 按闹钟分别记录，避免多个闹钟同一时刻时互相覆盖。
    int64_t last_fired_minute_[kMaxAlarms] = {};
    static constexpr int64_t kNeverFired = -1;

    // 忙时段到点的闹钟播报排队，等回到 Idle 再补播，避免整分钟错过。
    std::string pending_prompt_;

    // 持续响铃：到点后循环播放本地合成的"叮咚"铃声，直到语音指令停止。
    std::atomic<bool> ringing_{false};
    TaskHandle_t ring_task_ = nullptr;
    static void RingTask(void* arg);
};

void InitializeAlarmClock();
void RegisterAlarmMcpTools();

#endif // ALARM_CLOCK_H
