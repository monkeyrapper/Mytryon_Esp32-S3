# Mytryon_Esp32-S3

在 ESP32-S3-DevKitC-1 N16R8 上，分别使用 ESP-IDF 提供的 FreeRTOS 和 Zephyr 实现 Wi-Fi 网页监控台。

## 分支导航

| 分支 | 内容 | 工具链 / 系统 | 应用版本 |
| --- | --- | --- | --- |
| `main` | 项目介绍与分支导航 | — | — |
| [esp-idf-freertos](https://github.com/monkeyrapper/Mytryon_Esp32-S3/tree/esp-idf-freertos) | ESP-IDF / FreeRTOS 实现 | ESP-IDF v6.1.1 | 3.0.0 |
| [zephyr](https://github.com/monkeyrapper/Mytryon_Esp32-S3/tree/zephyr) | Zephyr 实现 | Zephyr v4.5.0，Zephyr SDK 1.0.1 | 0.2.2 |

## 两套实现

| 功能 | ESP-IDF / FreeRTOS | Zephyr |
| --- | --- | --- |
| 热点网页、连接路由器 | 已实现 | 已实现 |
| 配置保存与重启自动重连 | 已实现 | 已实现 |
| 系统资源监控、PSRAM 实验 | 已实现 | 已实现 |
| 板端历史 / CSV 导出 | 3600 条历史、64 条事件 | 120 条历史 |
| 管理密钥 | 已实现 | 本学习阶段未启用 |
| OTA | 双分区升级、启动确认与失败回退 | 后续阶段：MCUboot + OTA |

硬件为 16 MiB Flash、8 MiB Octal PSRAM。两套工程共用开发板，分别编译和烧录。应用镜像及分区布局各自独立，切换系统时按对应分支的 README 执行完整 USB 烧录。

## 获取代码

建议给两套工具环境保留各自的工作目录。下面的命令可以在 Windows CMD 中逐条执行：

```bat
git clone --branch esp-idf-freertos https://github.com/monkeyrapper/Mytryon_Esp32-S3.git Mytryon_Esp32-S3-freertos
git clone --branch zephyr https://github.com/monkeyrapper/Mytryon_Esp32-S3.git Mytryon_Esp32-S3-zephyr
```

各分支的仓库根目录就是对应应用工程。框架、SDK、工具链和第三方模块通过各自工具安装；编译输出、板内 Flash / NVS 备份以及本地凭据保留在开发电脑。

## 日常提交

进入对应工程目录后执行：

```bat
git status
git add .
git diff --cached --stat
git commit -m "Describe the change"
git push
```

`git status` 会显示当前分支。首次推送前需要在本机登录拥有仓库写权限的 GitHub 账号。
