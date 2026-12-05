# GBA 卡带 SRAM 分页试验

这个目录用于验证 32 KiB SRAM 的完整地址空间，以及保存过程中断后的恢复。使用一页 4,096 字节缓存。持久后端占 26 个 4 KiB 扇区，分为八个工作页和两组已提交快照。每组有一个头页及八个数据页。首次读取未初始化地址时返回 0xff。运行期把换出的脏页写到工作区。提交时将数据校验、写入未启用的一组，读回整份数据校验后写入带校验的记录头。新一轮启动择取序号较新且头、数据均通过校验的一组。后端区按卡带独占，记录头额外校验 ROM 标识。

## 主机复现

使用 mGBA 0.10.5 对应提交 26b7884bc25a5933960f3cdcd98bac1ae14d42e2 的源码和原始 x86-64 libmgba.a。静态库构建使用 MINIMAL_CORE=2、M_CORE_GBA、COLOR_16_BIT、COLOR_5_6_5 和 DISABLE_THREADING。测试 ROM 为作者发行的 µCity Advance v1.0.3，末尾补 0xff 到 2 MiB。补齐后 SHA-256 为 a95b6dfda1baf9f72cf413f00635a7b23ce9bba4d9b10e3fc7430f517cd70c55。

    sh sram-study/run.sh /abs/mgba-src /abs/build/mgba/libmgba.a /abs/UCITYP.GBA /abs/output

脚本启动同一份游戏，选择 Rock River 场景并在暂停菜单把城市保存到第一槽。原版 mGBA 使用连续 SRAM。对照版仅在独立编译的主机组件里接入分页后端，并确认 mGBA 没有分配连续 SRAM。脚本比较总线事件、六个画面缓冲（含重启后从第一存档槽回到城市）及重新打开分页后端读到的整个 32 KiB 存档。NOR 模拟测试覆盖一次保存中每次擦写操作的中途断电，也检查损坏快照、跨 ROM 读取与 I/O 错误。

目前的主机总线钩子仅覆盖正常 GBA SRAM 内存访问和这条游玩路径。通用调试写入、即时存档、标准 .sav 文件导入和导出需要各自接入该后端。B474 的 Flash 绑定、Flash 与 LCD/I²S 并发、实体主开关断电恢复均待实测。原型目录没有接入默认固件构建。

## B474 隔离实板构建

B474 的诊断应用使用现有 ESP32-C6 游戏构建选项与 40 MHz PARLIO，在独立构建目录设置 `MGBA_TF_ROM_LIBRARY=ON`、`MGBA_TF_ROM_UCITY_BENCHMARK=ON`、`MGBA_TF_ROM_UCITY_PAGED_SRAM=ON` 和 `MGBA_TF_ROM_UCITY_DEFERRED_DMA=ON`。自定义分区表使用 `partitions-sram-replay.csv`。TF 上须已有测试用 `MGBA/ROMS/UCITYP.GBA`。解码前再次检查映射 ROM 的长度和 CRC。

该版把缓存与状态放到 LP SRAM，把实际读写接到 `gba_sram` 专用分区。第一次启动按主机回放进入 Rock River，保存第一槽并校验记录后复位。第二次启动从 Flash 恢复同一记录并读档回到城市。分区转储可用 `python3 sram-study/decode_flash.py partition.bin 340e5818 output.sav` 导出标准 32 KiB 文件。该命令核对 ROM、记录头和全量存档的 CRC，并以独占创建方式写出文件。

诊断版的卡带、分区和回放均绑定到这个测试。烧录前核对 B474 MAC、原分区与新增分区内容，保留最初回读、测试快照转储和恢复记录。本试验尚未把分页钩子应用到其他类型的卡带存档。

`MGBA_TF_ROM_UCITY_CITY_HEADLESS=ON` 在第二次启动并读档进入城市后，先测带画面的游戏中段，再于第 961 模拟帧关闭绘制与送屏。继续推进到第 1,201 模拟帧时，串口记录 `city_headless_done`。两段均保留模拟器时序、存档后端和音频提交。

外部 ROM 暂存始终从 TF 逐扇区读取。与 Flash 中同范围逐字节相同的扇区直接复用，其他扇区才擦写。打开映射给核心之前，重新计算完整映射的 CRC。串口 `external_rom_loaded` 会记录复用、改写数量和整个搬运耗时。

## B474 存档记录头中断试验

在同一个 SRAM 诊断构建上启用 `MGBA_B474_SRAM_TORN_HEADER=ON`。只使用
B474 上预先校验为空的 `gba_sram` 实验分区，种入此前归档的 Rock River 原始
104 KiB 分区。夹具的第一槽序号为 1，CRC32 为 `4825dbe1`，第二槽头为擦除态。
试验端在写第二槽记录头时先写入 12 个字节，并验证两个 CRC 字段仍为擦除态，
再调用 `esp_restart()`。下一次启动核对第一槽的恢复结果，然后将同一实验变化
重新提交。第二次软件复位后检查新槽的序号、校验和及变化字节。

通过串口核对五个实验事件的顺序，并从 B474 读回原始分区，对照完整旧存档
与只改了最后一个字节的新存档。该用例在真实 Flash 上构造不完整的发布记录，
使用软件复位验证恢复。主开关断开供电的试验另行记录。

## CASCADE7 卡带的独立 SRAM 分区

以普通 CASCADE7 回放构建为基础，另加
`MGBA_TF_ROM_CASCADE7_PAGED_SRAM=ON` 并改用
`partitions-cascade7-sram.csv`。`gba_sram` 保持为 µCity Advance 的
104 KiB，CASCADE7 使用新增的 `gba_casram`。两者分别按卡带长度和
CRC32 识别，复用相同的分页和两槽提交实现。

CASCADE7 首次运行回放至第 600 帧，校对运行中的显存和 SRAM，提交
32 KiB 快照后软件复位。再次启动从上次提交恢复，不注入首轮按键，
于第 120 帧核对恢复后的盘面和运行期 SRAM。卡带在恢复后会继续
更新工作区，因此已提交快照与恢复后首次读取到的运行期摘要分别校验。
Flash 转储可用 `decode_flash.py partition.bin c4fe9145 output.sav`
恢复 CASCADE7 的已提交快照标准文件。

## 实板归档的中断回放

可用 `test_sram_store` 的 `--cascade7-archive` 子命令读取 B474 菜单测试的
`b474-cascade7-sram-after.bin`。该归档包含 CASCADE7 第 8、9 版两个真实
Flash 记录。主机先核对两份 32 KiB 的摘要，在内存副本上把第 8 版设为
当前提交，再通过实际的 `sram_store.c` 重新提交第 9 版。在每次擦写
操作内模拟中断并重新打开存储，校验旧版完整回读。该测试使用板上
读回的内容，擦写中断由主机 NOR 模型提供。
