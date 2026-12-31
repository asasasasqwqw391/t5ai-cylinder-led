# 烧录教程（通俗易懂版）

**烧录是什么**：把编译好的 `.bin` 固件写进开发板的 Flash（相当于给板子"装系统"）。写完后板子自动重启，跑的就是新固件。整个过程一条命令、约 1 分钟，**不需要按住任何按键**，也不用拆线或接跳线。

本教程针对 **T5AI-Core 开发板 + 96 颗 WS2812 圆柱屏**这个项目。

---

## 一、准备东西

| 需要 | 说明 |
| --- | --- |
| 一台 Windows 电脑 | 下面的命令以 Windows 为例 |
| 一根 USB 数据线 | 要能传数据的，不是只能充电的线 |
| T5AI-Core 开发板 | 用 USB 连到电脑 |
| 烧录工具 `tyutool_cli.exe` | 从 [tyutool Releases](https://github.com/tuya/tyutool/releases/latest) 单独下载 CLI 包（本机 3.2.10，放在 `tools/tyutool/cli/`） |
| 固件 `cylinder_led_QIO_1.0.0.bin` | 见下一节 |

**检查驱动**：插上板子后打开「设备管理器 → 端口 (COM 和 LPT)」，能看到新增的 COM 口就说明 USB 转串口驱动正常；看不到就先装这块板子的串口驱动，再往下做。

> 灯带接不接都能烧录 —— 烧的是板子本身，不是灯带。

---

## 二、固件从哪来

**方式 A：直接下载（推荐新手）**

打开 [Releases / v1.0.0](https://github.com/asasasasqwqw391/t5ai-cylinder-led/releases/tag/v1.0.0)，下载 **`cylinder_led_QIO_1.0.0.bin`**（约 2.8 MB）。

- `QIO` 是**全量烧录固件**，从 Flash 的 0 地址开始写，首次烧录用它。
- 同页的 `UA` / `UG` 是升级包（做 OTA 升级才用），**不要拿来做首次烧录**。
- `build-manifest.json` 记着分区表和各产物的 SHA256，可用来校验。

**方式 B：自己编译**

按 [README](README.md) 的「编译与烧录」章节构建，产物在：

```
TuyaOpen/apps/custom/cylinder_led/dist/cylinder_led_1.0.0/cylinder_led_QIO_1.0.0.bin
```

两种方式得到的文件，烧录方法完全一样。

---

## 三、找到 COM 口

1. 插上板子，打开「设备管理器 → 端口 (COM 和 LPT)」，记下新增的 COM 号，例如 `COM4`。
2. 这块板子通常会出**两个**串口：一个用于烧录、一个用于看运行日志。本项目实测烧录口 `COM4`、日志口 `COM7`；换电脑或换线编号会变，以设备管理器为准。
3. 如果一直握手失败，换另一个 COM 号再试一次。

> **重要**：烧录期间关掉串口监视器 / 串口调试助手，同一个 COM 口不能被两个程序同时占用。

---

## 四、执行烧录

打开 Git Bash（CMD / PowerShell 也行），先进入放有 `tools` 目录的工作目录（本机是 `D:/Users/admin/Desktop/t5ai`）：

```bash
cd D:/Users/admin/Desktop/t5ai
```

然后执行（把 `COM4` 和固件路径换成你自己的）：

```bash
./tools/tyutool/cli/tyutool_cli.exe write -d t5ai -p COM4 -f "D:/Users/admin/Desktop/t5ai/TuyaOpen/apps/custom/cylinder_led/dist/cylinder_led_1.0.0/cylinder_led_QIO_1.0.0.bin"
```

如果你是从 Release 下载的，把 `-f` 后面改成下载目录里的路径即可，例如 `-f "C:/Users/admin/Downloads/cylinder_led_QIO_1.0.0.bin"`。

**每个参数是什么意思**

| 片段 | 含义 |
| --- | --- |
| `tyutool_cli.exe write` | 用涂鸦烧录工具执行"写入" |
| `-d t5ai` | 芯片/平台型号是 T5AI，别改 |
| `-p COM4` | 烧录用的串口号 |
| `-f "..."` | 固件文件的完整路径，路径有空格时一定要加引号 |

工具会自动完成握手、解锁、擦除、写入、加保护、重启，波特率也会自己协商，不用手动设置。

---

## 五、正常的话你会看到什么

实测输出大致如下（约 55 秒）：

```
tyutool v3.2.10  windows/x86_64
write  T5AI  COM4  921600
  File   .../cylinder_led_QIO_1.0.0.bin  2.8 MiB
  Range  0x00000000 -> 0x002C7BA0

Handshake        [OK] Handshake complete
Flash ID         [OK] Flash ID: 0x001765c8
Unprotect         OK
Erase            10%  20% ... 100%   [OK] Erase complete
Write            10%  20% ... 100%   [OK] Write complete
Protect           OK
Reboot           [OK] Device rebooted
Flash OK  55.7s
```

看到 **`Flash OK`** 就成功了。工具会自动重启板子，不用手动断电。

---

## 六、校验固件（可选但推荐）

下载完或编译完，先算一下 SHA256，和 Release 说明里的值对照，避免烧进错文件或下载不完整。

Git Bash 里：

```bash
sha256sum "固件路径/cylinder_led_QIO_1.0.0.bin"
```

CMD / PowerShell 里：

```
certutil -hashfile "固件路径\cylinder_led_QIO_1.0.0.bin" SHA256
```

正确值：

```
ae110e612cb57c93cafca766d8ee8c8b0aa8cce89825b2e09e514c66daba185e
```

（另两个升级包与分区表见 `build-manifest.json`。）

---

## 七、怎么确认烧进去的固件在跑

- **P9 板载心跳灯**会周期性闪烁，说明渲染主循环活着。
- 板子开出的 WiFi 热点 **`T5AI-Pixel`** 能搜到。
- 灯屏会先滚动显示 `IP:192.168.x.x` 约 12 秒（联网成功后），未联网时交替显示 WiFi 图标与 "WIFI" 文字。
- 想看详细日志，用日志串口（本机是 `COM7`）跑：

```bash
timeout 60 ./tools/tyutool/cli/tyutool_cli.exe monitor -d t5ai -p COM7 --plain -l "C:/Users/admin/AppData/Local/Temp/monitor.log"
```

---

## 八、常见坑

| 现象 | 原因 / 处理 |
| --- | --- |
| 设备管理器没有 COM 口 | 装 USB 转串口驱动；换一根能传数据的线 |
| `Handshake` 一直不过 | 串口监视器占用了端口，关掉它；或换另一个 COM 号试 |
| 提示找不到文件 | `-f` 路径写错，用完整路径并加引号 |
| 烧了 `UA`/`UG` 后行为异常 | 首次烧录必须用 `QIO` 全量包；升级包只用于 OTA |
| 烧完灯不亮 | 先确认灯带 DIN 接 P4（GPIO4 / SPI1 MOSI）、供电正常；再确认心跳灯是否闪 |
| 想换回旧版本 | 重新烧对应版本的 `QIO` 全量包即可，不需要先擦除 |

---

## 九、下一步

烧录成功后，第一次使用要做配网，之后才能打开网页控制台；也支持手机蓝牙直连当音响。完整步骤看 [README 的「连接与配网」和「手机蓝牙当音响」](README.md#连接与配网)。
