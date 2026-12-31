# T5AI 圆柱 LED 音乐灯

基于 **TuyaOpen / T5AI-Core (BK7258)** 的 96 颗 WS2812 圆柱屏控制器：网易云实时飙升榜流式播放、蓝牙音响、网页控制台，以及随节拍与低音联动的多组灯光动画。

本仓库只包含**应用源码与使用说明**，需放进 TuyaOpen 工程树内编译，不能独立构建。

## 硬件

| 项目 | 说明 |
| --- | --- |
| 主控 | T5AI-Core 开发板（BK7258），TuyaOpen 板型 `TUYA_T5AI_CORE` |
| 灯带 | 96 颗 WS2812，DIN 接 P4（GPIO4 / SPI1 MOSI），线序 `GRB_ORDER` |
| 屏幕布局 | 螺旋盘绕 17 列 × 5 行 = 85 颗，余下 11 颗为底部进度条灯 |
| 其他引脚 | P29 按钮（短按播放/暂停，长按配网）、P9 板载心跳 LED、P39 功放使能 |

坐标映射：`row = i / 17`，`slot = i % 17`，`screen_col = (8 + 5 - slot) % 17`；屏幕中心列 8 对准物理 slot 5。第 0 列与第 16 列在圆柱上相邻，因此所有水平动画都按 17 取模环绕。

## 目录结构

```
CMakeLists.txt          应用组件（T5AI 蓝牙私有头文件包含路径）
app_default.config      板型 / SPI / AI_PLAYER 等 Kconfig 开关
config/                 板级配置
src/
  cylinder_led.c/.h     96 灯圆柱屏、显示模式、律动动画引擎、时钟、进度条
  music_player.c/.h     网易云流式播放、缓存、搜索、歌单、Goertzel 频谱与节拍检测
  wifi_portal.c/.h      SoftAP 配网、HTTP 控制台、全部 API、状态上报
  bt_audio.c/.h         蓝牙 A2DP Sink（SBC 解码后送喇叭/频谱）
```

## 编译与烧录

