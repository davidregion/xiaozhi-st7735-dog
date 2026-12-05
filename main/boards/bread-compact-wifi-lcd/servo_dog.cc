#include "servo_dog.h"

#include <algorithm>
#include <cmath>

#include "board.h"
#include "display/display.h"   // SetEmotion 需要 Display 完整定义（board.h 只有前向声明）
#include "mcp_server.h"

#define TAG "ServoDog"

static ServoDog* g_servo_dog = nullptr;

// 50Hz PWM：20ms 周期，0.5ms=0°，1.5ms=90°，2.5ms=180°
// 13 位分辨率：8192 / 20ms = 409.6 counts/ms
static const int SERVO_TIMER = LEDC_TIMER_2;          // 与官方机器狗 TIMER_1 错开
static const int SERVO_BASE = (LEDC_TIMER_13_BIT);
static const int PULSE_MIN_US = 500;
static const int PULSE_MAX_US = 2500;
static const int PWM_FREQ_HZ = 50;
static const int PWM_PERIOD_US = 1000000 / PWM_FREQ_HZ;  // 20000us

// 动作节奏基准：用户口中的"一拍" = 100ms。"慢N拍"即在原时长上增加 N*BEAT_MS。
// 想整体加快/放慢动作，只改这个数即可。
static const int BEAT_MS = 100;

// 左后腿(CH2/index 2)舵机安装零点补偿：比其它三条腿偏 5°，站立/坐下时两后腿高度不一致。
// 左后腿小角度=向前，往前弯 5° 即角度 -5。所有动作统一在 SetServo 输出层补偿，
// 使站立时左后腿=85°（前倾 5°）、坐下时左后腿同步多收 5°，与其它腿对齐。
static const int LEFT_REAR_TRIM = -5;

static uint32_t AngleToDuty(int angle) {
    angle = std::max(SERVO_MIN_ANGLE, std::min(SERVO_MAX_ANGLE, angle));
    uint32_t pulse_us = PULSE_MIN_US +
                        (uint32_t)(angle * (PULSE_MAX_US - PULSE_MIN_US) / 180.0f);
    return (uint32_t)((uint64_t)pulse_us * ((1 << SERVO_BASE) - 1) / PWM_PERIOD_US);
}

ServoDog::ServoDog()
    : is_busy_(false), task_handle_(nullptr), action_queue_(nullptr) {
    // 用 CH4~7，彻底避开板载 LED 占用的 CH0
    channels_[0] = LEDC_CHANNEL_4;
    channels_[1] = LEDC_CHANNEL_5;
    channels_[2] = LEDC_CHANNEL_6;
    channels_[3] = LEDC_CHANNEL_7;
    for (int i = 0; i < 4; ++i) {
        current_angle_[i] = SERVO_NEUTRAL;
    }
}

ServoDog::~ServoDog() {
    if (task_handle_ != nullptr) {
        vTaskDelete(task_handle_);
    }
    if (action_queue_ != nullptr) {
        vQueueDelete(action_queue_);
    }
}

void ServoDog::AttachServos() {
    ledc_timer_config_t timer_cfg = {};
    timer_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
    timer_cfg.duty_resolution = (ledc_timer_bit_t)SERVO_BASE;
    timer_cfg.timer_num = (ledc_timer_t)SERVO_TIMER;
    timer_cfg.freq_hz = PWM_FREQ_HZ;
    timer_cfg.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    const gpio_num_t pins[4] = {SERVO0_PIN, SERVO1_PIN, SERVO2_PIN, SERVO3_PIN};
    for (int i = 0; i < 4; ++i) {
        ledc_channel_config_t ch_cfg = {};
        ch_cfg.gpio_num = pins[i];
        ch_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
        ch_cfg.channel = channels_[i];
        ch_cfg.intr_type = LEDC_INTR_DISABLE;
        ch_cfg.timer_sel = (ledc_timer_t)SERVO_TIMER;
        ch_cfg.duty = 0;
        ch_cfg.hpoint = 0;
        ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));
        SetServo(i, SERVO_NEUTRAL);
    }
    ESP_LOGI(TAG, "舵机已挂载 GPIO%d/%d/%d/%d", SERVO0_PIN, SERVO1_PIN,
             SERVO2_PIN, SERVO3_PIN);
}

void ServoDog::SetServo(int index, int angle) {
    angle = std::max(SERVO_MIN_ANGLE, std::min(SERVO_MAX_ANGLE, angle));
    current_angle_[index] = angle;  // 逻辑角度，供 MoveTo 插值使用
    int output = angle;
    if (index == 2) output += LEFT_REAR_TRIM;  // 左后腿零点补偿，所有动作自动生效
    ledc_set_duty(LEDC_LOW_SPEED_MODE, channels_[index], AngleToDuty(output));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, channels_[index]);
}

