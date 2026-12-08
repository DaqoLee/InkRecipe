# AGENT.md — 给 AI 智能体的复刻指令书

你（AI Agent）受托把 InkRecipe 烧录到用户手上的 ESP32-S3 硬件。用户只需要提供：

1. **Wi-Fi 名称和密码**（2.4GHz；可选第二个备用网络）
2. **阿里云百炼 API Key**（一个 Key 通吃识别/对话/合成）

按本文从上往下执行即可，不需要理解全部源码。**每一步都给了验证方法，验证不过再排查，不要跳步。**

---

## 0. 前置检查

```bash
# ESP-IDF 已装且版本 ≥5.3（实测 5.5.2）；未装则先按官方文档安装：
# https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/get-started/
. $IDF_PATH/export.sh   # 或 . ~/esp/esp-idf/export.sh
idf.py --version
```

- 本仓库根目录就是 IDF 工程（有 CMakeLists.txt 与 partitions.csv）。
- 硬件接线核对 README.md 接线表。重点：主控必须是 **N16R8**（16MB Flash + 8MB Octal PSRAM）；GPIO35~37 不可用。
- 找不到串口时 `ls /dev/cu.*`（macOS）或 `ls /dev/ttyACM* /dev/ttyUSB*`（Linux）。ESP32-S3 原生 USB 口通常显示为 usbmodem*。

## 1. 写入用户的三样信息

**方式 A（推荐，无需交互界面）**：把下面内容追加/覆盖到工程根的 `sdkconfig`（先跑一次 `idf.py reconfigure` 生成基础 sdkconfig，再改）：

```
CONFIG_ASSISTANT_WIFI_SSID="用户的WiFi名"
CONFIG_ASSISTANT_WIFI_PASSWORD="用户的WiFi密码"
CONFIG_ASSISTANT_API_KEY="sk-用户的百炼Key"
```

可选备用网络（固件会自动扫描两网、连信号最强的）：

```
CONFIG_ASSISTANT_WIFI_SSID2="备用WiFi名"
CONFIG_ASSISTANT_WIFI_PASSWORD2="备用WiFi密码"
```

**方式 B**：`idf.py menuconfig` → "语音助手设置" 逐项填写。

**安全要求**：这些凭据只写进 `sdkconfig`（已被 .gitignore 排除）。**绝不**写进任何会提交/上传的文件，绝不写进源码、README 或提交信息。

其余配置项保持默认即可（默认模型 qwen-plus / paraformer-realtime-v2 / cosyvoice-v3-flash + longanyang）。用户的 Key 需已在百炼开通这三个模型；没开通会在第 4 步验证时暴露。

## 2. 编译

```bash
idf.py build
```

- 首次编译会拉取托管组件（esp-sr、esp_websocket_client、esp_new_jpeg、qrcode），需要网络。
- 成功标志：`Project build complete`，产物 `build/esp32s3_voice_chat.bin`。
- 编译同时自动生成 `build/srmodels/srmodels.bin`（离线唤醒模型镜像）。

## 3. 烧录（首次必须整板 flash）

```bash
idf.py -p <串口> flash
```

flash 会写入 5 个部分：bootloader(0x0)、分区表(0x8000)、ota_data(0xF000)、应用(0x20000)、**唤醒模型(0xC20000)**。

**常见坑**：
- 只跑 `app-flash` 会缺模型分区 → 唤醒初始化失败。首次务必 `flash`。
- 连接失败 "No serial data received"：按住板上 BOOT 键、点一下 RESET、松开 BOOT，再重试（进下载模式）。
- 串口名每次插拔可能变化，以 `ls /dev/cu.*` 实时为准。

**免编译路径（无 IDF 环境时）**：用仓库 `prebuilt/srmodels.bin` + Release 页的预编译固件，esptool 直刷：

