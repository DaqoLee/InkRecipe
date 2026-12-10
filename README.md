# InkRecipe 非遗实践指南

**能听会说的六色墨水屏厨房伙伴** —— ESP32-S3 + 3.7 寸六色墨水屏（720×480）。

饭点它给你推荐两道家常菜、屏幕上写好食材调料做法；平时它是英语名言日历、每日歌曲推荐或电子相册；随时说一声"你好千问"就能免提连续对话——问天气、问知识、报冰箱里的食材让它配菜（报了不能吃的东西还会被它调侃一句）。

![InkRecipe 桌面实拍：名言日历页](docs/images/hero-quote.jpg)

> 面向复刻者与 AI Agent：本仓库按"**拿到 Wi-Fi 信息 + 百炼 API Key，接好硬件即可烧录**"设计。
> 如果你是受托复刻本项目的智能体，请直接阅读 [AGENT.md](AGENT.md)，那里有完整的一步步操作指令。

## 实拍

| 冰箱贴形态：饭点自动推荐两道菜 | 桌面摆件：双卡片菜谱页 |
| --- | --- |
| ![磁吸在冰箱上的菜谱页](docs/images/fridge-recipe.jpg) | ![桌面显示菜谱双卡片](docs/images/recipe-desk.jpg) |

**照片墙场景**：挂上洞洞板就是一台电子相册——TF 卡照片经 Floyd-Steinberg 抖动渲染成六色，双击电源键换下一张：

![洞洞板照片墙上的电子相册模式](docs/images/photowall.jpg)

白色外壳为 3D 打印（橙色边框/旋钮可按喜好换色），背部磁吸可贴冰箱，也可立桌面、挂洞洞板。外壳 3D 模型（STEP 格式，共 5 个零件：底座、盖子、按键盖、支撑、屏幕垫）开源在 [`hardware/case/`](hardware/case/)，可直接导入 CAD 修改或切片打印。

## 功能一览

| 类别 | 功能 |
| --- | --- |
| 语音 | 离线唤醒词"你好千问"（esp-sr MultiNet7，端侧检测，空闲不上传音频）；免提连续对话最多 20 轮，说"再见"退出；也可按住 BOOT 键说话 |
| 对话 | 通义大模型 + 联网搜索（天气/新闻），SNTP 对时、IP 定位城市，最近 3 轮上下文，人设与长期记忆可在网页后台自定义 |
| 菜谱 | 午餐 11:00–13:00 / 晚餐 17:00–19:00 自动推荐两道菜；"吃什么"播报屏幕现有菜；"换两个菜"重新推荐；报现有食材按食材配菜；追问菜名/食材/调料/做法，可指"第一道/第二道"；新菜自动积累进 TF 卡菜谱库（断网可用）；重启保持原菜谱 |
| 屏幕 | 四模式：混合 / 菜谱 / 日历 / 照片；日历内容可选英语名言（14 条中英对照）、每日歌曲（24 首内置曲库 + LLM 推荐语 + iTunes 封面）、TF 卡照片（JPEG 抖动渲染六色）；语音直接切换模式 |
| 电源键 | 单击唤醒对话；双击换内容；长按 3 秒显示后台二维码；单击后紧接长按 3 秒关机（硬件断电） |
| 网页后台 | 模式选择先出示意图预览、确认才生效；人设/记忆/模型/音色配置；菜谱库增删改；照片上传管理；运行日志查看；OTA 无线升级；六色屏幕测试 |
| 可靠性 | PSRAM 内存策略 + 看门狗自愈；Wi-Fi 双网络择优（自动连信号最强的）；日志落 TF 卡；长播报不掐尾 |

## 硬件清单

