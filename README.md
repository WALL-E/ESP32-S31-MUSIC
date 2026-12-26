# ESP32-S31 蓝牙音响固件（ESP32-S31-HARMAN）

基于 **ESP32-S31 Function-CoreBoard-1** 的经典蓝牙蓝牙音响播放器固件：开发板通过 **RJ45 以太网**（`192.168.4.1`）与电脑直连，同时常开一个 **开放 Wi-Fi 热点 + 强制门户（Captive Portal）**（`ESP32-S31-Music`，`192.168.5.1`），扫描/连接蓝牙音响（A2DP Source），从 **U 盘根目录** 随机循环播放 **MP3 / FLAC** 音乐，并支持在网页中直接上传音乐文件到 U 盘。**未成功连接蓝牙音响时自动改用板载 ES8311 + NS4150B 扬声器出声**，蓝牙连接后自动切换到蓝牙音响，断开后再自动回落板载扬声器。

- 目标芯片：`esp32s31`（16 MB Flash + 16 MB PSRAM）
- 开发框架：ESP-IDF **v6.1.1**
- 蓝牙角色：Classic Bluetooth A2DP **Source** + AVRCP **Controller**
- 网络：以太网静态 IP `192.168.4.1/24` + 常开开放 Wi-Fi SoftAP `192.168.5.1/24`（DHCP + DNS 劫持强制门户）

---

## 目录

