# ESP32-S3 网页监控台：Zephyr

本分支为 Zephyr v4.5.0 实现，应用版本 0.2.2。硬件为 ESP32-S3-DevKitC-1 N16R8，原生 USB JTAG/Serial 控制台，16 MiB Flash、8 MiB Octal PSRAM。

[项目导航](https://github.com/monkeyrapper/Mytryon_Esp32-S3/tree/main) · [ESP-IDF / FreeRTOS 实现](https://github.com/monkeyrapper/Mytryon_Esp32-S3/tree/esp-idf-freertos)

## 功能与边界

- 热点网页、网页配网、配置保存、重启自动连接和断线重试。
- 系统堆 / 应用 PSRAM 堆监控，采样线程、消息队列和互斥锁。
- 120 条板端历史、CSV 导出、采样控制、PSRAM 申请和读写实验。
- USB Shell 和 24 项真实 TCP / HTTP 回环自检。
- 当前学习阶段未启用管理 key；当前采用 Simple Boot，MCUboot / OTA 是后续阶段。

8 MiB 物理 PSRAM 中配置 7 MiB 外部共享堆，再划出 6 MiB 应用堆。页面的系统堆统计指内核分配池，应用 PSRAM 统计指该应用堆，都不等于全部物理 RAM。

## 固定开发环境

- Zephyr v4.5.0，提交 `41d10b59730406bbab4ca9f1fbbe9e96aafb4966`。
- Zephyr SDK 1.0.1、Python 3.12、west 1.5.0；应用要求 CMake 3.28 以上。
- 目标：`esp32s3_devkitc/esp32s3/procpu`。
- snippets：`espressif-flash-16M` 和 `espressif-psram-8M`。

`west.yml` 固定 Zephyr 版本，并从其清单导入本工程使用的模块。SDK、Python 环境和构建工具按 Zephyr 的安装流程准备。

## 新建工作区

在已安装 west 和 Zephyr SDK 的命令行中逐条执行。以下目录名可按需要调整：

```bat
west init -m https://github.com/monkeyrapper/Mytryon_Esp32-S3.git --mr zephyr zephyr-s3-work
cd zephyr-s3-work
west update
west blobs fetch hal_espressif
west zephyr-export
python -m pip install -r zephyr/scripts/requirements.txt
west build -d build/s3_monitor -b esp32s3_devkitc/esp32s3/procpu -S espressif-flash-16M -S espressif-psram-8M app
west flash -d build/s3_monitor --esp-device COM19 --reset-type watchdog-reset --esp-no-progress
```

`west init` 将此分支放在 `app` 目录，将框架和模块放在工作区的其他目录。已有 Zephyr 工作区时，也可在其工具环境中，把 `west build` 最后的 `app` 替换为本分支工作目录的绝对路径，使用新的 build 目录。

`COM19` 按实际端口替换。从 ESP-IDF 切换到本系统时执行完整 USB 烧录，随后按当前固件重新配网。

## 不使用 .ps1 脚本打开串口

在已安装 pyserial 的 Python 环境中，直接在 CMD 执行：

```bat
python -m serial.tools.list_ports -v
python -m serial.tools.miniterm COM19 115200 --dtr 0 --rts 0
```

按 Enter 后输入开发板命令：

```text
s3 status
s3 wifi
kernel thread stacks
s3 webcheck
```

`s3 wifi` 显示连接状态、保存状态、错误码和当前局域网 IP。`s3 webcheck` 会临时改变采样状态、释放实验缓冲区并运行 24 项接口检查，结束后恢复原采样配置。退出 miniterm 按 **Ctrl + ]**。

## 网页配网

1. 手机连接 `Z-S3-Monitor-XXXX`，默认实验密码 `esp32s3lab`。
2. 浏览器打开完整地址 `http://192.168.4.1/`。该热点提供本地访问，手机提示无互联网时保持连接。
3. 在页面填写自己的 2.4 GHz Wi-Fi 信息。获取 IP 后配置自动保存。
4. 将手机或电脑切换到同一路由器，访问页面显示的局域网地址；地址也可通过 `s3 wifi` 查看。

路由器密码只在网页提交给设备，不写入源码或状态接口。历史和实验缓冲区为易失性 RAM，重启后清空。

## 源码导读

| 文件 | 内容 |
| --- | --- |
| `prj.conf` | 功能裁剪、线程栈、网络和存储配置 |
| `app.overlay` | 原生 USB 控制台 / Shell |
| `src/main.c` | 初始化和 `s3` 命令 |
| `src/monitor.c` | 采样、命令队列、互斥锁、PSRAM 和环形历史 |
| `src/network.c` | AP / STA、DHCP、配网状态机与重连 |
| `src/provision.c` | URL 编码表单解析，可独立进行主机测试 |
| `src/config_store.c` | Settings / NVS 持久化 |
| `src/web.c`、`web/index.html` | HTTP 接口与页面 |
| `src/checks.c` | 板内 TCP / HTTP 自检 |
| `diagnostic.conf`、`tools/diagnose_ap.py` | 即时日志、栈检查及 USB 故障抓取 |

0.2.2 将 Socket 服务线程栈从默认 2400 字节增至 6144 字节，修复真实手机接入时 DHCP 处理导致的栈越界。接入测试测得使用 2612 字节、剩余 3532 字节。STA DHCP 由应用管理，关闭驱动自动 DHCP，保证连接和地址事件的处理顺序一致。

原工程已完成真实热点接入、网页配网、保存后重启自动重连、电脑局域网访问，以及 24 项接口回归。后续稳定性工作包括系统工作队列栈余量、长时运行和多终端并发。本版本实板启动日志存在 ROM SHA 摘要提示，应用可正常启动并通过上述功能检查；后续 MCUboot 阶段需要重新验证启动链。
