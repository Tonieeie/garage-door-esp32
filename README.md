# 车库门控制器

用 ESP32-S3（ESPHome）给一扇老式翻板门加上遥控和手机控制：先松开两把 12V 电磁锁，再触发开门机的墙壁按钮。

> **还没有在真实硬件上测试过。** 目前只在电脑上模拟和编译过。车库门有夹伤危险，照着做之前先看 [接线和测试说明](esphome/README.md)。

| 文件 | 内容 |
|---|---|
| [esphome/API.md](esphome/API.md) | **dashboard 对接说明**，含货到之前用的模拟器 |
| [esphome/README.md](esphome/README.md) | 接线、按键、到货后的测试步骤 |
| [esphome/garage-door.yaml](esphome/garage-door.yaml) | ESPHome 配置 |
| [esphome/garage_door_logic.h](esphome/garage_door_logic.h) | 控制逻辑 |
| [esphome/test/simulate.cpp](esphome/test/simulate.cpp) | 逻辑测试 |
| [esphome/tools/mock_esp32.py](esphome/tools/mock_esp32.py) | 假的 ESP32 |

跑逻辑测试（macOS / Linux）：

```
c++ -std=c++17 -o /tmp/sim esphome/test/simulate.cpp && /tmp/sim
```