1. [功能特性](#功能特性)
2. [硬件与环境要求](#硬件与环境要求)
3. [系统架构](#系统架构)
4. [目录结构](#目录结构)
5. [快速开始](#快速开始)
6. [网页门户使用说明](#网页门户使用说明)
7. [音乐格式与音质说明](#音乐格式与音质说明)
8. [HTTP API](#http-api)
9. [配置与可调参数](#配置与可调参数)
10. [日志与调试](#日志与调试)
11. [常见问题排查](#常见问题排查)
12. [已知限制](#已知限制)
13. [第三方组件与许可](#第三方组件与许可)

---

## 功能特性

### 蓝牙音响
- 经典蓝牙扫描（Inquiry 约 10 秒）、连接、断开、状态实时反馈
- 支持 SSP 数字配对（固件自动确认，网页显示 6 位配对码）以及传统 PIN 配对（回复 `0000`）
- **已配对设备列表**（最多显示 8 个），记录设备名（NVS `bt_names`）
- **默认设备**：可将已配对音响设为默认设备（NVS `bt_default` 持久化）；设备启动后**每 5 秒**尝试连接默认设备，连接成功后自动开始播放
- 连接超时自动复位（25 秒），避免界面停留在「连接中」
- AVRCP Controller：支持绝对音量设置（0–127）并接收音响音量变化通知
- **SBC 编码协商**：按解码输出需求优选采样率与参数（详见[音乐格式与音质说明](#音乐格式与音质说明)），并把协商结果（采样率、声道模式、块长、子带数、分配方式、Bitpool 范围）显示在网页上

### 板载扬声器回落（无蓝牙音响时）
- 未成功连接蓝牙音响（未配对、扫描/连接失败、默认设备不在范围内等）时，音乐自动通过板载 **ES8311 单声道 Codec → NS4150B 3 W D 类功放 → Speaker 接口** 播放，插上 U 盘即开始随机循环，无需等待蓝牙
- 蓝牙连接成功时立即停用板载扬声器（PA 拉低、DAC 静音、I2S 关闭并等待当前数据块播放完），无缝切换到 A2DP 蓝牙音响播放同一首歌；蓝牙断开后自动恢复板载扬声器继续播放
- 板载扬声器输出固定 **44.1 kHz / 16-bit / 单声道**（I2S 立体声槽复制同一采样），与 A2DP 立体声输出共用同一个 PCM 环形缓冲与重采样器，通过互斥锁保护格式切换
- 相关引脚：I2C `SCL=GPIO50 / SDA=GPIO51`（ES8311 地址 `0x18` 或 `0x19`）；I2S `MCLK=GPIO52 / BCLK=GPIO53 / LRCK=GPIO55 / DSDIN=GPIO56`（`ASDOUT=GPIO54` 未使用）；功放使能 `PA_CTRL=GPIO57`（高有效）；`Codec_CE` 硬件上拉常使能
- 仅在检测到 ES8311（读取芯片 ID `0x8311` 成功）时启用；初始化失败时自动禁用并保持原有「蓝牙连接才播放」行为，不影响其他功能

### 音乐播放
- 曲库来自 **U 盘根目录** 的 `.mp3` 与 `.flac` 文件（扩展名大小写不敏感），最多 **64 首**，中文文件名支持（FatFS UTF-8 长文件名）
- U 盘热插拔：插入自动挂载 `/usb` 并扫描曲库，拔出时停止播放并安全卸载
- 未连接蓝牙音响时插上 U 盘即**随机循环**播放全部曲目（板载扬声器）；蓝牙连接成功后自动切到蓝牙音响播放当前曲目；一轮播完重新洗牌，且不会让当前曲目紧接着重复
- 切歌不重启 A2DP 流（保持连接，无重新协商）；曲目播完自动切下一首，解码损坏的帧/文件自动跳过
- 44.1 kHz 音源 bit-exact 直通；其他采样率（如 48 kHz / 32 kHz / 96 kHz）经 **16 抽头 / 512 相位 Blackman 窗 sinc 多相 FIR** 重采样到协商采样率（默认 44.1 kHz）
- PSRAM 环形缓冲（65536 立体声帧 ≈ 1.49 s）+ 0.5 s 预填充；欠载时平滑衰减避免爆音，并统计 `underflows`
- 支持 MP3（minimp3）与原生 FLAC（dr_flac）：单/双声道，8–96 kHz，16/24 bit（24 bit 内部转为 16 bit）

### 网页门户（`http://192.168.4.1`）
- 单页内嵌（HTML 通过 `EMBED_FILES` 编进固件，不依赖外网资源，无第三方前端库）
- 顶部显示以太网 / U 盘 / 本机地址 / 当前音频输出状态（「输出：蓝牙音响 / 板载扬声器 / 板载扬声器待机」）；底部固定播放栏显示当前曲目、状态（含「· 板载扬声器」）、进度与时间
- **蓝牙音响卡片**：扫描、设备列表（过滤/展示音频设备）、连接、断开、已配对设备列表、设为默认设备、配对码提示、协商结果面板
- **音乐曲库卡片**：可折叠（≤10 首默认展开，>10 首默认折叠，手动选择记入 `localStorage`）、折叠时显示「当前播放 · 共 N 首」、搜索（服务端过滤，防抖 220 ms）、分页每页 50 首（加载更多）、切歌仅切换高亮不重建列表
- **上传音乐卡片**：多选/拖拽文件、串行队列、进度条、取消、剩余空间显示；播放中上传自动限速避免断音
- 响应式布局，适配手机/电脑浏览器

### 网络与存储
- 以太网（YT8531 RGMII PHY）+ 静态 IP `192.168.4.1/24`
- **常开开放 Wi-Fi 热点**：SSID `ESP32-S31-Music`（无密码），信道 11 / 20 MHz，AP IP `192.168.5.1/24`，最多 4 个客户端；内置 DHCP 服务（`192.168.5.x`）与 UDP 53 **DNS 劫持**（所有域名解析到 `192.168.5.1`），80 端口通配符兜底重定向到 `http://192.168.5.1/`，并设置 DHCP option 114（Captive Portal URI），手机/电脑连接热点后自动弹出控制页面
- 热点与蓝牙状态解耦：蓝牙连接/断开不会启停或重配 Wi-Fi；热点 SSID / 密码固定，不在页面上展示或修改
- **蓝牙/Wi-Fi 共存策略**：esp32s31 的 2.4 GHz 射频由蓝牙与 Wi-Fi 共享，A2DP 持续发送音频时 Wi-Fi 热点会严重丢包。因此只要有 Wi-Fi 客户端处于关联状态（以及最后一个客户端离开后的约 1 秒宽限期），固件会自动暂停 A2DP 媒体流（`AVDTP SUSPEND`），把空口让给 Wi-Fi；**蓝牙 ACL 链路、配对关系和音响连接全程保持不断开**，所有 Wi-Fi 客户端离开约 1 秒后自动恢复播放（详见[已知限制](#已知限制)）
- 以太网与 Wi-Fi 热点共用 80 端口门户与 8081 端口上传服务（两个网段均可访问）
- 独立的 **8081 端口上传服务**，与 80 端口控制面隔离，上传大文件时页面状态轮询不阻塞
- U 盘挂载：USB Host + Mass Storage（`espressif/usb_host_msc`），MBR + FAT32/FAT16，仅支持单盘
- USB 主机驱动 DMA 缓冲放入 PSRAM（`CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y`），为 Wi-Fi + 蓝牙 + USB MSC 并发留出内部 RAM

### 网页上传音乐
- 协议：`PUT/POST http://192.168.4.1:8081/upload?name=<URL 编码文件名>&size=<字节数>`（Wi-Fi 热点下为 `http://192.168.5.1:8081/upload?...`），请求体为文件原始字节
- 单文件上限 **200 MB**；写入临时文件 `/usb/.upload.tmp`，校验通过后原子 `rename` 到目标文件名
- 文件名清洗与长度限制（最长 120 字节），仅允许 `.mp3` / `.flac`
- 重名自动加序号（`歌名 (1).mp3`、`歌名 (2).mp3`……），不覆盖已有文件
- 文件头校验：MP3 需 `ID3` 或合法帧同步；FLAC 需 `fLaC` 魔数；不合格直接拒绝并删除临时文件
- 空间预检：剩余空间需 ≥ 文件大小 + 1 MB 余量
- 按实际收到的字节数精确限速：
  - 以太网：播放中约 **530 KB/s**；未播放时全速上传
  - **Wi-Fi 热点：播放中约 160 KB/s（更保守），未播放时约 800 KB/s**
- 上传中断（客户端关闭、连接断开或超过 15 秒无新数据）会自动关闭临时文件并删除 `/usb/.upload.tmp`、清除 `uploading` 状态；客户端空闲超时返回 `408 Request Timeout`
- 上传完成后通知播放器刷新曲库，**不打断当前播放**；新歌在当前曲目结束后进入随机序列

---

## 硬件与环境要求

| 项目 | 要求 |
|---|---|
| 开发板 | ESP32-S31 Function-CoreBoard-1（16 MB Flash、16 MB PSRAM） |
| 网络 | 方式一：开发板 RJ45 网口与电脑网口直连（或经交换机同一链路），电脑网卡设为 `192.168.4.100/24`；方式二：手机/电脑连接开放热点 `ESP32-S31-Music`（自动获取 `192.168.5.x`） |
| 存储 | U 盘：**MBR 分区表 + FAT32/FAT16**，可写（不支持 exFAT / NTFS / GPT） |
| 音响 | 支持蓝牙 A2DP Sink 的蓝牙音箱/耳机（固件只使用 SBC 编码）；没有蓝牙音响时使用开发板板载扬声器（ES8311 + NS4150B，1.25 mm 扬声器接口） |
| 开发环境 | ESP-IDF v6.1.1（目标 `esp32s31`），Python 3，USB 数据线连接开发板串口（如 COM3） |

> 如果 U 盘插上后无法挂载，请先在电脑上把 U 盘重新格式化为 **MBR + FAT32**（不要选 exFAT/GPT）。

---

## 系统架构

```
  电脑浏览器 / 手机 ───┬─ RJ45 以太网 192.168.4.1/24 ──┐
  (以太网 192.168.4.100)│                              │
                        │  Wi-Fi 热点 ESP32-S31-Music  │
                        └─ 192.168.5.1/24（强制门户）─┤
                                                       ▼
                  ┌──────────────────────────────────────────┐
                  │ esp_netif（以太网 + SoftAP）              │
                  │  · 80 端口: 网页 + REST API（两网段共用）  │
                  │  · 8081 端口: 文件上传服务（两网段共用）   │
                  │  · UDP 53: DNS 劫持 → 192.168.5.1         │
                  │  · DHCP Server（192.168.5.x）+ option 114 │
                  └────────────────────┬─────────────────────┘
                  ┌────────────────────┴──────────────┐
                  │          app_main                  │
                  │  app_state（全局状态+互斥锁）       │
                  └───┬──────────┬─────────┬──────┬────┘
        ┌─────────────┘          │         │      └──────────────┐
        ▼                        ▼         ▼                     ▼
┌────────────────┐      ┌────────────────┐ ┌────────────────┐ ┌─────────────────┐
│  bt_a2dp.c     │      │  usb_drive.c   │ │ upload_server.c│ │ wifi_portal.c   │
│ A2DP Source    │      │ USB Host MSC   │ │ HTTP 8081 上传  │ │ 常开 SoftAP     │
│ AVRCP CT       │      │ 挂载到 /usb    │ │ 临时文件+校验   │ │ DNS 劫持/门户   │
│ 扫描/配对/协商  │      │ 热插拔检测     │ │ 原子改名/限速   │ │ 客户端活动→暂停  │
│ 默认设备自动重连│      └───────┬────────┘ └───────┬────────┘ │ A2DP 流(共存)   │
└───────┬────────┘              │ 挂载/拔出通知           │      └─────────────────┘
        │ PCM 读取请求            ▼                        ▼
        │              ┌────────────────────────────────────┐
        └─────────────▶│           mp3_player.c             │
                       │ 解码任务 mp3_decoder（Core 0）      │
                       │ · minimp3 (MP3) / dr_flac (FLAC)   │
                       │ · 随机洗牌 + 曲目切换               │
                       │ · FIR 重采样                        │
                       │ · PSRAM PCM 环形缓冲（约 1.49 s）   │
                       └────────────────────────────────────┘
```

### 主要任务

| 任务名 | 代码 | 栈大小 | 核 | 说明 |
|---|---|---|---|---|
| `mp3_decoder` | `mp3_player.c` | 24576 | 0 | 解码、随机播放、重采样、填充 PCM 环形缓冲；同时处理曲库刷新命令队列 |
| `spk_out` | `spk_out.c` | 4096 | 1 | 板载扬声器输出：I2S 44.1 kHz 写入 + PA/DAC 启停（优先分配 PSRAM 栈，失败回退内部 RAM） |
| `bt_app` | `bt_a2dp.c` | 4096 | - | 串行化蓝牙操作（扫描/连接/断开/音量） |
| `bt_auto_conn` | `bt_a2dp.c` | 3072 | - | 每 5 秒检查并连接默认设备 |
| HTTP 门户 | `eth_portal.c` | 8192 | 1 | 80 端口：网页与 REST API，最多 10 个连接，12 个 URI |
| HTTP 上传 | `upload_server.c` | 8192 | 1 | 8081 端口：仅 `/upload`，2 个连接 |
| `dns_hijack` | `wifi_portal.c` | 4096 | 1 | UDP 53：DNS 劫持到 `192.168.5.1`（强制门户） |
| `usb_lib` / `usb_app` | `usb_drive.c` | 4096 ×2 | 1 | USB Host 库任务与 MSC 热插拔事件任务 |
| `upl_space` | `upload_server.c` | 3072 | - | 上传统计后异步探测 U 盘剩余空间 |

任务栈、优先级与核心分配见各源文件 `xTaskCreate*` / `httpd_config_t` 配置。

---

## 目录结构

```
ESP32-S31-HARMAN/
├── CMakeLists.txt              # 顶层工程定义（project ESP32-S31-HARMAN）
├── partitions.csv              # 分区表：nvs / phy_init / factory(app 0x1D0000)
├── sdkconfig                   # 当前生效的完整配置（已纳入版本管理）
├── sdkconfig.defaults          # 关键配置默认值（芯片、PSRAM、蓝牙、以太网、FatFS 等）
├── dependencies.lock           # 组件管理器锁文件
├── .gitignore                  # 忽略 build/、managed_components/、.workbuddy/、根目录 *.mp3 等
├── .gitattributes              # 源码统一 LF 行尾
└── main/
    ├── CMakeLists.txt          # 组件注册：源文件、EMBED_FILES(portal/index.html)、依赖
    ├── idf_component.yml       # 组件依赖：usb_host_msc 1.3.1
    ├── ESP32-S31-HARMAN.c      # app_main：初始化各模块
    ├── app_state.h / .c        # 全局状态结构、互斥锁、JSON 转义等辅助
    ├── bt_a2dp.h / .c          # 经典蓝牙 A2DP Source + AVRCP CT、配对、默认设备、SBC 协商
    ├── eth_portal.h / .c       # 以太网 + 静态 IP + HTTP 门户 + REST API
    ├── wifi_portal.h / .c      # 常开开放 SoftAP、DHCP、DNS 劫持、强制门户、客户端活动检测
    ├── mp3_player.h / .c       # 曲库扫描、随机播放、MP3/FLAC 解码、FIR 重采样、PCM 环形缓冲
    ├── spk_out.h / .c          # 板载扬声器回落：ES8311 I2C 初始化、I2S 输出、NS4150B PA 控制
    ├── usb_drive.h / .c        # USB Host MSC、挂载 /usb、文件系统诊断日志
    ├── upload_server.h / .c    # 8081 端口上传服务、校验、限速、空间探测
    ├── dr_flac.h               # FLAC 解码器单头文件（mackron/dr_libs）
    ├── dr_flac_impl.c          # dr_flac 实现（关闭 stdio 与 Ogg，走 FatFS 回调；实例内存由 mp3_player.c 的分配器放入 PSRAM）
    ├── minimp3/
    │   ├── minimp3.h
    │   ├── minimp3_ex.h
    │   └── minimp3_impl.c      # minimp3 实现
    └── portal/
        └── index.html          # 单页门户（HTML/CSS/JS 一体，编入固件）
```

---

## 快速开始

### 1. 准备 ESP-IDF 环境

安装 **ESP-IDF v6.1.1**（支持 `esp32s31` 目标），在终端中激活环境，例如：

```powershell
# 典型 Windows 安装（按本机实际路径调整）
. C:\esp\esp-idf\export.ps1
# 或使用 Espressif IDE 安装的 PowerShell 环境配置脚本
```

Linux / macOS：

```bash
. $HOME/esp/esp-idf/export.sh
```

### 2. 编译

工程已提交 `sdkconfig` 与 `sdkconfig.defaults`，目标已确定为 `esp32s31`，通常直接编译即可：

```bash
idf.py build
```

如果是全新克隆且 `build/` 为空，可先执行一次：

```bash
idf.py set-target esp32s31
idf.py build
```

生成产物位于 `build/ESP32-S31-HARMAN.bin`，各镜像烧录地址（`build/flasher_args.json`）：

| 镜像 | 地址 |
|---|---|
| `bootloader/bootloader.bin` | `0x2000` |
| `partition_table/partition-table.bin` | `0x8000` |
| `ESP32-S31-HARMAN.bin`（应用，最大 `0x1D0000` ≈ 1.81 MB） | `0x10000` |

### 3. 烧录

最简方式（全量烧录，串口按实际修改，如 `COM3`）：

```bash
idf.py -p COM3 flash
```

仅更新应用（保留 NVS 中的已配对设备与默认设备设置）：

```bash
python -m esptool --chip esp32s31 -p COM3 -b 460800 \
  --before default-reset --after hard-reset --no-stub \
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m \
  0x10000 build/ESP32-S31-HARMAN.bin
```

> 仅当分区表变更时才需要写 `0x8000`；仅当 bootloader 变更时才需要写 `0x2000`。

### 4. 配置电脑网卡

开发板不提供 DHCP，需要给电脑以太网口配置同网段静态 IP：

**Windows（管理员 PowerShell / CMD）：**

```bat
:: 设置静态 IP（网卡名称以「网络连接」中实际为准，常见为「以太网」；网关留空，避免影响电脑其他网络）
netsh interface ipv4 set address name="以太网" static 192.168.4.100 255.255.255.0
:: 恢复 DHCP
netsh interface ipv4 set address name="以太网" dhcp
```

**Linux：**

```bash
sudo ip addr add 192.168.4.100/24 dev eth0
# 或使用 NetworkManager：nmcli con mod <连接名> ipv4.addresses 192.168.4.100/24 ipv4.method manual
```

**macOS：**

系统设置 → 网络 → 以太网 → 详细信息 → TCP/IP → 手动，IP `192.168.4.100`，子网掩码 `255.255.255.0`。

设置完成后，浏览器访问 **http://192.168.4.1**。

> 如果电脑开启了系统/浏览器代理，请把 `192.168.4.1` 和 `192.168.4.*` 加入**代理绕过列表**，否则网页能打开但 8081 端口上传可能被代理拦截。

### 5. 通过 Wi-Fi 热点访问（可选，无需网线）

1. 用手机或电脑搜索开放 Wi-Fi：**`ESP32-S31-Music`**（无密码，信道 11 / 20 MHz）。
2. 连接后由开发板 DHCP 自动分配 `192.168.5.x` 地址；等待系统自动弹出强制门户页面（DNS 劫持 + DHCP option 114）。
3. 若没有自动弹出，请在浏览器访问 **`http://192.168.5.1`**（任意域名也会被劫持到该地址）。
4. Wi-Fi 客户端在线期间 A2DP 音频流会自动暂停（蓝牙连接与已配对音响保持不断开），页面操作/曲库/上传仍可使用；**所有 Wi-Fi 客户端断开约 1 秒后自动恢复播放**。

> 热点为常开配置，SSID / 信道 / IP 固定，页面不提供修改热点名称或密码的入口；热点不转发互联网、仅用于本地门户访问。

### 6. 首次使用流程

1. 将可写 U 盘（MBR + FAT32/FAT16，根目录放 `.mp3` / `.flac`）插入开发板，网页顶部显示「U盘 已挂载」；**即使没有蓝牙音响，也会自动通过板载扬声器开始随机播放**（顶部「输出」显示「板载扬声器」）。
2. 给蓝牙音响上电并进入配对模式，在网页「蓝牙音响」卡片点 **扫描附近蓝牙设备**（约 12 秒，扫描期间蓝牙占用 2.4G 射频，网页会短暂等待响应）。
3. 在设备列表中点击音响的 **连接**；若弹出配对码，在音响上确认（网页也会显示 6 位配对码；固件自动确认）。
4. 连接成功后自动切换到蓝牙音响播放当前曲目（板载扬声器静音/PA 关闭）；已连接卡片显示当前音响和完整 SBC 协商结果。
5. 在「已配对设备」中点击 **设置为默认设备**，以后开发板上电会自动每 5 秒尝试连接该音响，连上即切到蓝牙播放；未连上期间由板载扬声器继续播放。
6. 在「上传音乐到 U 盘」卡片选择或拖入音乐文件，队列逐个上传完成后曲库自动刷新。

---

## 网页门户使用说明

访问 `http://192.168.4.1`（以太网，如浏览器缓存旧页面，按 **Ctrl+F5** 强制刷新），或连接 `ESP32-S31-Music` 热点后访问 `http://192.168.5.1`。两个地址提供完全相同的页面与接口。

### 顶部状态
- 以太网：开发板以太网链路状态
- U盘：是否挂载（未挂载时无法上传，曲库为空）
- 地址：开发板本机 IP（`192.168.4.1`）
- 输出：当前音频输出（`蓝牙音响` / `板载扬声器` / `板载扬声器待机`）

### 蓝牙音响卡片
- **状态标签**：待初始化 / 扫描中 / 就绪 / 连接中 / 已连接 / 断开中
- **扫描按钮**：发起一次 Inquiry，结果列出附近设备（名称、地址、信号强度；音频设备优先）
- **已连接时**：显示音响名称、地址、断开按钮，以及 **蓝牙音频协商结果** 面板：
  - 采样率、声道模式、块长、子带数、比特分配、Bitpool 范围
  - 根据协商参数估算每帧字节数、帧时长与实际码率
- **已配对设备**：显示已绑定的设备，可点击「连接」或「设置为默认设备」（当前默认设备带徽标）；蓝牙地址保存在 NVS，设备名也缓存在 NVS，重连时无需再次配对
- **配对码提示**：SSP 数字比较时显示 6 位配对码

### 音乐曲库卡片
- 点击标题行折叠/展开；≤10 首默认展开，>10 首默认折叠，手动选择会记在浏览器 `localStorage`
- 折叠时只显示摘要「当前播放：曲名 · 共 N 首」，不请求曲目明细
- 展开后支持按歌名搜索（服务端过滤，输入停止 220 ms 后发起请求）
- 每页显示 50 首，底部「加载更多」追加下一页；列表区域固定高度可滚动
- 切歌时只切换高亮行和「正在播放」徽标，不重建 DOM，滚动位置不跳变；展开时会自动滚动到当前曲目
- 曲目按名称排序显示；当前播放索引高亮

### 上传音乐到 U 盘卡片
- 点击 **选择音乐文件（MP3 / FLAC）** 打开系统文件选择器（支持多选），或直接将文件拖入虚线区域
- 上传队列逐条串行发送：等待 / 上传中（进度百分比）/ 完成 / 失败原因 / 已取消
- 上传中可点击 **取消**（中止请求，服务端会清理临时文件）
- 卡片右上角显示 U 盘剩余空间（上传中会反映服务端实时接收进度，空闲时每 3 秒刷新一次）
- 单文件最大 200 MB；同名文件不覆盖，自动命名为 `原名 (1).mp3` 等形式
- 上传完成后曲库自动刷新；新歌在当前曲目播完后进入随机播放

### Wi-Fi 热点与强制门户
- 热点常开：SSID **`ESP32-S31-Music`**，开放（无密码），信道 11 / 20 MHz，最多 4 个客户端，网关/AP IP `192.168.5.1`
- 客户端关联后由开发板 DHCP 分配 `192.168.5.x`；所有 DNS 查询均应答为 `192.168.5.1`，80 端口对未知路径返回 302 重定向到 `http://192.168.5.1/`，并通告 DHCP option 114（Captive Portal URI），手机/电脑通常会弹出登录门户页
- 页面不提供查看或修改热点 SSID / 密码的入口（固定开放热点）
- 共存提示：Wi-Fi 客户端关联期间 A2DP 媒体流自动暂停，蓝牙 ACL 连接、配对和音响保持不断开；最后一个客户端离开约 1 秒后自动恢复播放（见[已知限制](#已知限制)）
- Wi-Fi 上传采用更保守限速（播放中约 160 KB/s，未播放约 800 KB/s）；以太网不受影响

### 底部播放栏
- 当前曲名、播放状态（空闲/加载中/播放中/已暂停/已停止/错误）
- 进度条与已播放/总时长（按已解码帧数估算）

---

## 音乐格式与音质说明

### 支持的音频格式

| 格式 | 说明 |
|---|---|
| MP3（`.mp3`） | 由 minimp3 解码，支持 MPEG Layer III 常见采样率/码率；不扫描整文件 VBR 索引，首帧即播 |
| FLAC（`.flac`） | 由 dr_flac 解码，**仅原生 FLAC**（不支持 Ogg 封装的 FLAC）；1–2 声道，8–96 kHz，16/24 bit（24 bit 转 16 bit 输出） |
| 声道 | 单声道会复制为双声道输出 |
| 文件位置 | 仅 U 盘**根目录**（子目录不扫描） |

### 播放管线

```
MP3 / FLAC 文件（/usb）
   │  流式解码（minimp3 / dr_flac，按帧读取）
   ▼
PCM 16-bit 立体声（源采样率 s_src_rate）
   │  源采样率 == 协商采样率：bit-exact 直通
   │  否则：16-tap / 512-phase Blackman 窗 sinc 多相 FIR 重采样（Q14，相位间线性插值）
   ▼
PSRAM 环形缓冲（65536 帧 ≈ 1.49 s）
   │  A2DP Source 数据回调按 SBC 节拍取数（预填充 22050 帧 ≈ 0.5 s 后启动）
   ▼
Bluedroid A2DP Source（SBC 编码）── 蓝牙 ──▶ 蓝牙音响
```

- 环形缓冲欠载时对输出采样做平滑衰减（避免爆音），并累加 `underflows` 计数；切歌瞬间可能出现少量欠载帧（≈几千帧以内），属正常预填充耗时。
- 曲目切换不会断开 A2DP 流；播放到文件 EOF 后会等待环形缓冲排空再切下一首，避免尾部被截断。

### SBC 协商策略

连接时固件根据音响通告的 A2DP Sink 能力，按以下优先级从高到低枚举首选配置，选取第一个被音响接受并下发的组合：

1. **采样率**：`44.1 kHz` → `48 kHz` → `32 kHz` → `16 kHz`（优先 44.1 kHz，与 MP3 音源一致，无需重采样）
2. **声道模式**：`JointStereo` → `Stereo` → `DualChannel` → `Mono`
3. **块长**：`16` → `12` → `8` → `4`
4. **子带数**：`8` → `4`
5. **比特分配方式**：`Loudness` → `SNR`
6. **Bitpool 范围**：使用音箱自身通告的 `min..max`，上限为 SBC A2DP 规范值（立体声 44.1/48 kHz 为 53，单声道为 35），最低不小于 2

若没有任何组合匹配音箱能力，则退回协议栈默认配置（44.1 kHz 立体声）。

**实测示例（HK Aura Studio 3）**：协商结果为 `44100 Hz / JointStereo / 16 blocks / 8 subbands / Loudness / bitpool 2..53`。蓝牙协议栈的 SBC 编码器按默认目标码率 328 kbps 反算，在 44.1 kHz 立体声下实际使用 `bitpool = 53`（每帧约 119 字节、23.2 ms、约 325 kbps）。

### 音质定位

- 当前输出属于 **SBC 有损编码的最高一档配置**（44.1 kHz / 立体声 / bitpool 53），**达不到 CD 级无损标准**（CD 为 1411 kbps 无损，SBC 约 325 kbps 有损）。
- 且 U 盘中的 MP3 本身已经过一次有损压缩，再经 SBC 编码属于二次有损；音乐细节与高频延伸不如无损音源 + 无损传输。
- 对于日常流行音乐听感够用；若需要接近 CD 级体验，需要无损音源并改用无损传输链路（如支持 LDAC/aptX Lossless 的编码与支持该编码的音响，或改用有线 DAC 输出）。

---

## HTTP API

所有接口均为 JSON 响应（正文 UTF-8），当前为局域网直连场景，未做鉴权。

### 服务端口

| 端口 | 用途 |
|---|---|
| `80` | 门户页面 + 控制面 REST API（`/api/*`）；以太网 `192.168.4.1` 与 Wi-Fi 热点 `192.168.5.1` 共用 |
| `8081` | 专用上传服务（`/upload`）；以太网 `192.168.4.1:8081` 与 Wi-Fi 热点 `192.168.5.1:8081` 均可访问 |

### 端口 80 接口一览

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 返回门户页面（`index.html`，`Cache-Control: no-cache`） |
| GET | `/api/status` | 返回精简状态（不含曲目数组，约 1 KB 级别） |
| GET | `/api/songs` | 分页/搜索曲库：`?offset=0&limit=50&q=<URL 编码>` |
| POST | `/api/scan` | 开始扫描附近蓝牙设备（异步，立即返回 `{"ok":true}`） |
| POST | `/api/connect` | 请求体 `{"addr":"AA:BB:CC:DD:EE:FF","name":"设备名"}`，发起蓝牙连接 |
| POST | `/api/disconnect` | 断开当前蓝牙连接 |
| POST | `/api/default_device` | 请求体 `{"addr":"...","name":"..."}`，保存默认设备（NVS） |
| POST | `/api/rescan` | 请求体 `{}`，刷新 U 盘曲库（不中断当前播放） |
| POST | `/api/volume` | 请求体 `{"volume":0..127}`，设置 AVRCP 绝对音量（越界会被截断到 0/127） |

POST 接口统一使用 `Content-Type: application/json`；成功通常返回 `{"ok":true}`，参数错误返回 `{"ok":false,"error":"..."}`。

### `GET /api/status` 字段

| 分组 | 字段 | 说明 |
|---|---|---|
| 网络 | `ip`、`eth_link` | 本机以太网 IP；以太网链路是否连通 |
| 网络（Wi-Fi 热点） | `wifi_ap_active`、`wifi_ip`、`wifi_clients` | 热点是否已启动；热点 IP（`192.168.5.1`）；当前关联的 Wi-Fi 客户端数量（>0 时 A2DP 音频流自动暂停） |
| U 盘 | `usb_mounted` | U 盘是否已挂载 |
| 蓝牙 | `bt_state`、`bt_state_text` | 0 待初始化 / 1 扫描中 / 2 就绪 / 3 连接中 / 4 已连接 / 5 断开中 |
| 蓝牙 | `bt_connected`、`media_started` | A2DP 是否已连接 / 媒体流是否已启动 |
| 蓝牙 | `peer_name`、`peer_addr` | 当前对端设备（连接中/已连接时） |
| 蓝牙 | `ssp_code`、`ssp_code_valid` | SSP 配对码及是否有效 |
| 蓝牙 | `bt_error` | 最近一次错误描述 |
| 蓝牙 | `default_addr`、`default_name` | 默认设备（已设置时） |
| 蓝牙 | `codec`、`a2d_rate`、`a2d_channels` | 当前编解码器（固定 `SBC`）、协商采样率、声道数 |
| 蓝牙 | `sbc_mode`、`sbc_block_len`、`sbc_subbands`、`sbc_alloc` | 协商的声道模式、块长、子带数、分配方式 |
| 蓝牙 | `sbc_bitpool_min`、`sbc_bitpool_max` | 协商的 bitpool 范围 |
| 蓝牙 | `pcm_rate`、`pcm_channels` | A2DP 协商的 PCM 输出格式（驱动 `mp3_player` 重采样；未连接时默认为 `44100/2`；板载扬声器路径内部始终使用 `44100/1`） |
| 蓝牙 | `devices[]` | 扫描结果：`{addr, name, rssi, audio}` |
| 蓝牙 | `paired[]` | 已配对设备：`{addr, name}`（最多 8 个） |
| 播放 | `player_state`、`player_state_text` | 0 空闲 / 1 加载中 / 2 播放中 / 3 已暂停 / 4 已停止 / 5 错误 |
| 播放 | `spk_ready`、`spk_active` | 板载扬声器是否初始化成功（检测到 ES8311）/ 当前是否正在通过板载扬声器输出 |
| 播放 | `current_song`、`current_song_name` | 当前曲目在曲库中的索引（无则 -1）与文件名 |
| 播放 | `elapsed_sec`、`duration_sec`、`underflows` | 已播放秒数（按已解码帧数估算）、总时长（FLAC 取头部总帧数，MP3 按文件大小与首帧码率估算）、欠载帧数 |
| 曲库 | `song_count`、`lib_ver` | 曲目总数；曲库版本号（曲库变化即递增，页面据此重新拉取） |
| 上传 | `uploading`、`upload_name`、`upload_total`、`upload_received` | 是否有上传进行中及进度 |
| 存储 | `usb_free_bytes`、`usb_total_bytes` | U 盘剩余/总容量（字节） |
| 内存诊断 | `int_free`、`int_largest`、`int_min`、`psram_free` | 内部 RAM 当前空闲 / 最大连续块 / 历史最低空闲 / PSRAM 空闲（字节），用于排查并发内存压力 |

`/api/status` 不再包含曲目明细，曲目列表通过 `/api/songs` 按需分页获取，避免大曲库时轮询负载过高。

### `GET /api/songs`

查询参数：

| 参数 | 默认 | 说明 |
|---|---|---|
| `offset` | `0` | 起始偏移（负数按 0 处理） |
| `limit` | `50` | 每页条数，范围 1..200（超过 200 截断为 200） |
| `q` | 空 | 按歌名过滤（URL 编码，解码后按 ASCII 大小写不敏感子串匹配；中文按 UTF-8 字节匹配） |

响应示例：

```json
{
  "lib_ver": 3,
  "song_count": 64,
  "query": "董",
  "total": 1,
  "offset": 0,
  "limit": 50,
  "songs": [
    {"index": 12, "name": "董小姐.mp3", "size": 5432474}
  ]
}
```

`index` 为曲目在完整曲库中的真实索引，与 `/api/status.current_song` 对应。

### 上传接口（端口 8081）

```
PUT /upload?name=<URL 编码文件名>&size=<字节数>
Content-Type: application/octet-stream
Content-Length: <字节数>

<文件原始字节>
```

- 同时支持 `POST` 方法上传；支持 `OPTIONS` 预检（CORS：`Access-Control-Allow-Origin: *`）。
- `size` 必须与请求体实际长度一致（`Content-Length`）；`name` 需要 URL 编码（浏览器端用 `encodeURIComponent`）。
- 成功响应：

```json
{"ok":true,"name":"歌名.mp3","size":1234567,"free_bytes":15000000000}
```

- 失败响应统一为 `{"ok":false,"error":"中文原因"}`：

| HTTP 状态 | 触发条件 |
|---|---|
| `400 Bad Request` | 缺少文件名 / URL 编码无效 / 文件名非法（含斜杠、冒号、星号、问号、双引号、尖括号、竖线等字符，或含控制字符、首尾空格/点）/ 非 `.mp3`/`.flac` / 文件名超过 120 字节 / 空文件 / 大小与请求不一致 / 文件头不是有效 MP3 或 FLAC / 连接中断未传完 |
| `408 Request Timeout` | 客户端超过 15 秒没有发送新的数据（连接停滞），服务端中止上传并清理临时文件 |
| `405 Method Not Allowed` | 非 PUT/POST/OPTIONS |
| `409 Conflict` | 同名文件过多（序号尝试到 999 仍冲突） |
| `413 Payload Too Large` | 文件超过 200 MB |
| `500 Internal Server Error` | 读取 U 盘空间失败 / 无法创建文件（如写保护） / 重命名失败 |
| `503 Service Unavailable` | U 盘未挂载 / U 盘正在移除 / 上传被拔盘中断 |
| `507 Insufficient Storage` | 剩余空间不足（文件大小 + 1 MB 预留） |

> 服务端为单 httpd 任务顺序处理请求，同一时刻只有一个上传在执行，新的上传请求会排队等待。

### 调用示例

```bash
# 查看状态
curl --noproxy '*' http://192.168.4.1/api/status

# 分页/搜索曲库
curl --noproxy '*' "http://192.168.4.1/api/songs?offset=0&limit=50&q=flac"

# 扫描/连接/断开
curl --noproxy '*' -X POST -H "Content-Type: application/json" -d '{}' http://192.168.4.1/api/scan
curl --noproxy '*' -X POST -H "Content-Type: application/json" \
  -d '{"addr":"AA:BB:CC:DD:EE:FF","name":"My Speaker"}' http://192.168.4.1/api/connect
curl --noproxy '*' -X POST -H "Content-Type: application/json" -d '{}' http://192.168.4.1/api/disconnect

# 刷新曲库
curl --noproxy '*' -X POST -H "Content-Type: application/json" -d '{}' http://192.168.4.1/api/rescan

# 上传文件（端口 8081，文件名需 URL 编码，可用 Python 生成）
curl --noproxy '*' -X PUT --data-binary @song.mp3 \
  "http://192.168.4.1:8081/upload?name=song.mp3&size=$(stat -c%s song.mp3)"

# 通过 Wi-Fi 热点访问（电脑/手机连接 ESP32-S31-Music 后）
curl --noproxy '*' http://192.168.5.1/api/status
curl --noproxy '*' -X PUT --data-binary @song.mp3 \
  "http://192.168.5.1:8081/upload?name=song.mp3&size=$(stat -c%s song.mp3)"
```

---

## 配置与可调参数

### 关键 sdkconfig 配置（`sdkconfig.defaults`）

| 配置 | 作用 |
|---|---|
| `CONFIG_IDF_TARGET="esp32s31"`、`CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` | 目标芯片与 Flash 容量（16 MB） |
| `CONFIG_SPIRAM=y` | 启用 16 MB PSRAM（解码器状态、环形缓冲、状态 JSON 缓冲、路径缓冲等） |
| `CONFIG_BT_ENABLED=y`、`CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY=y` | 经典蓝牙 BR/EDR 模式（非 BLE-only） |
| `CONFIG_BT_BLUEDROID_ENABLED=y`、`CONFIG_BT_CLASSIC_ENABLED=y`、`CONFIG_BT_A2DP_ENABLE=y`、`CONFIG_BT_SMP_ENABLE=y` | Bluedroid 经典蓝牙 A2DP Source 与配对支撑 |
| `CONFIG_BT_BLE_ENABLED=n`、`CONFIG_BT_SPP_ENABLED=n` | 关闭不需要的 BLE/SPP，减少资源占用 |
| `CONFIG_HTTPD_MAX_REQ_HDR_LEN=2048`、`CONFIG_HTTPD_MAX_URI_LEN=1024` | 长文件名查询参数支持 |
| `CONFIG_LWIP_MAX_SOCKETS=20` | 两个 HTTP 服务、DNS 劫持与门户探测的并发 socket 余量 |
| `CONFIG_ETH_ENABLED=y`、`CONFIG_ETH_EMAC_RGMII_TX_CLK_SRC_APLL=y` | 以太网 EMAC；**RGMII 时钟必须选 APLL**（PSRAM 启用后 MPLL 锁 400 MHz 无法产生 125 MHz RGMII TX 时钟） |
| `CONFIG_ESP_COEX_ENABLED=y`、`CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y`、`CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_1=y` | 蓝牙/Wi-Fi 软件共存；Wi-Fi 任务固定 Core 1，经典蓝牙/Bluedroid 在 Core 0 |
| `CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y` | USB Host DMA 缓冲放 PSRAM，避免 Wi-Fi + A2DP + MSC 并发时内部 RAM 不足 |
| `CONFIG_FATFS_LFN_HEAP=y`、`CONFIG_FATFS_API_ENCODING_UTF_8=y` | 中文长文件名支持 |

> 以上为最小关键集；完整生效配置在 `sdkconfig` 中（已随仓库提交）。修改配置可使用 `idf.py menuconfig`，或修改 `sdkconfig.defaults` 后删除 `sdkconfig` 重新 `set-target` 生成。

### 分区表（`partitions.csv`）

| 分区 | 类型 | 偏移 | 大小 | 说明 |
|---|---|---|---|---|
| `nvs` | data/nvs | `0x9000` | `0x6000`（24 KB） | 蓝牙名称缓存、默认设备 |
| `phy_init` | data/phy | `0xF000` | `0x1000`（4 KB） | PHY 初始化数据 |
| `factory` | app/factory | `0x10000` | `0x1D0000`（≈ 1.81 MB） | 固件应用（MP3 不再嵌入 Flash） |

### 代码内可调常量

| 常量 | 位置 | 当前值 | 说明 |
|---|---|---|---|
| `MAX_SONGS` | `main/app_state.h` | 64 | 最大曲目数量；增大需同步考虑 `songs[]` 占用的静态内存与状态/曲库 JSON 缓冲 |
| `MAX_BT_DEVICES` | `main/app_state.h` | 20 | 单次扫描最多保留的设备数 |
| `APP_NAME_MAX` / `APP_PATH_MAX` | `main/app_state.h` | 128 / 256 | 文件名/完整路径最大长度 |
| `BT_PAIRED_MAX` | `main/bt_a2dp.h` | 8 | 已配对设备展示上限 |
| `RING_FRAMES` | `main/mp3_player.c` | 65536 | PCM 环形缓冲帧数（44.1 kHz 约 1.49 s） |
| `PREFILL_FRAMES` | `main/mp3_player.c` | 22050 | 启动播放前预填充帧数（约 0.5 s） |
| `RS_TAPS` / `RS_PHASES` | `main/mp3_player.c` | 16 / 512 | FIR 重采样抽头数与多相相位数 |
| `CONNECT_TIMEOUT_US` | `main/bt_a2dp.c` | 25 s | 蓝牙连接超时自动复位 |
| 默认设备重连周期 | `bt_auto_connect_task` | 5 s | 未连接默认设备时每 5 秒尝试一次 |
| `UPLOAD_PORT` | `main/upload_server.c` | 8081 | 上传服务端口 |
| `UPLOAD_MAX_BYTES` | `main/upload_server.c` | 200 MB | 单文件上限 |
| `UPLOAD_CHUNK` | `main/upload_server.c` | 8192 | 收发缓冲块大小 |
| `UPLOAD_FREE_RESERVE` | `main/upload_server.c` | 1 MB | 剩余空间安全余量 |
| `UPLOAD_ETH_PLAY_KBPS` | `main/upload_server.c` | 530 | 以太网播放中上传限速（KB/s）；未播放不限速 |
| `UPLOAD_WIFI_PLAY_KBPS` / `UPLOAD_WIFI_IDLE_KBPS` | `main/upload_server.c` | 160 / 800 | Wi-Fi 热点上传限速（KB/s）：播放中更保守 / 空闲 |
| `UPLOAD_IDLE_TIMEOUT_MS` | `main/upload_server.c` | 15000 ms | 上传无新数据超时，超时后清理临时文件并返回 408 |
| `UPLOAD_MAX_NAME` | `main/upload_server.c` | 120 字节 | 上传文件名长度上限（约 40 个汉字） |
| `UPLOAD_PROBE_DELAY_MS` | `main/upload_server.c` | 3000 ms | 空闲时剩余空间探测周期 |
| `WIFI_AP_SSID` | `main/wifi_portal.c` | `ESP32-S31-Music` | 热点名称（固定，开放无密码） |
| `WIFI_AP_CHANNEL` / `WIFI_AP_MAX_CONN` | `main/wifi_portal.c` | 11 / 4 | 热点固定信道 / 最大客户端数 |
| `WIFI_AP_IP_STR` | `main/wifi_portal.c` | `192.168.5.1` | 热点网段 `192.168.5.1/24`（独立于以太网 `192.168.4.1/24`） |
| `DNS_TTL_SECONDS` | `main/wifi_portal.c` | 60 | DNS 劫持应答 TTL |
| `WIFI_PORTAL_IDLE_MS` | `main/bt_a2dp.c` | 1000 ms | 最后一个 Wi-Fi 客户端离开后的 A2DP 恢复宽限期 |
| `SPK_DAC_VOLUME_REG` | `main/spk_out.c` | `0xA0` | ES8311 DAC 音量寄存器（0x32，每级 0.5 dB，`0xA0` 约 -15.5 dB） |
| `SPK_CHUNK_FRAMES` | `main/spk_out.c` | 512 | 板载扬声器每次读取/写入 I2S 的采样帧数（约 11.6 ms） |
| `SPK_I2C_*` / `SPK_I2S_*` / `SPK_PA_CTRL_GPIO` | `main/spk_out.c` | 50/51, 52/53/55/56, 57 | 板载 ES8311 与 NS4150B 引脚（见板载扬声器回落说明） |
| `SONG_PAGE`（前端） | `main/portal/index.html` | 50 | 曲库每页条数 |
| `SONGS_PAGE_DEFAULT` / `SONGS_PAGE_MAX` | `main/eth_portal.c` | 50 / 200 | `/api/songs` 默认与最大分页 |
| `SCAN_WAIT_MS`（前端） | `main/portal/index.html` | 14000 ms | 扫描期间暂停轮询的等待时间 |

### NVS 存储

| 命名空间 | 键 | 内容 |
|---|---|---|
| `bt_names` | 去掉冒号的 12 位小写 MAC（如 `aabbccddeeff`） | 设备友好名称（字符串） |
| `bt_default` | `addr`、`name` | 默认蓝牙音响地址与名称（字符串） |

擦除 NVS（恢复出厂配对状态）可执行 `idf.py -p COM3 erase-flash` 后重新烧录，或在 `menuconfig`/esptool 中单独擦除 `0x9000` 起始的 NVS 分区。

---

## 日志与调试

- 串口日志波特率：**115200**（8N1）
- 查看日志：`idf.py -p COM3 monitor`，退出的快捷键是 `Ctrl+]`
- 常用日志 TAG：
  - `APP_MAIN`：启动流程完成提示
  - `bt_a2dp` / `AVRCP_CT`：扫描、配对、连接、协商（`Set SBC pref`、`Negotiated SBC: ...`）、音量；Wi-Fi 客户端活动触发的共存让出（`Wi-Fi portal busy -> suspend A2DP`、`Wi-Fi portal idle -> resume A2DP`）
  - `mp3_player`：曲库扫描（`Found N audio song(s)`）、播放（`Playing '...'`）、重采样（`Resampler: ...`）、切歌、蓝牙/板载扬声器切换
  - `SPK_OUT`：ES8311 探测与芯片 ID、`Onboard speaker active` / `muted / PA off`、I2S 写入失败告警
  - `USB_DRIVE`：U 盘挂载/卸载与文件系统诊断（MBR/GPT/exFAT 提示）
  - `UPLOAD`：上传开始/成功/失败、慢块与超时（`Upload start`、`Uploaded`、`Upload stalled`、`Upload timed out`）、空间信息
  - `WIFI_AP`：热点启动、Wi-Fi 客户端加入/离开（含 `reason`）、DNS 劫持与 HTTP 门户
  - `ETH_PORTAL`：以太网初始化、静态 IP
- 日志中的协商结果示例：

```
I (xxxx) bt_a2dp: Negotiated SBC: 44100 Hz, JointStereo (2 ch), 16 blocks, 8 subbands, bitpool 2..53, Loudness alloc
```

- 诊断播放稳定性可关注 `/api/status` 的 `underflows`：正常播放时应保持很小（0 或仅切歌瞬间个位数/千级帧）。

---

## 常见问题排查

### 1. 浏览器打不开 `http://192.168.4.1`
- 确认网线已插好（网页顶部「以太网」状态、板载网口灯）。
- 确认电脑以太网口 IP 为 `192.168.4.100`、掩码 `255.255.255.0`（`ipconfig` 查看），浏览器关闭代理或把 `192.168.4.*` 加入绕过。
- 确认使用的网卡是当前生效的连接（笔记本可能同时有 Wi-Fi，访问 `192.168.4.1` 不要被默认路由/代理劫持）。

### 2. 扫描不到蓝牙音响 / 连接一直失败
- 确认音响已开机并进入蓝牙配对模式（指示灯快闪），靠近开发板。
- 扫描耗时约 12 秒，期间开发板的 2.4G 射频被 Inquiry 占用，网页状态更新会暂时变慢，属正常现象。
- 连接超时 25 秒会自动回到「就绪」；若反复失败，尝试断开后重新扫描，或重启开发板。
- 首次配对时若音响要求确认配对码，请在音响端确认；网页也会显示 6 位配对码（固件自动确认）。

### 3. 蓝牙连上后随机播放不开始
- 确认 U 盘已挂载（网页顶部「U盘 已挂载」）且根目录有 `.mp3` / `.flac`。
- 检查日志 `Found N audio song(s)` 是否大于 0；若为 0，确认文件在根目录且扩展名正确。
- 曲目超过 64 首时只加载前 64 首。

### 4. U 盘挂载失败
- 串口日志 `USB_DRIVE` 会给出原因：
  - `Drive uses a GPT partition table...` → 需要把 U 盘重新分区为 **MBR**，再格式化为 FAT32/FAT16。
  - `EXFAT/NTFS -> reformat as FAT32` → 文件系统不支持。
  - `Mounting USB drive at /usb failed` → 检查是否写保护、分区是否损坏。
- 只支持一个 U 盘；如需更换，先拔出旧盘再插入新盘。
- U 盘最好为 FAT32（Windows 格式化时分区方案选 MBR）。

### 5. 网页上传失败
| 现象 | 处理 |
|---|---|
| 提示「U 盘未挂载」 | 插入可用的 MBR+FAT32 U 盘，等待挂载完成 |
| 提示「U 盘剩余空间不足」 | 清理 U 盘空间；上传要求至少剩余文件大小 + 1 MB |
| 提示「仅支持 .mp3 / .flac 文件」或「文件名不合法」 | 仅支持这两类格式；文件名不能含斜杠、反斜杠、冒号、星号、问号、引号、尖括号、竖线和控制字符，不能以点开头或以空格/点结尾，最长 120 字节 |
| 提示「文件头无效」/「不是有效的音频文件」 | 文件本身不是合法 MP3/FLAC 或已损坏 |
| 上传停在进度条不动 | 检查网络；若浏览器/系统有代理，请将 `192.168.4.*`（热点为 `192.168.5.*`）加入代理绕过（上传走 8081 端口）；确认 U 盘中途未被拔出。若客户端 15 秒没有任何数据，服务端会自动中止并清理临时文件（返回 408），重新上传即可 |
| 上传速度慢 | 以太网播放中限速约 530 KB/s；Wi-Fi 热点播放中约 160 KB/s（空闲约 800 KB/s），未连接蓝牙/未播放时更快 |
| Wi-Fi 上传时音乐暂停 | 正常现象：Wi-Fi 客户端在线期间 A2DP 主动暂停让出 2.4G 空口，所有 Wi-Fi 客户端断开约 1 秒后自动恢复，蓝牙连接保持 |
| 上传成功但曲库未出现新歌 | 网页会自动刷新曲库；若仍不显示，等待当前曲目播完或查看 `lib_ver` 是否变化；也可以强制刷新页面（Ctrl+F5） |

### 6. 播放有卡顿 / 破音
- 查看 `underflows` 是否持续增长；若因 U 盘读写慢导致，可尝试更换速度更快的 U 盘。
- 播放中通过网页上传大文件会与解码共用 USB/FatFS，正常现象是上传限速后不破音；如仍有欠载可减小并发上传（队列本身串行）。
- 44.1 kHz MP3/FLAC 直接输出；非 44.1 kHz 会经过 FIR 重采样，属于 CPU 正常开销。

### 7. 编译 / 烧录问题
- 编译需要 ESP-IDF v6.1.1 并已支持 `esp32s31`；若 `sdkconfig` 与本地 IDF 版本不匹配，可先备份 `sdkconfig`，删除后执行 `idf.py set-target esp32s31` 并按 `sdkconfig.defaults` 重新生成配置。
- 应用分区只有 `0x1D0000` 字节，新增较大功能时关注 `idf.py size` 与烧录镜像大小；超出会编译报错。
- 串口连接失败请确认端口号（设备管理器）、关闭其他占用串口的监视器。
- Windows 上修改串口烧录参数时，注意 esp32s31 使用 `--no-stub`。

### 8. 蓝牙音频协商结果异常（不是 44.1 kHz / JointStereo）
- 固件优先按 44.1 kHz → 48 kHz → 32 kHz → 16 kHz 枚举；若拿到非 44.1 kHz，说明音响仅通告/接受了其他采样率，此时 `mp3_player` 会自动按协商采样率重采样。
- 页面显示的 SBC 参数直接来自 `ESP_A2D_AUDIO_CFG_EVT` 回调的协商结果，以页面为准。

### 9. Wi-Fi 热点 / 强制门户问题
| 现象 | 处理 |
|---|---|
| 搜索不到或连接热点失败 | 热点始终开启，固定信道 11 / 20 MHz；A2DP 正在播放时热点信标/关联帧会与蓝牙流竞争，首次关联可能需要重试一两次（连接成功后音频会自动暂停让出空口，页面 `wifi_clients` 变为 1）；若长时间无法关联，可断开蓝牙后重试或靠近开发板 |
| 连接后没有自动弹出登录门户 | 手动打开浏览器访问 `http://192.168.5.1`；Windows 提示「无 Internet」属正常（热点不转发外网）；若开启系统代理/VPN/私人 DNS 可能影响跳转，请关闭后重试 |
| 连接热点后音乐暂停了 | 预期行为：Wi-Fi 客户端在线期间 A2DP 媒体流自动暂停（蓝牙连接/配对/音响保持不断开），所有 Wi-Fi 客户端离开约 1 秒后自动恢复播放 |
| 热点名称或密码能否修改 | 热点固定为开放热点 `ESP32-S31-Music`（无密码），页面不提供查看/修改入口 |
| 热点能上网吗 | 不能，热点仅用于访问本机门户/上传服务，不提供路由转发 |

---

## 已知限制

- **板载扬声器限制**：仅 Function-CoreBoard-1 的 ES8311 + NS4150B 路径可用（使用开发板自带 1.25 mm 扬声器接口，建议接 4 Ω 3 W 及以下扬声器，默认 DAC 音量约 -15.5 dB 可改 `SPK_DAC_VOLUME_REG`）；输出为 44.1 kHz 单声道（立体声左右混为单声道），音质低于蓝牙 SBC 立体声；蓝牙已连接时音频始终优先走蓝牙（即使因 Wi-Fi 让出而暂停 A2DP 也不会改用板载扬声器，需要板载出声请先断开蓝牙）；若 ES8311 未在 I2C 上应答则自动禁用板载输出并打警告日志。
- **Wi-Fi 热点与蓝牙共存限制（重要）**：热点常开且独立于蓝牙连接状态，但 esp32s31 的 2.4 GHz 射频由蓝牙与 Wi-Fi 共享；实测 A2DP 持续发送音频时 SoftAP 丢包严重。因此**只要有 Wi-Fi 客户端处于关联状态（含手机/电脑在后台保持连接），A2DP 音频流会被自动暂停**，直到所有 Wi-Fi 客户端离开约 1 秒后才恢复播放。暂停期间蓝牙 ACL 连接、配对信息和音响连接保持不断开（不会掉线），但音乐会停；如果希望持续听歌，请断开连接热点的设备。
- **Wi-Fi 热点能力限制**：单开放热点（无密码、无鉴权），SSID 固定 `ESP32-S31-Music`、信道固定 11 / HT20、最多 4 个客户端、DHCP 固定 `192.168.5.0/24`，页面不支持修改热点配置；仅提供本地门户与上传，不转发外网。
- **U 盘限制**：仅支持 MBR + FAT32/FAT16；不支持 exFAT / NTFS / GPT；同时只能挂载一个 U 盘；仅扫描根目录、不递归子目录。
- **曲库容量**：最多 64 首（`MAX_SONGS`）；曲目列表存在内部 RAM 静态结构中。
- **音频格式限制**：蓝牙仅支持 SBC 编码；FLAC 仅支持原生 FLAC（不支持 Ogg FLAC）；FLAC 24-bit 输出会转为 16-bit；最高支持 96 kHz 输入（经重采样）。
- **音质**：SBC 有损编码且 MP3 音源本身有损，达不到 CD 级无损标准。
- **上传**：单文件最大 200 MB；不支持断点续传（中断后临时文件被删除需重传）；同一时间只处理一个上传；无鉴权；重名自动加序号不支持选择覆盖；连接中断或 15 秒无新数据会自动取消上传并清理临时文件；Wi-Fi 上传限速更低（播放中约 160 KB/s，空闲约 800 KB/s）。
- **删除功能**：网页不提供删除 U 盘曲目的能力，请拔下 U 盘在电脑上管理文件。
- **播放控制**：网页不提供上一首/下一首/暂停/播放按钮（固件内置的播放器命令接口存在，但页面仅展示状态）；不支持从网页点选曲目播放，播放顺序由随机洗牌决定；无 AVRCP 遥控器（音响侧）播放控制实现，仅支持音量。
- **多客户端**：状态轮询与曲库分页按单个浏览器页面设计，未做多客户端权限区分；Wi-Fi 热点最多同时接入 4 个客户端。
- **安全**：以太网与 Wi-Fi 均无登录鉴权，热点为开放网络，附近设备均可连接访问门户与上传接口；仅适用于可信环境，不要将网口接入公共网络。
- **断电 / 拔盘保护**：上传中断电可能残留 `/usb/.upload.tmp`（不影响曲库扫描，下次上传会覆盖）；异常断连/超时会自动清理该临时文件；建议上传完成后再断电。

---

## 第三方组件与许可

| 组件 | 来源 | 许可 |
|---|---|---|
| ESP-IDF v6.1.1 | Espressif Systems | Apache-2.0 |
| `espressif/usb_host_msc` 1.3.1（含 `espressif/usb` 1.7.0 依赖） | Espressif Component Registry | Apache-2.0 |
| minimp3（`main/minimp3/`） | lieff/minimp3 | CC0 1.0（公有领域） |
| dr_flac（`main/dr_flac.h`） | mackron/dr_libs | Public Domain（Unlicense-style）或 MIT-0，二选一 |

---

*最后更新：2026-12-26*
