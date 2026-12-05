#ifndef SERVO_DOG_H
#define SERVO_DOG_H

#include <driver/ledc.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

// ============================================================
// 四舵机四肢控制 —— 与语音 MCP / 屏幕表情联动
//
// 舵机方向约定（角度以 90° 为中立）：
//   CH0 右前：小角度(<90)=向后踢  大角度(>90)=向前踢
//   CH1 左前：小角度(<90)=向前踢  大角度(>90)=向后踢
//   CH2 左后：小角度(<90)=向前踢  大角度(>90)=向后踢
//   CH3 右后：小角度(<90)=向后踢  大角度(>90)=向前踢
//
// 引脚说明：15/16 已被 MAX98357 音频(BCLK/LRCK)占用，板载灯是 GPIO48(LEDC CH0)，
// 故舵机用 CH4~7 + 空闲的 17/18/8/9。如要改引脚，直接改下面四个宏即可。
// ============================================================

#define SERVO0_PIN GPIO_NUM_17  // CH0 右前
#define SERVO1_PIN GPIO_NUM_18  // CH1 左前
#define SERVO2_PIN GPIO_NUM_8   // CH2 左后
#define SERVO3_PIN GPIO_NUM_9   // CH3 右后

#define SERVO_NEUTRAL 90
#define SERVO_MIN_ANGLE 0
#define SERVO_MAX_ANGLE 180

// 动作类型
enum DogAction {
    ACTION_STAND = 1,       // 立正 / 站立
    ACTION_LIE_DOWN,        // 趴下
    ACTION_SIT,             // 坐下
    ACTION_WALK_FORWARD,    // 前进
    ACTION_WALK_BACKWARD,   // 后退
    ACTION_TURN_LEFT,       // 左转
    ACTION_TURN_RIGHT,      // 右转
    ACTION_STRETCH,         // 伸展 / 伸懒腰
    ACTION_WAG,             // 摇摆 / 打招呼
    ACTION_SLEEP,           // 睡觉
    ACTION_TROT,            // 对角小跑（两组对角 180° 反相）
    ACTION_BUNNY_HOP,       // 兔子跳（前腿一组、后腿一组交替）
    ACTION_HOME             // 所有舵机回 90°
};

struct DogActionParams {
    int action;
    int steps;    // 步数 / 循环次数
    int speed;    // 每步延时 ms，越小越快
    int amplitude;// 摆幅角度
};

class ServoDog {
public:
    ServoDog();
    ~ServoDog();

    void Init();
    void QueueAction(int action, int steps = 2, int speed = 300, int amplitude = 40);
    bool IsBusy() const { return is_busy_; }

private:
    ledc_channel_t channels_[4];
    int current_angle_[4];
    bool is_busy_;
    TaskHandle_t task_handle_;
    QueueHandle_t action_queue_;

    static void ActionTask(void* arg);
    void AttachServos();
    void SetServo(int index, int angle);
    void MoveTo(const int target[4], int duration_ms);
    void ExecuteAction(const DogActionParams& params);
    void SetEmotionSafe(const char* emotion);
};

// 全局初始化入口（在板构造函数中调用）
void InitializeServoDog();

#endif  // SERVO_DOG_H