void ServoDog::MoveTo(const int target[4], int duration_ms) {
    const int steps = std::max(1, duration_ms / 20);
    int start[4];
    for (int i = 0; i < 4; ++i) start[i] = current_angle_[i];
    for (int s = 1; s <= steps; ++s) {
        float t = (float)s / steps;
        for (int i = 0; i < 4; ++i) {
            int angle = (int)(start[i] + (target[i] - start[i]) * t);
            SetServo(i, angle);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void ServoDog::SetEmotionSafe(const char* emotion) {
    auto display = Board::GetInstance().GetDisplay();
    if (display != nullptr) {
        display->SetEmotion(emotion);
    }
}

void ServoDog::ExecuteAction(const DogActionParams& params) {
    const int a = std::max(0, std::min(60, params.amplitude));
    // 前进"慢2拍"：每相位时长 +2*BEAT_MS；其余动作节奏不变
    const int spd = std::max(80, std::min(1000, params.speed)) +
                    (params.action == ACTION_WALK_FORWARD ? 2 * BEAT_MS : 0);
    int target[4];

    switch (params.action) {
        case ACTION_STAND:  // 立正：前腿各往前矫正 5°（右前+5/左前-5），后腿中立
            SetEmotionSafe("neutral");
            target[0] = SERVO_NEUTRAL + 5;  // 右前向前
            target[1] = SERVO_NEUTRAL - 5;  // 左前向前
            target[2] = SERVO_NEUTRAL;      // 左后中立
            target[3] = SERVO_NEUTRAL;      // 右后中立
            MoveTo(target, 400 + BEAT_MS);  // 从坐姿站起来慢一拍
            break;

        case ACTION_LIE_DOWN:  // 趴下：四腿沿原方向各再弯 30°（摆幅 a+30）
            SetEmotionSafe("sleepy");
            {
                const int lie_a = a + 30;
                target[0] = SERVO_NEUTRAL + lie_a;  // 右前向前
                target[1] = SERVO_NEUTRAL - lie_a;  // 左前向前
                target[2] = SERVO_NEUTRAL + lie_a;  // 左后向后
                target[3] = SERVO_NEUTRAL - lie_a;  // 右后向后
                MoveTo(target, 600);
            }
            break;

        case ACTION_SIT:  // 坐下：前腿撑地，两条后腿向前收（蹲姿）
            SetEmotionSafe("neutral");
            target[0] = SERVO_NEUTRAL;
            target[1] = SERVO_NEUTRAL;
            target[2] = SERVO_NEUTRAL - a;  // 左后向前
            target[3] = SERVO_NEUTRAL + a;  // 右后向前
            MoveTo(target, 500 + BEAT_MS);  // 坐下慢一拍
            break;

        case ACTION_WALK_FORWARD:  // 前进：对角步态（右前+左后 与 左前+右后 交替）
            SetEmotionSafe("happy");
            for (int s = 0; s < params.steps; ++s) {
                // 相位 A：右前、左后向前；左前、右后向后
                target[0] = SERVO_NEUTRAL + a;  // 右前向前
                target[1] = SERVO_NEUTRAL + a;  // 左前向后
                target[2] = SERVO_NEUTRAL - a;  // 左后向前
                target[3] = SERVO_NEUTRAL - a;  // 右后向后
                MoveTo(target, spd);
                // 相位 B：右前、左后向后；左前、右后向前
                target[0] = SERVO_NEUTRAL - a;  // 右前向后
                target[1] = SERVO_NEUTRAL - a;  // 左前向前
                target[2] = SERVO_NEUTRAL + a;  // 左后向后
                target[3] = SERVO_NEUTRAL + a;  // 右后向前
                MoveTo(target, spd);
            }
            for (int i = 0; i < 4; ++i) target[i] = SERVO_NEUTRAL;
            MoveTo(target, 300);
            break;

        case ACTION_WALK_BACKWARD:  // 后退：对角步态反相
            SetEmotionSafe("neutral");
            for (int s = 0; s < params.steps; ++s) {
                // 相位 A：右前、左后向后；左前、右后向前
                target[0] = SERVO_NEUTRAL - a;  // 右前向后
                target[1] = SERVO_NEUTRAL - a;  // 左前向前
                target[2] = SERVO_NEUTRAL + a;  // 左后向后
                target[3] = SERVO_NEUTRAL + a;  // 右后向前
                MoveTo(target, spd);
                // 相位 B：右前、左后向前；左前、右后向后
                target[0] = SERVO_NEUTRAL + a;  // 右前向前
                target[1] = SERVO_NEUTRAL + a;  // 左前向后
                target[2] = SERVO_NEUTRAL - a;  // 左后向前
                target[3] = SERVO_NEUTRAL - a;  // 右后向后
                MoveTo(target, spd);
            }
            for (int i = 0; i < 4; ++i) target[i] = SERVO_NEUTRAL;
            MoveTo(target, 300);
            break;

        case ACTION_TURN_LEFT:  // 左转：差速——右侧(外侧)满幅前迈，左侧(内侧)半幅后蹬
            SetEmotionSafe("neutral");
            for (int s = 0; s < params.steps; ++s) {
                // 相位 A：右侧向前、左侧向后
                target[0] = SERVO_NEUTRAL + a;        // 右前向前（外侧满幅）
                target[1] = SERVO_NEUTRAL + a / 2;    // 左前向后（内侧半幅）
                target[2] = SERVO_NEUTRAL + a / 2;    // 左后向后（内侧半幅）
                target[3] = SERVO_NEUTRAL + a;        // 右后向前（外侧满幅）
                MoveTo(target, spd);
                // 相位 B：右侧向后、左侧向前
                target[0] = SERVO_NEUTRAL - a;
                target[1] = SERVO_NEUTRAL - a / 2;
                target[2] = SERVO_NEUTRAL - a / 2;
                target[3] = SERVO_NEUTRAL - a;
                MoveTo(target, spd);
            }
            for (int i = 0; i < 4; ++i) target[i] = SERVO_NEUTRAL;
            MoveTo(target, 300);
            break;

        case ACTION_TURN_RIGHT:  // 右转：差速——左侧(外侧)满幅前迈，右侧(内侧)半幅后蹬
            SetEmotionSafe("neutral");
            for (int s = 0; s < params.steps; ++s) {
                // 相位 A：左侧向前、右侧向后
                target[0] = SERVO_NEUTRAL - a / 2;    // 右前向后（内侧半幅）
                target[1] = SERVO_NEUTRAL - a;        // 左前向前（外侧满幅）
                target[2] = SERVO_NEUTRAL - a;        // 左后向前（外侧满幅）
                target[3] = SERVO_NEUTRAL - a / 2;    // 右后向后（内侧半幅）
                MoveTo(target, spd);
                // 相位 B：左侧向后、右侧向前
                target[0] = SERVO_NEUTRAL + a / 2;
                target[1] = SERVO_NEUTRAL + a;
                target[2] = SERVO_NEUTRAL + a;
                target[3] = SERVO_NEUTRAL + a / 2;
                MoveTo(target, spd);
            }
            for (int i = 0; i < 4; ++i) target[i] = SERVO_NEUTRAL;
            MoveTo(target, 300);
            break;

        case ACTION_STRETCH:  // 伸懒腰：前腿向前伸、后腿向后蹬（身体拉长）
            SetEmotionSafe("sleepy");
            target[0] = SERVO_NEUTRAL + a;  // 右前向前
            target[1] = SERVO_NEUTRAL - a;  // 左前向前
            target[2] = SERVO_NEUTRAL + a;  // 左后向后
            target[3] = SERVO_NEUTRAL - a;  // 右后向后
            MoveTo(target, 700);
            vTaskDelay(pdMS_TO_TICKS(300));
            for (int i = 0; i < 4; ++i) target[i] = SERVO_NEUTRAL;
            MoveTo(target, 500);
            break;

        case ACTION_WAG:  // 打招呼：先站稳，再抬起右前爪摆手，最后收回站立
            SetEmotionSafe("happy");
            {
                // 先进入站立姿态：前腿各前倾 5°，后腿中立
                int stand[4] = {SERVO_NEUTRAL + 5, SERVO_NEUTRAL - 5,
                                SERVO_NEUTRAL, SERVO_NEUTRAL};
                MoveTo(stand, 400 + BEAT_MS);
                for (int s = 0; s < params.steps; ++s) {
                    // 抬起右前爪（向前上方）
                    target[0] = SERVO_NEUTRAL + a + 20;  // 右前抬起
                    target[1] = SERVO_NEUTRAL - 5;       // 左前保持站立
                    target[2] = SERVO_NEUTRAL;
                    target[3] = SERVO_NEUTRAL;
                    MoveTo(target, spd);
                    // 招手：右前爪回收一点，形成挥手
                    target[0] = SERVO_NEUTRAL + a - 10;
                    MoveTo(target, spd);
                }
                MoveTo(stand, 400 + BEAT_MS);  // 收回站立姿态
            }
            break;

        case ACTION_SLEEP:  // 睡觉：后腿再弯 30°、前腿再弯 15°（蜷缩更紧）
            SetEmotionSafe("sleepy");
            {
                const int front_a = a + 15;  // 前腿沿原方向再弯 15°
                const int rear_a = a + 30;   // 后腿沿原方向再弯 30°
                target[0] = SERVO_NEUTRAL - front_a;  // 右前向后
                target[1] = SERVO_NEUTRAL + front_a;  // 左前向后
                target[2] = SERVO_NEUTRAL - rear_a;   // 左后向前
                target[3] = SERVO_NEUTRAL + rear_a;   // 右后向前
                MoveTo(target, 800);
            }
            break;

        case ACTION_HOME:
        default:
            SetEmotionSafe("neutral");
            for (int i = 0; i < 4; ++i) target[i] = SERVO_NEUTRAL;
            MoveTo(target, 400);
            break;
    }
}

void ServoDog::ActionTask(void* arg) {
    ServoDog* self = static_cast<ServoDog*>(arg);
    self->AttachServos();
    DogActionParams params;
    while (true) {
        if (xQueueReceive(self->action_queue_, &params, pdMS_TO_TICKS(1000)) == pdTRUE) {
            self->is_busy_ = true;
            ESP_LOGI(TAG, "执行动作 type=%d steps=%d speed=%d amp=%d",
                     params.action, params.steps, params.speed, params.amplitude);
            self->ExecuteAction(params);
            self->is_busy_ = false;
        }
    }
}

void ServoDog::Init() {
    action_queue_ = xQueueCreate(8, sizeof(DogActionParams));
    xTaskCreate(ActionTask, "servo_dog", 4096, this, 5, &task_handle_);
    ESP_LOGI(TAG, "四舵机控制器初始化完成");
}

void ServoDog::QueueAction(int action, int steps, int speed, int amplitude) {
    if (action_queue_ == nullptr) return;
    DogActionParams params = {action, steps, speed, amplitude};
    xQueueSend(action_queue_, &params, 0);  // 队列满则丢弃，不阻塞语音
}

// ---------------- MCP 工具注册 ----------------
void InitializeServoDog() {
    if (g_servo_dog != nullptr) return;
    g_servo_dog = new ServoDog();
    g_servo_dog->Init();

    auto& mcp = McpServer::GetInstance();

    mcp.AddTool("self.dog.stand",
                "让机器狗立正/站立。用户说立正、站好、站起来、站立时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_STAND);
                    return true;
                });

    mcp.AddTool("self.dog.lie_down",
                "让机器狗趴下。用户说趴下、趴着、躺下时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_LIE_DOWN);
                    return true;
                });

    mcp.AddTool("self.dog.sit",
                "让机器狗坐下。用户说坐下、坐好时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_SIT);
                    return true;
                });

    mcp.AddTool("self.dog.walk_forward",
                "让机器狗前进/向前走。用户说前进、向前走、走路时调用。",
                PropertyList({Property("steps", kPropertyTypeInteger, 3, 1, 20)}),
                [](const PropertyList& p) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_WALK_FORWARD, p["steps"].value<int>(), 250, 40);
                    return true;
                });

    mcp.AddTool("self.dog.walk_backward",
                "让机器狗后退/向后走。用户说后退、往后走时调用。",
                PropertyList({Property("steps", kPropertyTypeInteger, 3, 1, 20)}),
                [](const PropertyList& p) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_WALK_BACKWARD, p["steps"].value<int>(), 250, 40);
                    return true;
                });

    mcp.AddTool("self.dog.turn_left",
                "让机器狗左转。用户说左转、向左转时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_TURN_LEFT, 3, 250, 40);
                    return true;
                });

    mcp.AddTool("self.dog.turn_right",
                "让机器狗右转。用户说右转、向右转时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_TURN_RIGHT, 3, 250, 40);
                    return true;
                });

    mcp.AddTool("self.dog.stretch",
                "让机器狗伸懒腰/伸展。用户说伸懒腰、舒展一下时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_STRETCH);
                    return true;
                });

    mcp.AddTool("self.dog.wag",
                "让机器狗摇尾巴/打招呼/挥手。用户说打招呼、摇摆、挥手、你好呀时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_WAG, 3, 250, 40);
                    return true;
                });

    mcp.AddTool("self.dog.sleep",
                "让机器狗睡觉。用户说睡觉、休息、晚安时调用。",
                PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    g_servo_dog->QueueAction(ACTION_SLEEP);
                    return true;
                });

    ESP_LOGI(TAG, "机器狗 MCP 工具注册完成（10 个动作）");
}