1. 准备 [TuyaOpen](https://gitee.com/tuya-open/TuyaOpen) 工程（本项目的板型与工具链均依赖它）。
2. 把本仓库内容放到 `TuyaOpen/apps/custom/cylinder_led/`。
3. 使用 TuyaOpen 的 Python 环境执行构建：

```bash
cd TuyaOpen/apps/custom/cylinder_led
../../../.venv/Scripts/python.exe ../../../tos.py build
```

产物在 `dist/cylinder_led_1.0.0/cylinder_led_QIO_1.0.0.bin`。

4. 用 tyutool 烧录（Windows 示例，串口按实际修改）：

```bash
tools/tyutool/cli/tyutool_cli.exe write -d t5ai -p COM4 -f \
  TuyaOpen/apps/custom/cylinder_led/dist/cylinder_led_1.0.0/cylinder_led_QIO_1.0.0.bin
```

P9 心跳灯用于判断渲染主循环是否存活。当前固件 SHA256：`ae110e612cb57c93cafca766d8ee8c8b0aa8cce89825b2e09e514c66daba185e`。

**不想自己编译**：可直接从 [Releases / v1.0.0](https://github.com/asasasasqwqw391/t5ai-cylinder-led/releases/tag/v1.0.0) 下载 `cylinder_led_QIO_1.0.0.bin`（全量烧录），同页另附 `..._UA_...bin`（应用升级）、`..._UG_...bin`（OTA 分区包）与 `build-manifest.json`（分区表、Flash 布局、各产物 SHA256）；Release 说明里列有校验值与烧录命令。

第一次烧录请看 **[FLASHING.md — 详细烧录教程](FLASHING.md)**，从准备驱动、找 COM 口到命令参数、正常输出与常见坑都有说明。

## 连接与配网

设备有两种网络状态：`PORTAL_STATE_AP`（配网热点）与 `PORTAL_STATE_STA`（已连路由器）。

1. **首次上电 / 没有 WiFi 凭据**：设备开 SoftAP，SSID `T5AI-Pixel`、密码 `12345678`，自身地址 `192.168.50.1`。内置 DNS 会把任意域名重定向到配网页，手机连接热点后一般会自动弹出；若没弹出，浏览器手动打开 `http://192.168.50.1/`。
2. **配网**：在页面填入路由器 SSID 与密码并提交（无密码可留空），约 1.5 秒后设备切到 STA 模式连接路由器。若连接失败会自动回落到 SoftAP 重新配网。
3. **找到控制台地址**：联网成功后灯屏会滚动显示 `IP:192.168.x.x` 约 12 秒（IP 横幅），也可在路由器后台查设备 IP 或从串口日志 `IP banner:` 读取。手机或电脑与设备**同一局域网**，浏览器打开 `http://<设备IP>/` 即为控制台。
4. **未联网时**：灯屏交替显示蓝色呼吸 WiFi 图标与 "WIFI" 文字，提示当前处于配网状态。

**P29 按钮**（低电平有效）：短按（<5 s）播放/暂停或起播；长按 ≥5 s 断开当前蓝牙设备；长按 ≥10 s 清除已存 WiFi、断开蓝牙并重启 SoftAP 重新配网（显示模式同时回到频谱）。

## 手机蓝牙当音响

设备是**经典蓝牙 A2DP Sink（从模式）**，即一台蓝牙音箱，手机连我、手机出声源。

1. 打开手机 设置 → 蓝牙，搜索 **`T5AI-Pixel`**（设备类设为 Soundbar），配对并连接。
2. 在手机上播放任意音乐，声音即从设备喇叭输出。链路为 A2DP 接收 → SBC 解码 → 16 kHz 单声道 PCM 送功放（P39 使能）。
3. 解码后的 PCM 同时喂给频谱与低音节拍检测，因此律动、频谱等灯效会跟着**蓝牙音乐**跳动，不依赖网易云播放。
4. 连接成功后底部 11 颗灯变为**常亮蓝色呼吸**（优先级高于红色进度条），网页「蓝牙音响」卡片显示状态 `waiting` / `connected` / `streaming` 以及 SBC 编码参数（采样率/声道/块长/子带/bitpool）。
5. 断开：手机侧直接断开，或 P29 长按 ≥5 秒让设备主动断开。长按 ≥10 秒重新配网时也会一并断开蓝牙。

蓝牙与 WiFi 可同时开启，两者不冲突；蓝牙音频不会打断正在进行的网络流式播放，但会共用同一套喇叭与频谱入口。

## 功能

- **实时随机飙升榜**：每次补货从网易云榜单随机取可播放曲目，3 首前瞻缓存；记录最近 24 首避免短期重复（榜位与 ID 双重去重），Fisher-Yates 洗牌与抽位使用无偏随机数。
- **播放**：顺序/随机歌单（最多 50 首，可重新洗牌）、播完自动回实时榜、跳过不可播曲目、next/prev 循环。
- **搜索**：网易云搜索，每页 12 条、支持翻页与无结果提示；结果可直接播放或加入歌单。
- **蓝牙音响**：A2DP Sink，连接后底部 11 颗灯保持蓝色呼吸；蓝牙音频也喂给频谱与节拍检测。
- **网页控制台**：亮度、显示模式、音量、进度、歌单、画板、蓝牙状态、低音/节拍数值。

## 显示模式

| mode | 名称 | 说明 |
| --- | --- | --- |
| 0 | 频谱 | 17 段实时频谱，每带独立 AGC，峰值像素平滑渐亮 |
| 1 | 律动 | 节拍/低音联动的 5 组动画，见下节 |
| 2 | 关屏 | 全灭 |
| 3 | 循环文字 | 5×5 字库 + 流动彩虹色 |
| 4 | 画板 | 网页上传 5×17 像素画；可选「画板滚动/静止」，滚动为 17 列无缝环旋转 |
| 5 | 时钟 | 3×5 紧凑数字显示 `HH:MM`，17 列时间带无缝绕柱滚动（约 7.1 秒一圈），冒号每秒闪、秒点在末列跳动 |

**律动 5 组动画**（约 8 秒自动轮播，也可单独锁定任意一组）：

1. 彗星环绕 — 双向绕环、正弦纵向摆动、渐隐尾迹，交汇处加色发白
2. 节拍水波 — 鼓点生成的扩散波纹，带波前亮环与余辉
3. 光瀑流 — 17 列独立下落光条，落地闪底灯
4. 万花筒 — 镜像对称花纹绕环旋转
5. 能量柱 — 频谱渐变柱、上滚条纹、下滑峰值帽、节拍火花

信号链：解码 PCM 的 1024 样本窗口 → 前 6 个 Goertzel 带（30–115 Hz）原始能量 → 慢平均参考 → 超均值 ≥30% 且冷却 160 ms 判为鼓点。低音包络做**对比度拉伸**（亮更亮、暗更暗）；每拍先把整屏压暗到约 44%，再画 255 全亮的扩散冲击环，拍后逐帧恢复。各场景的参数（速度、尾迹、瓣数、柱高、波前亮度）同时随低音与鼓点强度变化。无音乐时用正弦待机节奏，有音频时完全由真实信号接管。

**底灯进度条**：统一红色，`11 颗 × 255 级亮度`（边界灯连续渐亮，2795 级有效分辨率），从左往右填充；律动无进度时改为从左往右的红色流光。蓝牙连接时蓝色呼吸优先。

## HTTP API

GET：`/`、`/api/status`、`/api/playlist`、`/api/draw`、`/api/search?q=...&offset=...`

POST：`/api/provision`、`/api/brightness`、`/api/volume`、`/api/display`、`/api/draw`、`/api/music`、`/api/music/play|pause|next|prev|stop|clear|remove`、`/api/playlist/add|remove|clear|play|reshuffle`、`/api/toplist`、`/api/bt/test`

`/api/display` 的 JSON 字段：`mode` (0–5)、`scene` (0–4，锁定单组动画)、`rauto` (自动轮播开关)、`dscroll` (画板滚动开关)、`next` (切下一组动画)、`text` (循环文字)。

`/api/status` 除播放/音量/亮度信息外，还返回 `mode`、`scene`、`rauto`、`dscroll`、`bass` (0–100)、`beat` (鼓点计数)、`manual`/`mpos`/`mcount` (歌单模式与进度)、`next_title` (歌单模式下的真实下一曲标题)、蓝牙状态与频谱数据。

## 实现要点

- **流式播放**：用裸 socket HTTP 绕开 coreHTTP 对 CDN 响应的严格解析；PSRAM 环形缓冲（约 6 MB）+ 解码喂入线程；CDN 首窗停顿后按 `Range` 续传。开局 15 秒内 recv 超时 200 ms、缓冲不足 32 KB 即提前续传，并缓存 DNS 结果，用于消除开头卡顿。
- **频谱**：1024 点 Hann 窗 + 17 路 Goertzel（15.6 Hz 分辨率），每带按自身慢平均归一化驱动频谱柱；节拍检测另走未归一化的原始低频能量，避免 AGC 抹平鼓点瞬态。
- **时间**：优先 SDK 已同步的本地时间；未同步时由专用线程读取 `music.163.com` 的 HTTP `Date:` 头换算 epoch + UTC+8，每 30 分钟校准。
- **网页**：服务端单文件 HTML，`http_send` 静态缓冲 16384 字节；状态由前端定时拉取 `/api/status` 刷新。

## 涂鸦相关工具与源码地址

| 资源 | 地址 | 说明 |
| --- | --- | --- |
| TuyaOpen 框架源码（官方主仓库） | https://github.com/tuya/TuyaOpen | 本项目构建所依赖的 SDK 与板级支持 |
| TuyaOpen 框架源码（国内镜像） | https://gitee.com/tuya-open/TuyaOpen | 本机的 git remote 指向这里，国内拉取更快 |
| 构建工具 `tos.py` | TuyaOpen 仓库根目录 `tos.py` | `python tos.py build` 的入口 |
| 板级配置 | TuyaOpen 仓库 `boards/T5AI/TUYA_T5AI_CORE/` | 引脚、显示、音频等板级注册 |
| tyutool 源码 | https://github.com/tuya/tyutool ／ https://gitee.com/tuya-open/tyutool | 烧录与授权工具，Apache-2.0 |
| tyutool 下载 | https://github.com/tuya/tyutool/releases/latest | GUI 安装包与独立 CLI；本机使用 **3.2.10** |
| tyutool 工具页 / CLI 参考 | https://tuyaopen.ai/zh/tools/tyutool ／ https://www.tuyaopen.ai/zh/docs/tyutool/cli | 下载指引、GUI 说明、完整命令参数 |
| TuyaOpen 文档站 | https://tuyaopen.ai | 环境搭建、T5-AI 板资料、工具文档 |
| 环境搭建 / T5-AI 板 | https://tuyaopen.ai/docs/quick-start/enviroment-setup ／ https://tuyaopen.ai/docs/hardware-specific/t5-ai-board/overview-t5-ai-board | 新手从这里起步 |
| 涂鸦开发者平台 | https://developer.tuya.com | IoT 平台、设备授权 UUID/AuthKey、模块数据手册 |
| 本项目固件 Release | https://github.com/asasasasqwqw391/t5ai-cylinder-led/releases/tag/v1.0.0 | 可直接下载的 QIO/UA/UG 固件 |

本项目基于 TuyaOpen SDK commit `94f3831`、平台 commit `bd1d9b7` 构建（见 Release 附件 `build-manifest.json`）。烧录步骤见 [FLASHING.md](FLASHING.md)。

## 依赖与许可

源码基于 TuyaOpen SDK 接口编写，构建需要完整的 TuyaOpen 工程与其工具链、tyutool。第三方服务（网易云音乐接口）仅用于个人设备播放，使用时请遵守对应服务条款。本仓库未附带 TuyaOpen 上游代码与编译产物（`.build/`、`dist/` 已在 `.gitignore` 中排除）。
