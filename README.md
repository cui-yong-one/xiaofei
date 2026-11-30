# 小菲 · Xiaofei

小菲是我面向 Waveshare ESP32-S3 1.32 英寸触控 AMOLED 开发板定制开发的桌面语音助手。我在开源固件底座上集成了自己的唤醒词、交互行为和界面资源，让它能通过语音、触摸和距离感知与人互动。

## 我为小菲做的定制

- **语音交互**。用「小菲同学」唤醒，搭配自定义唤醒应答、问候和告别音效。
- **桌面交互**。为触控屏加入爱心画面和工作台页面，并集成语音计时与媒体遥控逻辑。
- **距离感知**。集成 VL53L0X 测距模块，为小菲的交互行为提供距离输入。
- **固件配置**。为目标板整理 8 MB Flash 分区、BluFi 配网配置和小菲资源包。

## 开发入口

- [小菲的板级实现](main/boards/waveshare/esp32-s3-touch-amoled-1.32/)
- [小菲的固件配置](sdkconfig.xiaofei)
- [小菲的 Flash 分区表](partitions/v2/8m-xiaofei.csv)
- [板级开发指南](docs/custom-board.md)

固件使用 ESP-IDF，推荐 v6.1，最低支持 v6.0.1。

## 开源来源

小菲的固件底座来自 [XiaoZhi ESP32 2.5.2](https://github.com/78/xiaozhi-esp32)。仓库保留原项目的 [MIT 许可证和版权声明](LICENSE)、[英文文档](README_upstream.md)、[中文文档](README_zh.md)和[日文文档](README_ja.md)。测距驱动的授权信息见[随附许可证](main/boards/waveshare/esp32-s3-touch-amoled-1.32/xiaofei-vl53l0x-LICENSE.txt)。
