# LuatOS-ESP32-C3-Air101-LCD 开发 Demo 示例

> ESP32-C3 + Air101-LCD（0.96 英寸 160×80 彩色 LCD）开发板。目录名沿用板卡资料；当前固件是 Arduino + PlatformIO 工程，不是 LuatOS 脚本。

本项目是一个开发 demo 示例，用来探索这块 ESP32-C3 + Air101-LCD 开发板的屏幕、按键、WiFi 和网页功能。

当前 `src/main.cpp` 里的示例程序把原来的小游戏改造成**北京市石景山区天气显示器**：开机自动连接 WiFi，从 Open-Meteo 获取天气并显示在彩屏上，同时带一个网页仪表盘和原来的 WiFi 配网流程。天气显示只是当前 demo 的主题，不是整个项目的定位。

![当前天气页截图](docs/weather-page0.png)

## 当前 Demo 的功能

当前示例程序的天气界面共三页：

| 页码 | 内容 |
| --- | --- |
| 1（当前） | 当前温度、天气图标和中文天气、体感温度、湿度、当天最高/最低温、当天降水概率 |
| 2（详情） | 体感温度、湿度、风速、风向、降水量、降水概率、数据更新时刻 |
| 3（未来三天） | 今天、明天、后天：天气图标、中文天气、最高/最低温 |

