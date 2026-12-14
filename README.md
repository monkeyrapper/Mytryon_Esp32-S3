# ESP32-S3 网页监控台：ESP-IDF / FreeRTOS

本分支为 ESP-IDF v6.1.1 提供的 FreeRTOS 实现，应用版本 3.0.0。硬件为 ESP32-S3-DevKitC-1 N16R8：16 MiB Flash、8 MiB Octal PSRAM，使用原生 USB JTAG/Serial 接口。

[项目导航](https://github.com/monkeyrapper/Mytryon_Esp32-S3/tree/main) · [Zephyr 实现](https://github.com/monkeyrapper/Mytryon_Esp32-S3/tree/zephyr)

## 功能

- AP+STA：热点网页配网、路由器配置保存、自动重连，热点保留为本地入口。
- 资源监控：运行时间、片内堆、PSRAM、任务栈余量与采样周期。
- PSRAM 申请 / 释放和读写实验；采样通过任务、队列和互斥锁协作。
- 最近 3600 条采样、64 条事件、内存告警与 CSV 导出。
- 管理密钥控制修改操作；密钥由设备生成并保存在 NVS，USB `key` 命令查看。
- 两个 4 MiB 应用分区，实现浏览器 OTA、首次启动确认和失败回退。

历史和事件保存在 RAM，重启后清空；采样周期、路由器配置和管理密钥保存在 NVS。

## 编译、烧录和串口

先安装并进入 ESP-IDF v6.1.1 工具环境。VS Code 可执行 `ESP-IDF: Open ESP-IDF Terminal`，也可以使用 ESP-IDF 安装器提供的命令行入口。以下命令逐条执行：

```bat
git clone --branch esp-idf-freertos https://github.com/monkeyrapper/Mytryon_Esp32-S3.git
cd Mytryon_Esp32-S3
idf.py set-target esp32s3
idf.py build
idf.py -p COM19 flash monitor
```

`COM19` 是示例，按设备管理器中的实际端口替换。首次运行或从 Zephyr 切换过来时使用完整 USB `flash`，使引导程序、分区表和应用一致。两套系统的分区布局不同，切换后按当前固件重新配网。

`sdkconfig.defaults` 提供 N16R8、USB 控制台、PSRAM、分区和 OTA 回退的初始配置。`sdkconfig` 由 ESP-IDF 本地生成。当前分区布局见 `partitions.csv`。

串口中出现 `s3>` 后可输入：

```text
info
net
key
```

`key` 显示当前设备管理密钥，用于网页修改操作。退出 monitor 按 **Ctrl + ]**；再次烧录前先退出占用该端口的监视器。

## 访问页面

1. 手机连接 `S3-Monitor-XXXX` 热点，默认实验密码为 `esp32s3lab`；后缀由设备 MAC 决定。
2. 在浏览器打开完整地址 `http://192.168.4.1/`。手机提示热点无互联网时保持连接。
3. 把 USB `key` 命令显示的密钥填入“设备管理”，在网页填写 2.4 GHz 路由器信息。
4. 连接成功后，把手机或电脑切到同一路由器，访问页面显示的局域网地址。USB `net` 也可查看该地址。
5. OTA 上传当前工程生成的 `build/sample_project_12_9.bin`。其他系统的应用镜像使用各自的 USB 烧录流程。

## 源码导读

| 文件 | 内容 |
| --- | --- |
| `main/main.c` | 初始化和任务启动 |
| `main/resource_monitor.c` | 周期采样、任务协作和资源统计 |
| `main/memory_lab.c` | PSRAM 实验 |
| `main/network_manager.c` | AP / STA、配网表单、持久化和重连 |
| `main/web_monitor.c`、`main/web/index.html` | HTTP 接口与页面 |
| `main/history_ring.c`、`main/history_store.c` | 环形记录、事件与告警 |
| `main/history_http.c` | 分页历史与 CSV |
| `main/firmware_update.c` | OTA 与启动确认 |
| `main/management.c`、`main/settings.c` | 管理密钥和 NVS 设置 |
| `tools/` | 环形记录、浏览器和实板检查工具 |

原工程已完成实际路由器连接、局域网 OTA、历史覆盖与告警检查。工具中的端口、URL 和浏览器路径按本机环境指定；长时间检查与升级工具会操作开发板，先阅读脚本参数和说明。

框架和工具链单独安装。本分支提交应用源码、配置输入及检查工具；编译产物、串口日志、设备密钥和 Flash / NVS 备份保留在本地。
