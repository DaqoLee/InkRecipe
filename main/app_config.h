/*
 * ESP32-S3-WROOM-1-N16R8 板级引脚与音频参数
 *
 * 外设均为标准 I2S 器件，无 I2C 控制：
 *   - 麦克风 INMP441（I2S 输入，24bit 数据装 32bit 时隙）
 *       SCK=IO38, SD=IO39, WS=IO40
 *   - 功放 MAX98357（I2S 输出，16bit）
 *       BCLK(CK)=IO42, LRC(WS)=IO2, DIN(SD)=IO41
 *   - BOOT 按键：GPIO0（S3 模组标准接法，按下为低）
 *
 * 注意：N16R8 的八线 PSRAM 占用 GPIO35~37，不可用作外设。
 */
#pragma once

/* 麦克风 I2S 端口与引脚 */
#define MIC_I2S_PORT            0
#define MIC_I2S_BCLK_GPIO       38
#define MIC_I2S_WS_GPIO         40
#define MIC_I2S_DIN_GPIO        39

/* 功放 I2S 端口与引脚 */
#define SPK_I2S_PORT            1
#define SPK_I2S_BCLK_GPIO       42
#define SPK_I2S_WS_GPIO         2
#define SPK_I2S_DOUT_GPIO       41

#define BOOT_BTN_GPIO           0

/* 采集与云端约定：16kHz / 16bit / 单声道 */
#define AUDIO_SAMPLE_RATE       16000

/* 语音合成请求的采样率，播放前重采样到 AUDIO_SAMPLE_RATE */
#define TTS_SAMPLE_RATE         22050