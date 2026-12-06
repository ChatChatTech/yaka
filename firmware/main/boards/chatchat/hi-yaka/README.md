# ChatChat HiYaKa 板型

这里维护旧板安全基线、实验室诊断和 HiYaKa V3 首板验收候选。

命名说明：板子的对外名称统一为 HiYaKa，所属组织为 ChatChat；全小写短横线形式用 `hi-yaka`，全大写下划线形式用 `HI_YAKA`。

## 新板首件镜像

`hi-yaka-lab-first-article` 以现有 Lab 功能为基础，仅在实装与本次接口相符的样机使用。2026-12-04 经 EasyEDA Agent `127.0.0.1:60832` 只读核对原理图及 PCB 元件清单。烧录前仍须用本批下单资料和实装确认身份。

- LCD `ZJY-LBS147TC-IG01`，SCLK=GPIO6，MOSI=GPIO7，横屏 320×172。GPIO 诊断路径独立于 TF 的 SPI2。LCD_CS 经 PCA9557 IO6，GPIO21 保留五灯链。IO0 经 R87 外部上拉控制背光。先发首帧再开背光，显示五色和边框。偏移 34、方向与反相均须用四边、颜色和实屏文字确认。
- `NS4150B` 从 `VOUT` 供电，GPIO23 经 `PA_EN` 控制。首次上电及 ROM 下载阶段先确认 CTRL 释放前保持关闭，并查看电流和温度。固件默认保持 PA 低电平；完成供电检查后长按 `ACT_A` 触发一次约 100 ms 的低幅 PCM，启用窗口由定时器兜底。日志中的 DMA 写入成功仍需以实际发声验收。
- PN532 使用板载 I²C `0x24`，工程中 SET0 上拉至 `VREF`、SET1 下拉至 GND、PVDD 来自 `SYS_3V3`。首启日志对五个预期地址分别记录空闲后首试和紧接重试，随后复用现有版本查询和 SAM。短按 `ACT_A` 开始最多 10 秒的寻卡，贴卡以及无卡超时需实测。
- `ACT_B` 复用双麦录音和 TF 写入，`PWR_A` 复用马达和黄灯，短按 `PWR_B` 采集约 5 秒 IMU。其余按键、灯阵、网络、存储、续航与并发状态按现有模块矩阵分阶段记录。

### V3 首板集成候选

`hi-yaka-v3` 使用新版接线、PARLIO 横屏、实体键应用首页、原生小智会话和 WakeNet9s「你好小智」。TF、IMU 和 NFC 的应用由首页进入，TF 录音和唤醒共用音频输入。五色、白框和短音验证使用诊断构建 `hi-yaka-lab-first-article`。集成候选保留首板诊断串口和供电保护，保留配网及语音服务，暂禁自动 OTA。