| 器件 | 规格 | 说明 |
| --- | --- | --- |
| 主控 | ESP32-S3-WROOM-1-**N16R8** | 16MB Flash + 8MB 八线 PSRAM，缺一不可（模型与缓冲依赖） |
| 麦克风 | INMP441 | I2S 数字麦，3.3V 供电 |
| 功放 | MAX98357 | I2S 数字功放，接 4~8Ω 喇叭 |
| 扬声器 | 微雪 2030 腔体喇叭 | [购买链接](https://item.taobao.com/item.htm?id=808039587258&skuId=5510784221886)，接 MAX98357 输出端子 |
| 屏幕 | 鱼鹰光电 3.7 寸 E6 六色墨水屏 720×480 | [购买链接](https://item.taobao.com/item.htm?id=1078510347842&skuId=6132285580365)，24pin 排线（黑/白/红/黄/蓝/绿）；JD7601 / GDEH037E01 类同规格屏理论兼容 |
| TF 卡 | SPI 免驱，SDMMC 4 线接法 | FAT32；菜谱库/照片/日志存储。**可选**：无卡也能对话与推荐（内置 10 道菜兜底） |
| 电源键 | 轻触按键 | 接 GPIO18；配合 GPIO8 电源锁存电路实现软开关机 |
| 电池 | 3.7V 锂电池 674040 1300mAh | [购买链接](https://item.taobao.com/item.htm?id=38581246522&skuId=4436041340396)，MX1.25 **反向**插头（注意极性，接反会烧板）；100K/100K 分压接 GPIO4 测电压 |

PCB 原理图、板图与 BOM 开源在嘉立创开源硬件平台：[InkRecipe 非遗实践指南](https://oshwhub.com/daqolee/project_gceskkkq)，可直接克隆工程打板。

接线引脚定义见源码 `main/app_config.h`（麦克风/功放/屏幕/TF 卡/按键全部宏定义）。
注意：GPIO35/36/37 被八线 PSRAM 占用，不可用作外设；INMP441 只能接 3.3V；所有器件与主控共地。

## 快速开始（人类版）

前置：[ESP-IDF v5.5.x](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/get-started/)（v5.3+ 理论可用，实测 5.5.2）。

```bash
git clone https://github.com/DaqoLee/InkRecipe.git
cd InkRecipe
. $IDF_PATH/export.sh

# 1. 填入你的三样信息（Wi-Fi 名称/密码 + 百炼 API Key）
idf.py menuconfig   # → 语音助手设置

# 2. 编译并整板烧录（含离线唤醒模型分区，首次必须 flash 而不是 app-flash）
idf.py -p <你的串口> flash monitor
```

API Key 在 [阿里云百炼控制台](https://bailian.console.aliyun.com) 创建，需开通：`paraformer-realtime-v2`（识别）、`qwen-plus`（对话）、`cosyvoice-v3-flash`（合成，音色 longanyang）。一个 Key 三接口共用。

开机约 5 秒就绪（1 秒内响提示音）。说"**你好千问**"开始对话；屏幕长按电源键 3 秒出二维码，手机扫码进后台。

不想编译？用 [Releases 预编译固件](../../releases)（见 AGENT.md 的免编译烧录一节），只需填 Key 的方式见文档说明。

## 使用说明

### 语音玩法示例

- "你好千问" → 提示音后直接说话，停顿 1 秒自动结束；回答完自动接着听（最多 20 轮），说"再见/拜拜/先这样"退出
- "今天吃什么" → 播报屏幕上的两道菜；"换两个菜" → 重新推荐并上屏
- "冰箱里有番茄、鸡蛋、土豆，还有一只猫" → 调侃猫一句 + 按食材推荐两道菜
- "第二道需要什么调料" / "第一道怎么做" → 精准追问
- "北豆腐为什么叫北豆腐" → 知识解答（不会误当成菜谱追问）
- "切换到菜谱模式" / "显示歌曲" / "只看照片" → 语音换屏幕内容
- "还有多少电" → 如实播报电量百分比与电压

### 电源键手势

| 手势 | 动作 |
| --- | --- |
| 单击 | 唤醒对话 |
| 双击 | 换内容（下一道菜/下一首歌/下一条名言/下一张照片） |
| 长按 3 秒 | 显示后台二维码（30 秒自动返回） |
| 单击后紧接长按 3 秒 | 关机（硬件断电） |

### 网页后台

浏览器打开设备 IP（串口日志或二维码可得）。无鉴权，仅限家用局域网使用。

- **屏幕模式 / 空闲内容**：点选项先出 CSS 示意图预览，点"确认切换"才生效（按钮有三态反馈）
- **声音 / 大模型 / 人设 / 长期记忆**：保存即生效，NVS 持久化
- **菜谱库**：TF 卡 dishes.json 的增删改，支持指定两道菜立即上屏
- **照片管理**：上传 JPG（≤4MB，不支持渐进式 JPEG）、选择显示、删除
- **运行日志**：TF 卡日志尾部，错误/警告高亮，可 5 秒自动刷新
- **屏幕测试**：黑/白/黄/红/蓝/绿全屏纯色查坏点，双击电源键轮播换色
- **OTA**：上传 build 产物 .bin 即无线升级（校验失败不影响当前固件）

### TF 卡目录结构

```
/sdcard
├── dishes.json        # 菜谱库（首次自动写入内置 10 道，LLM 新菜自动积累）
├── voice_log.txt      # 运行日志（512KB 轮转为 .old）
├── music.json         # 每日歌曲缓存
├── music/cover.jpg    # 当前歌曲封面
└── photos/*.jpg       # 照片（根目录散放 jpg 也兼容）
```

## 常见问题

| 现象 | 排查 |
| --- | --- |
| 烧录后无提示音 | 检查 MAX98357 接线与 SD_MODE 是否悬空；按住 BOOT 上电进自检模式（麦克风直通喇叭）验证音频链路 |
| 唤醒不灵 | menuconfig 调麦克增益（默认 2，实测安静环境够用；嘈杂调 3~4）；`wake_word.c` 阈值 0.42，误唤醒多调高 |
| 屏幕一直不刷 / BUSY timeout | 排线重插；换粗短 USB 线或接电池（面板上电瞬间电流大，供电弱起不来）；确认屏是 E6 六色 720×480 |
| 识别/合成失败 | Key 是否开通对应模型；TTS 模型与音色版本必须匹配（cosyvoice-v3-flash 配 v3 系音色） |
| 对话报 400 | 升级到最新固件（历史版本有 UTF-8 截断 bug，已修复） |
| 天气报的城市不对 | IP 定位基于出口 IP，代理/运营商会偏；可在"长期记忆"里写死"我住在XX市" |

## 目录结构

```
├── main/
│   ├── main.c              # 对话流程、意图路由、看门狗
│   ├── asr/tts/llm_client  # 百炼三接口客户端
│   ├── wake_word.c         # MultiNet7 离线唤醒
│   ├── display_content.c   # 四模式内容调度与页面排版
│   ├── epd/epd_driver.c    # E6 六色屏驱动
│   ├── epd_text.c          # stb_truetype 字体渲染
│   ├── web_admin.c + web/  # HTTP 后台与单文件前端
│   ├── dish_lib.c          # TF 卡菜谱库
│   ├── music_rec.c         # 每日歌曲
│   ├── sd_photo.c          # JPEG 解码 + Floyd-Steinberg 六色抖动
│   ├── power_mgr.c         # 电源键手势状态机
│   ├── battery.c           # 电压曲线电量
│   └── fonts/              # 文楷 + EB Garamond 子集（均 OFL）
├── hardware/case/          # 外壳 3D 模型（STEP：底座/盖子/按键盖/支撑/屏幕垫）
├── prebuilt/srmodels.bin   # 离线唤醒模型镜像（烧到 0xC20000）
├── partitions.csv          # 双 OTA 6MB + model 分区
└── AGENT.md                # AI Agent 复刻指令书
```

## 致谢与许可

- 本项目采用 **GPL-3.0** 协议（见 [LICENSE](LICENSE)）。
- 墨水屏驱动时序参考/移植自 [帧影 FrameFilm](https://oshwhub.com/kiritro/project_uaqmgawa)（GPL-3.0），感谢 kiritro 的开源硬件工作。
- 中文字体 [霞鹜文楷](https://github.com/lxgw/LxgwWenKai)（OFL）；英文衬线 [EB Garamond](https://github.com/google/fonts/tree/main/ofl/ebgaramond)（OFL）。字体许可见 `main/fonts/OFL*.txt`。
- 离线语音模型 [esp-sr](https://github.com/espressif/esp-sr)（Espressif 许可，模型二进制随仓库分发仅供本项目烧录使用）。
- 云端能力：阿里云百炼（Paraformer / Qwen / CosyVoice），按各自服务条款使用，费用自理。

欢迎提 Issue 和 PR。复刻成功了来 Show and tell！