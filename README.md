# HiYaKa mGBA 工程预览

这是 HiYaKa ESP32-C6 的独立 GBA 固件分支。固件基于 mGBA 0.10.5，启动进入 YaKa Arcade，从 TF 读取游戏。三个内置原创 GBA 游戏为 Dot Hunt、Lane Dash 和 Signal Match。外部卡带文件放在 TF 的 `MGBA/ROMS`，主菜单按 PWR_B 打开 TF 列表，按方向键选择，PWR_A 启动。游戏中同时按住两颗 PWR 键约一秒返回菜单。详见 [发布说明](firmware/PUBLIC_RELEASE.md) 和 [性能优化专项](firmware/docs/performance.md)。

## 从源代码构建

使用 Linux 和 ESP-IDF 6.1。执行 `sh firmware/build.sh`。脚本固定 mGBA 上游版本与音频缓冲补丁，内置游戏及其汇编源文件位于 `firmware/assets` 与 `firmware/rom`。独立源树中的 HiYaKa BSP 和应用与其它固件仓库隔离。构建输出在 `firmware/build`。发布附件使用已在 B474 核验的镜像，命令和校验文件随附件提供。

## 源码与许可

HiYaKa 应用和板级代码保留仓根 MIT 许可与原版权声明。mGBA 上游采用 MPL 2.0，构建脚本拉取固定提交，覆盖文件的改动随仓提供，许可证在 `firmware/licenses`。Espressif esp_codec_dev 1.6.2 连同 Apache 2.0 许可证保存在 `firmware/vendor/esp_codec_dev`。ESP-IDF 构建和引导来源为固定的 6.1 构建镜像。发布只随附项目原创游戏，不附第三方卡带镜像。
