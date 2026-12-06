# HiYaKa V3 Bring Up 公开固件快照

| 项目 | 版本 |
| --- | --- |
| 日期 | 2026-12-06 |
| 开发来源 | `njueeRay/hi-yaka-firmware` 的 `bringup/yaka-v3` |
| 来源提交 | `7b6d0a9b30e3bec977170eb26b0292b8f525fa24` |
| 工程预发布 | [HiYaKa V3 Bring Up v1.0.0-rc.1](https://github.com/njueeRay/hi-yaka-firmware/releases/tag/hi-yaka-v3-v1.0.0-rc.1) |
| 上游小智基线 | `78/xiaozhi-esp32` 的 `v2.5.2`，`49b4380b3faa0ceadd28a3e78aaf0f311c46c57e` |
| 工具链 | ESP-IDF 6.1，提交 `fff9895c82d`，构建时应用证书包修复 |
| 目标 | `chatchat/hi-yaka` / `hi-yaka-v3`，ESP32-C6、16 MiB Flash、中文、WakeNet9s「你好小智」 |
| 证据范围 | 软件与制品为 L0。来源固件已在 V3 样机完成部分 L2 功能验证 |

V3 包含横屏应用首页、小智原生会话、TF 音乐与录音回放、NFC、姿态和灯振预设。试听音频由项目数字合成。NFC 支持 Classic 1K 出厂白卡经确认初始化、写入和读回校验。普通语音打断与自动 OTA 保持关闭。

公开树保留原有 PA 上电保护顺序，先将输出锁存置低再切到输出模式，并继续运行该顺序的测试。公开源码的构建产物与开发仓工程包各有独立校验记录。工程包仅用于新版 V3 的 USB Bring Up 验证。按工程预发布页面获取配套资源和烧录参数。

来源 V3 样机已验证启动、横屏及方向键、正常唤醒和完整语音应答。出厂 Classic 白卡从恢复到产品入口写读的连测、NTAG21x 写入和手机实读模拟标签仍待完成。公开构建与资源门禁见本快照 PR 的检查结果。

公开快照按独立 PR 更新。2026-11-02 的 M2–M5 实板前快照见 [PR #2](https://github.com/ChatChatTech/yaka/pull/2)。