- 位置固定为 **北京市石景山区**（中心坐标 39.9046, 116.2168，不按公网 IP 定位）。
- 数据来自 [Open-Meteo](https://open-meteo.com/)，使用免费 Forecast API，无需 API Key。
- 成功获取后每 5 分钟刷新；失败后保留上一次数据，并在 30 秒后重试。
- 屏幕顶部显示页码和数据时刻，例如 `1/3 04:15`。这里的时刻来自 Open-Meteo 的当前时间片（约 15 分钟步进），不是 NTP 或本机实时钟。
- 三个页面都在设备屏幕上渲染中文；中文字模是编译进固件的 12px 点阵，不依赖运行时字库或 LittleFS。

## 操作与按键

| 输入 | GPIO | 作用 |
| --- | --- | --- |
| SELECT | 4 | 立即请求一次天气更新 |
| LEFT | 9 | 上一页 |
| RIGHT | 5 | 下一页 |
| UP | 13 | 当前未使用 |
| DOWN | 8 | 当前未使用 |

按键为低电平有效（`INPUT_PULLUP`）。屏幕使用 `rotation(3)` 横屏，按键名称和引脚的定义见 [`src/main.cpp`](src/main.cpp) 顶部注释。注意 GPIO9 也是 BOOT 脚、GPIO8 是 strapping 脚，上电或烧录时不要按着它们。背光由 GPIO0 控制。

没有天气数据或在请求失败时，屏幕会显示状态页（例如「天气获取失败」），下方提示按 SELECT 重试、左右键翻页。

## 联网与 WiFi 配网

上电后的流程：

1. 从 NVS（`Preferences` 命名空间 `wifi`，键 `ssid` / `pass`）读取已保存的 WiFi，并尝试连接，超时 12 秒。
2. 连接成功后进入天气界面并立即获取天气。
3. 没有保存的 WiFi 或连接失败时，进入配网模式：设备开启无密码热点 `Air101-XXXX`（XXXX 取自芯片 MAC），屏幕上显示配网二维码。
4. 用手机或电脑连接该热点，浏览器打开 **http://192.168.4.1/**，从页面扫描/选择 WiFi 并输入密码。
5. 连接成功后凭据会写入 NVS，约 2 秒后自动进入天气界面。配网模式还启用了强制门户（未知路径 302 跳转到 192.168.4.1）。

天气界面下如果掉线，会每 5 秒重连，连续 60 秒失败后自动进入配网模式。也可以在天气仪表盘点「WiFi 配网」按钮，或 `POST /provision`，主动断开当前 WiFi 并进入配网。

> 本次改版后没有实际切换 WiFi 来走一遍配网流程；该流程沿用原小游戏的实现。

## 网页仪表盘与 HTTP 接口

设备联网后，在路由器的客户端列表里找到它的 IP（网页底部和 `/status` 也会显示）。最近一次实测是 `192.168.1.19`，DHCP 可能会改变这个地址。

在浏览器打开 `http://<设备IP>/` 可看到：设备屏幕的实时快照（160×80，在网页里放大显示）、当前天气、未来三天和按钮：当前 / 详情 / 预报 / 刷新 / WiFi 配网。

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| GET | `/` | 天气仪表盘（配网模式下是配网页） |
| GET | `/screen.bmp` | 当前屏幕内容的 160×80 24-bit BMP 快照 |
| GET | `/api/weather` | 当前天气 JSON |
| GET | `/page?n=N` | 将屏幕切到第 N 页，N 为 0、1、2（0=当前，1=详情，2=预报） |
| POST | `/refresh` | 请求立即刷新天气 |
| POST | `/provision` | 进入 WiFi 配网模式（会断开当前 WiFi） |
| GET | `/status` | `state` / `ip` / `msg` / `mode` 状态 JSON |
| GET | `/scan` | 配网模式：扫描附近 WiFi（最多 20 条） |
| POST | `/connect` | 配网模式：提交 `ssid` / `pass` 等待连接 |

示例：

```bash
curl http://192.168.1.19/api/weather
curl -X POST http://192.168.1.19/refresh
curl "http://192.168.1.19/page?n=2"
curl -o screen.bmp http://192.168.1.19/screen.bmp
```

`/api/weather` 的主要字段：`valid`、`location`、`page`（0–2）、`error`、`refreshing`、`time`、`fetched_age_sec`、`current`（`temperature`、`feels_like`、`humidity`、`precipitation`、`weather_code`、`description`、`is_day`、`wind_speed`、`wind_direction`、`wind_dir_name`）和 `daily`（`date`、`weather_code`、`description`、`tmax`、`tmin`、`precip_prob`）。`fetched_age_sec` 是距离上次成功获取的秒数；`valid=false` 时 `error` 给出原因。

## 构建与烧录

项目使用 PlatformIO，环境 `esp32c3`，目标板 `airm2m_core_esp32c3`，ESP32-C3 @ 80MHz，2MB flash。依赖 ArduinoJson 7。首次构建会自动下载 PlatformIO 的平台包和库。

如果从 GitHub 克隆本仓库，`reference/` 下的三个上游参考仓库以 Git submodule 引用，克隆时请加 `--recurse-submodules`（或之后运行 `git submodule update --init --recursive`）。不初始化参考仓库不影响固件构建。

需要 Python 3（macOS 上测试）。从项目根目录运行：

```bash
python3 -m venv .venv
.venv/bin/python -m pip install platformio esptool pillow
.venv/bin/pio run
```

> 如果移动或改名过项目目录，原有的 `.venv/bin/pio` 可能因为 shebang 仍指向旧路径而报 `bad interpreter`。在项目根目录用 `python3 -m venv --clear .venv` 重建虚拟环境，再重新执行上面的 `pip install` 即可。

编译产物是 `.pio/build/esp32c3/firmware.bin`。找到串口后，用项目脚本烧录：

```bash
ls /dev/cu.usbmodem*
.venv/bin/python scripts/flash.py --port /dev/cu.usbmodemXXXX
```

脚本会自动尝试常见串口，也可以用环境变量 `UPLOAD_PORT` 或 `--port` 指定。烧录成功后最后会显示 `Hash of data verified`。烧录使用 `--no-stub`、256 字节写块，整个过程约 2 分钟，这比普通 upload 慢但稳定。

**不要直接用默认 esptool 分块烧录**：这块 C3（芯片 rev v0.3）在加载 stub 或默认分块写 Flash 时会报校验/包格式错误，所以项目保留自定义 [`scripts/flash.py`](scripts/flash.py)。

## 中文字库（修改界面文案后需要重生成）

`src/main.cpp` 中的中文和 ASCII 字符由 `scripts/gen_font.py` 扫描并栅格化到 [`src/cn_font.h`](src/cn_font.h)。字模是 1-bit 13 行结构，宽度按字符实际 advance 生成。

脚本固定使用 macOS 的 Hiragino Sans GB W6 12px（`/System/Library/Fonts/Hiragino Sans GB.ttc`）。修改或增加屏幕上的中文文案后，在项目根目录运行：

```bash
python3 scripts/gen_font.py
.venv/bin/pio run
```

脚本只从 `src/main.cpp` 收集字符，因此新文案必须在 `src/main.cpp` 中出现；如果不重生成，新增的字在屏幕上会缺失。当前字库有 455 个字符。若在非 macOS 上开发，需要改脚本顶部 `FONT_PATH` / `FONT_INDEX` 指向等价的 12px 中文字体，并确认字号/度量一致。

## 改动位置与实现备注

- 天气请求 URL、请求字段和两个刷新间隔在 [`src/main.cpp`](src/main.cpp) 顶部（`WEATHER_URL`、`WEATHER_FETCH_INTERVAL_MS`、`WEATHER_RETRY_INTERVAL_MS`）。更换城市要同时改经纬度、标题「北京市石景山区」以及 `/api/weather` 的 `location`，并重生成字库。
- WMO 天气代码的中文描述/短描述和图标绘制在 `weatherDesc()`、`weatherDescShort()`、`drawWeatherIcon()` 中；风向文字在 `windDirName()` 中。
- 屏幕显示通过 `pushCanvas()` 将 160×80 sprite 重新映射到 `tft.pushImage()`。映射是为该 ST7735S 面板的 180° 翻转和 1px/行列斜切做的补偿，**不要改回直接推图**。屏幕逻辑坐标的有效区域是 x=1..159、y=0..77。
- `/screen.bmp` 从 TFT_eSPI 的 sprite 内存读取，并按面板的 16-bit 字节序交换后转成 RGB565 → 24-bit BMP；如果修改了显示缓冲格式，这个接口也要同步。
- 串口调试：`Serial.begin(115200)` 有输出调用，但本次实测从 `/dev/cu.usbmodem*` 打开串口读不到字节（可能是 USB 桥接与 USB CDC 路径不同）；调试以 `/api/weather` 和 `/screen.bmp` 为准。

## 目录结构

| 路径 | 说明 |
| --- | --- |
| [`src/main.cpp`](src/main.cpp) | 当前 demo 的固件主体：天气抓取/解析、三页界面、网页仪表盘、配网 |
| [`src/cn_font.h`](src/cn_font.h) | 由脚本生成的中文字模表（不要手改） |
| [`scripts/gen_font.py`](scripts/gen_font.py) | 扫描 `main.cpp` 字符并生成 `cn_font.h` |
| [`scripts/flash.py`](scripts/flash.py) | ESP32-C3 专用稳定烧录脚本 |
| [`platformio.ini`](platformio.ini) | PlatformIO 环境、2MB flash 分区和依赖 |
| `lib/TFT_eSPI/`、`lib/QRCode/` | 随项目携带的显示库与二维码库 |
| `reference/` | 三个上游参考仓库（Git submodule）：[Air101-LCD-ESP32-C3](https://github.com/smolbun/Air101-LCD-ESP32-C3)、[luatos-esp32c3](https://github.com/Mi-Bee-Studio/luatos-esp32c3)、[ESP32C3-air101-lcd-microPython-game](https://github.com/jiujue/ESP32C3-air101-lcd-microPython-game) |
| [`docs/weather-page0.png`](docs/weather-page0.png) | 上面展示的当前天气页设备画面（640×320，2 倍放大） |

## 验证记录（2026-12-27）

- 固件编译通过并成功烧录（esptool `Hash of data verified`）。
- 上电从已保存 WiFi 自动联网并获取 Open-Meteo 数据，设备屏幕三页截图正常。
- 通过 `/page?n=0/1/2` 切页；`POST /refresh` 后 `fetched_age_sec` 立即重置；未操作时约 5 分钟自动刷新一次（观察到年龄计数从 2 秒增长到 293 秒，随后重置为 2 秒）。
- 本次没有在改版后实测物理按键翻页或切换 WiFi 的完整配网流程。

天气数据仅供日常参考，可能存在延迟或误差；来源为 Open-Meteo。

## 更多玩法（扩展点子，尚未实现）

下面是为这块板准备的后续项目想法。当前 demo 固件里的 TFT 驱动、中文字库、WiFi 配网和 Web 服务可以复用；但当前天气 demo 固件已经占用约 80% Flash，新项目最好另起一个固件。板载资源以屏幕、五向键、WiFi/BLE 和两颗 LED 为主；需要麦克风、摄像头、声音或额外传感器时再外接模块。

### 不接外设就能玩

| 点子 | 好玩的地方 |
| --- | --- |
| 桌宠番茄钟 | 25 分钟专注倒计时，休息时让像素桌宠活动；每天专注次数存进 NVS，联网校时，网页查看统计 |
| 迷你游戏机 | 贪吃蛇、2048、打砖块、Flappy Bird；五键操控，NVS 保存最高分 |
| 电子木鱼 / 大按钮计数器 | 按 SELECT 出现「功德 +1」动画，数字持久保存；也可做投票器、门票计数器 |
| 极客监控屏 | 轮询 GitHub Actions、网站 uptime、服务器 CPU 或某个 API；正常显示绿色，失败变红，左右键切换监控项 |
| 附近 BLE 设备雷达 | 扫描周围蓝牙设备，显示数量、信号强度和最近设备；没有摄像头也能「看见」周围 |
| 单词闪卡机 | 网页导入词表，屏幕出题、SELECT 显示答案；左右标记「会/不会」，记录错词 |

### 接一点小模块

- **BME280 / SCD41 空气质量站**：室内温湿度、气压、CO₂ 趋势图；超标亮红灯，数据展示在网页。
- **无源蜂鸣器**：节拍器、简单音乐盒，或给贪吃蛇加音效。
- **红外接收 + 发射模块**：学习家中遥控器，做万能遥控器，屏幕显示按键映射。
- **光敏电阻或热敏电阻**：接空闲的 ADC 引脚（GPIO0 / GPIO1），做迷你照度计、温度计或低频波形显示器。
- **门磁 / PIR 人体传感器**：门禁提醒，开门后屏幕告警并通过 ntfy 等推送通知。

### 用手机 App 配合 BLE

ESP32-C3 支持 Bluetooth 5 LE：手机可以作为 Central 扫描并连接，ESP32 作为 Peripheral，通过 GATT 服务提供状态、通知和指令。它不支持经典蓝牙，所以不能做 A2DP 蓝牙音箱或 SPP 串口。当前天气 demo 固件只用了 WiFi，还没有启用 BLE。

- **手机遥控器**：控制屏幕翻页、刷新天气、切换番茄钟、重新配网等。
- **手机键盘输入**：在 App 里输入城市名、单词表、闹钟、WiFi 密码，再通过 BLE 发给设备。
- **手机通知屏**：把手机收到的提醒、日程、待办发送到小屏。Android 可通过通知读取权限获取通知，iOS 限制较多，一般由 App 主动发送。
- **手机当游戏手柄**：用陀螺仪、加速度计、触摸滑动控制小游戏，手机当摇杆、ESP32 屏幕当游戏画面。
- **手机转发数据**：设备没有直连互联网时，手机把定位、天气、行情、日历通过 BLE 转发过来，也可把按键事件回传手机。
- **找手机 / 离开提醒**：按设备按键让手机响铃；手机检测 BLE 信号变弱时提醒设备离开范围。RSSI 测距不准，只适合判断「在附近 / 不在附近」，不要用来做精确距离。
- **BLE MIDI 控制器**：五个按键当音符或控制键，连接手机 MIDI App 或音乐软件。
- **靠近感应互动装置**：检测到手机靠近后亮屏、切换画面、触发抽奖或签到。
- **电子胸牌 / 展位信标**：BLE 广播网址，手机扫描打开；也可配合 App 展示。
- **外接传感器数据上手机**：接上 BME280 等传感器后，在手机上查看实时曲线并保存历史。

开发时先用手机上的 **nRF Connect** 或 **LightBlue** 测试。手机 App 可用 Flutter 的 `flutter_blue_plus`、React Native 的 BLE 库，或原生 Swift / Kotlin；Android Chrome 可以试 Web Bluetooth，iOS Safari 不支持，需要安装 App。ESP32 侧建议用 NimBLE-Arduino 开 GATT 服务：一个 characteristic 用 Notify 推送状态，另一个用 Write 接收指令。

需注意：WiFi 和 BLE 共用 2.4 GHz 射频，当前 demo 固件的 Flash 也已占用约 80%，最好新开固件。如果 BLE 要控制门锁或重要开关，必须加配对认证和权限控制，不要使用无保护的读写接口。

### 更折腾的玩法

- **WiFi CSI 人体活动感应**：利用 WiFi 信号变化判断有人走过、挥手，不需要摄像头。
- **USB HID 宏键盘**：5 个键做静音、切歌、启动脚本等快捷键，屏幕显示当前宏；需要折腾 TinyUSB / USB HID。
- **Home Assistant 控制面板**：通过 MQTT 显示家中传感器，按键控制灯或空调。

如果只挑一个开工，首推桌宠番茄钟（能用满屏幕、按键、联网和持久存储）或 WiFi CSI 人体感应（更有挑战性）。