```bash
esptool.py --chip esp32s3 -p <串口> write_flash \
  0x0 bootloader.bin 0x8000 partition-table.bin 0xf000 ota_data_initial.bin \
  0x20000 inkrecipe.bin 0xC20000 prebuilt/srmodels.bin
```

注意：预编译固件内嵌的是发布者的 Wi-Fi/Key 占位值，**免编译路径无法注入用户凭据**——所以除非用户接受先用 menuconfig 改配置再自行编译，否则一律走第 1~3 步正路。不要向用户谎称免编译固件已带上他的 Key。

## 4. 验证（逐项核对，全部通过才算完成）

读串口日志（`idf.py -p <串口> monitor`，或 python pyserial 115200 直接读；退出 monitor 按 Ctrl+]）：

| 检查点 | 期望日志（关键字） |
| --- | --- |
| 开机提示音 | 上电 1 秒内喇叭响两声（用户可听） |
| 联网 | `已联网（<SSID>），IP: x.x.x.x` |
| 语音服务 | `语音服务连接已就绪` |
| 唤醒模型 | `唤醒就绪：说「你好，千问」触发` |
| 校时 | `校时成功：20XX-…` |
| TF 卡（若插卡） | `TF 卡已挂载`、`已从 TF 卡载入 N 道菜` |
| 屏幕（若接屏） | `EPD ready`、`内容刷屏结果: ESP_OK`（刷屏约十几秒） |
| 内存健康 | `wd: 内部RAM 空闲≈78000 最大块≥26000 连续失败=0` |

然后请**用户本人**做端到端验证（你无法替代人说话）：
1. 说"你好千问"→ 提示音 → 问"今天天气怎么样" → 喇叭播出所在城市天气。
2. 说"给我推荐两道菜" → 屏幕出现双卡片菜谱 + 喇叭报菜名。
3. 浏览器打开设备 IP → 后台页面能开、模式预览/确认能用。

任何一项不过：先查 README.md 常见问题表；日志在后台"运行日志"面板或 TF 卡 voice_log.txt 也能看。

## 5. 交付给用户的信息

- 后台地址（设备 IP）；提醒同一 Wi-Fi 下手机也能开，长按电源键 3 秒扫屏幕二维码更方便。
- 语音玩法速查（README"语音玩法示例"）。
- 电源键四种手势。
- 后续改动无需重新接线烧录：后台可改人设/记忆/模型/音色；固件更新走后台 OTA（上传新 build 的 .bin）。

## 6. 红线

- 不改 `sdkconfig.defaults` 和源码里的默认值来"顺手"存用户凭据。
- 不把用户 Wi-Fi 密码 / API Key 写进 git 提交、日志外发、聊天工具或任何第三方服务。
- 不删改 partitions.csv（双 OTA + model 分区布局是固件升级与唤醒的前提）。
- 遇到屏幕 BUSY timeout 先怀疑排线/供电（硬件），不要盲目改驱动超时参数。
- 本项目 GPL-3.0：如果你为用户做了修改并分发，需保持开源与协议兼容。

## 7. 深入开发（可选）

想理解或扩展固件，按此地图读码：

- `main/main.c`：对话主流程（VAD 参数、意图分类提示词、路由优先级、看门狗阈值）。改动敏感——VAD 阈值/看门狗阈值都是实测调出来的，改前先在真机复现问题。
- `main/display_content.c`：四模式调度 + 各页排版坐标（720×480）。加新页面照 render_* 函数模式写。
- `main/web_admin.c` + `main/web/index.html`：后台 API 全表在路由数组里；前端是单文件原生 JS。
- 历史坑清单（不要复现）：UTF-8 字节截断进请求体→400；WS 异步销毁竞态→errno 119；大结构体放 4KB HTTP 任务栈→复位；MultiNet 喂音频跳帧→永不唤醒；墨水屏刷屏期间不暂停唤醒→误触发。这些都已修复，修改相关代码时注意保持修复逻辑。