在云端 ESP-IDF 6.1 构建。基准容器为 `espressif/idf@sha256:81893c71bb5e570088901f21def8684c25cd2a9020281bd01b843a7655edb18c`，SDK 提交为 `fff9895c82d`。该 SDK 需先在构建容器内应用证书包对齐回移。镜像销毁后补丁随该容器释放。修复来源见 [Espressif e44c357](https://github.com/espressif/esp-idf/commit/e44c357a020feefae1a5eefd041573fdf109dd70)。

```sh
test "$(git -C "$IDF_PATH" rev-parse --short=11 HEAD)" = fff9895c82d
git -C "$IDF_PATH" apply --check "$PWD/scripts/patches/esp-idf-v6.1-e44c357.patch"
git -C "$IDF_PATH" apply "$PWD/scripts/patches/esp-idf-v6.1-e44c357.patch"
python3 scripts/build.py chatchat/hi-yaka --name hi-yaka-v3 --wake-word nihaoxiaozhi
```

按同一构建的烧录参数使用应用和模型资源。验收时记录实际板型和 SHA，确认双麦、唤醒、完整语音、横屏和四方向、TF、NFC、IMU、反馈及电源。旧诊断镜像与 `hi-yaka-v3` 使用独立的 OTA 板型名称，旧镜像的现场结果单独留档。

### V3 应用操作和复测

- 首页保留原有六项。在最右列再按右进入第二页，按左或 `ACT_B` 返回第一页。第二页可以打开录音，TF 卡页面也有同一入口。
- 音乐列表首项为项目使用数字合成生成的试听曲。TF 曲目从 `/sdcard/music` 和卡根目录读取，识别大小写的 Ogg Opus 扩展名。上下选曲，`ACT_A` 播放或暂停，`ACT_B` 停止后回到选曲。播放期间暂停语音唤醒。试听或 TF 播放停止后返回首页进小智，听回复是否完整。
- TF 容量页先提供卡容量，再读取 FAT 文件系统的总量和剩余空间。录音和统计可用空间错开。未挂载时需要关机插卡再启动。
- 录音选择「开始录音」，按 `ACT_A` 或 `ACT_B` 停止并保存，最长 180 秒。文件写入 `/sdcard/recordings`。保存成功后按 `ACT_A` 立即试听，也可从「录音文件」跨页查看和回听历史 WAV。试听沿用暂停、继续和停止，双声道混合到单扬声器。串口分开记录采样超时、缓冲溢出和 TF 写卡失败。
- NFC 读取会显示卡型、公开 NDEF 内容或不可读原因。写入页用 `ACT_A` 确认，支持可写的空白 NTAG21x 和已初始化的空白 Classic 1K。若识别到单张 Classic 1K，且 16 个扇区均符合出厂密钥和访问配置、普通数据块全部为空，写入页显示「初始化并写入」。再按 `ACT_A` 后会重新核对同一张卡和空白状态，建立 NDEF 目录、写入 `HiYaKa`，并验证读回。初始化前可按 `ACT_B` 取消。开始写入后保持卡片在天线范围内，等待结果。模拟使用本机只读 Type 4 NDEF，使用另一台设备读取。
- 姿态页方块随板子的俯仰和横滚转动，右侧三轴读数可切换加速度和角速度。查看时缓慢倾斜板子，核对方块方向及回正。
- 首页第二页「效果」提供灯光、振动和组合预设。用方向键选预设，`ACT_A` 开始或停止预览，`ACT_B` 返回上一级。可检查状态灯红绿蓝、五灯逐颗点亮、80 ms 短振、双短振和黄灯配短振。离开预览会恢复系统灯效，录音、连接和小智会话优先。
- 小智使用原生会话界面。待机说「你好小智」进入会话，`ACT_A` 可在播报时切回聆听，`ACT_B` 退出会话。
- 语音打断以 `CONFIG_HI_YAKA_SPEECH_INTERRUPT` 提供实验入口，V3 预设默认关闭。开启后，C6 将实际播放和麦克风的 I²S DMA 数据用于回声消除，再检测用户语音，触发时保留句首并继续同一会话。V3 样机实测能并行运行播报和检测，但在仅有板载播报时仍出现误触。默认启用前需同时通过普通语句一次说完就收到新回复，以及扬声器单独播报不中断。
- 设备页「网络」可打开原生配网页。退回菜单时热点可继续运行，入口会显示实际状态。按键测试中短按可确认八个键，长按 `ACT_B` 退出测试。

## M1 已接入

- ESP32-C6，无 PSRAM；
- 16 MiB Flash 构建配置，首板使用 DIO；
- UART0/ROM 与 ESP-IDF 启动日志；
- 复位原因、Flash ID/容量和内部堆基线日志；
- I2C0：SDA=GPIO10、SCL=GPIO11、100 kHz；
- 固定地址探测：ES8311 `0x18`、PCA9557 `0x19`、PN532 `0x24`、ES7210 `0x41`、QMI8658A `0x6B`；
- PCA9557 先写安全输出锁存值，再切换方向，并读回校验。

## PCA9557 M1 安全态

| IO | 当前用途 | M1 方向 | M1 锁存值 |
|---:|---|---|---:|
| 0 | LCD_BL | 输出 | 0，背光关闭 |
| 1 | LCD_RST | 输出 | 0，LCD 保持复位 |
| 2 | MOTOR_CTRL | 输出 | 0，马达关闭 |
| 3 | 空闲 | 输入 | 不驱动 |
| 4 | PWR_EN/历史软电源链路 | 输入 | 不驱动 |
| 5 | 空闲 | 输入 | 不驱动 |
| 6 | LCD_CS | 输出 | 1，片选无效 |
| 7 | LCD_DC | 输出 | 0 |

对应寄存器：Output Port=`0x40`，Configuration=`0x38`。这些值来自 2026-10-21 最终硬件复审；如果活体原理图再次修改，必须重新审计后再改代码。

## 实板前 L0 适配

- `hi-yaka`：保持上述 M1 安全基线，所有未验证外设默认关闭；
- `hi-yaka-lab`：编译 ST7789/PARLIO、ADC/GPIO 输入、电池、RGB/灯阵/马达、ES7210/ES8311、TF/FatFs 和产品运行时；
- `hi-yaka-lab-audio-ab`：无屏幕实验构建，开机先做 GPIO1 内部 I²S 回环，再做 ES7210 单独 RX 采样，随后进入常规双工录音流程；仅用于缩小麦克风全零的故障范围，不作为产品固件；
- `hi-yaka-lab-audio-baseline`：无屏幕原双工对照构建，不运行前置回环/单独接收测试；开机持续采集 25 秒后检查 ES7210 状态、GPIO13 弱上下拉与主控侧时钟，仅用于实验，不作为产品固件；
- LCD 使用 PARLIO GPIO6/7，TF 独占 SPI2 GPIO15/18/19/20，避免争用 ESP32-C6 唯一用户 SPI 控制器；
- 本地录音复用 AudioService 单一 I²S RX 所有者，经容量 12 的有界队列交给独立写卡任务；
- PN532 已具备固件版本校验、SAM 初始化、有界 ISO14443A 轮询、UID/ATQA/SAK
  读取、超时分类和 RF 关闭；日志仅输出 UID 指纹，不输出完整 UID；
- QMI8658A 已具备身份校验、软复位、约 112 Hz 六轴初始化、数据就绪轮询、
  温度/加速度/角速度读取与物理量换算；板级轴向仍须通过六面实测冻结；
- 两者都没有硬件 IRQ；PN532 也没有 MCU 可控复位，因此不声明深睡唤醒或
  独立硬复位恢复能力。具体 NFC 业务映射仍属于 M6 产品决策；
- 实验室构建中，板上 `ACT_B` 短按开始录音，再短按停止；录音期间状态 RGB 与五灯阵列保持红色，停止后熄灭；单次最长 180 秒。TF 卡可用时，每次写入 `diagnostics/act-b-NNN.wav`（16-bit 双声道 PCM），停止后刷新 WAV 头并同步到卡。板上 `PWR_A` 短按触发马达短振与约 250 ms 黄灯提示，随后恢复录音灯状态。原理图内部网络 `KEYB` 对应板上 `PWR_B`，不是 `ACT_B`；
- 首次数字播放另存 `diagnostics/decoded-output.wav`（最多 30 秒）。这些文件用于在功放断电时离线核验采集、解码和 I²S 数字链路；
- 全部参数仍须按 `docs/bringup/PREBOARD_ADAPTER_STATUS.md` 逐项取得 L1/L2 证据。

## 构建

```bash
python3 scripts/build.py chatchat/hi-yaka \
  --name hi-yaka \
  --language zh-CN \
  --wake-word disabled
```

构建成功只证明软件链接和配置链成立，不证明 PUYA Flash、I2C 地址或安全电平已经通过实板验证。

全适配编译使用 `--name hi-yaka-lab`。该产物只用于 CI 和受控实验室调试，不应跳过 M1 直接烧录到未知状态首板。
