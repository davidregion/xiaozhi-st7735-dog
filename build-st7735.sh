#!/bin/bash
# 小智 ESP32-S3 + ST7735S 1.8寸(128x160) 固件一键编译脚本
# 使用前请先安装 ESP-IDF 6.0.1 或以上（推荐 release/v6.1 分支）并执行 export.sh
set -e

echo "=== 检查 ESP-IDF 环境 ==="
if [ -z "$IDF_PATH" ]; then
  echo "错误：未检测到 ESP-IDF 环境。"
  echo "请先 source ~/esp/esp-idf/export.sh（或你的 ESP-IDF 安装路径）"
  exit 1
fi
echo "IDF_PATH: $IDF_PATH"
idf.py --version

echo ""
echo "=== 确认板子配置为 ST7735 128x160 ==="
grep -q "CONFIG_LCD_ST7735_128X160=y" main/boards/bread-compact-wifi-lcd/config.json \
  && echo "OK: 屏幕配置已设为 ST7735 128x160" \
  || { echo "错误：config.json 未启用 ST7735 128x160"; exit 1; }

echo ""
echo "=== 开始编译 ==="
echo "板型: bread-compact-wifi-lcd"
echo "屏幕: ST7735S 128x160"
echo "唤醒词: 你好小智 (nihaoxiaozhi)"
echo "语言: 简体中文"
echo ""

# build.py 会读取 config.json 里的 sdkconfig_append（ST7735 配置）
# --wake-word nihaoxiaozhi 编译中文唤醒词模型
# --language zh-CN 使用简体中文语音与界面
python3 scripts/build.py bread-compact-wifi-lcd \
  --name bread-compact-wifi-lcd \
  --wake-word nihaoxiaozhi \
  --language zh-CN \
  --zip

echo ""
echo "=== 编译完成 ==="
echo "固件输出目录: releases/v2.6.0_bread-compact-wifi-lcd/"
echo "压缩包: releases/v2.6.0_bread-compact-wifi-lcd.zip"
echo "烧录地址: 0x0（整包合并镜像）"
