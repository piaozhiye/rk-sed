# Rockchip 声音事件检测（SED）使用说明、开发配置与调试指南

![Rockchip SED 声音事件检测封面](assets/sed_guide_cover.png)

Rockchip SED（Sound Event Detection）是瑞芯微提供的嵌入式声音事件检测算法库，支持在 Linux（aarch64 / arm32）和 Android 平台上运行，内置 **AGC（自动增益控制）**、**AED（异常声/响度/信噪比检测）**、**SED/BCD（婴儿哭声检测）**、**FIR 滤波** 和 **SFS（啸叫/特定频段抑制）** 模块。

推理后端支持两种模式：
- **CPU 模式（MNN）**：加载 `.mnn` 模型（如 `DscFc_babycry.mnn`），依赖 `librkaudio_nn.so`，无需 NPU，RK3562/RK3568/RK3588 等平台通用；
- **NPU 模式（RKNN）**：加载平台匹配的 `.rknn` 模型，依赖 `librknnrt.so`。

![Rockchip SED 声音事件检测处理链路](assets/sed_pipeline_arch.png)

---

## 1. 所需文件清单

> **说明**：本仓库提供开源参考代码与验证工具：纯 C 离线 WAV 测试 Demo（[sed_wav_demo.c](sed_wav_demo.c)，无 ALSA 依赖）、ALSA 实时采集与 RingBuffer 多消费者接入 Demo（[sed_alsa_demo.c](sed_alsa_demo.c)）、Python 离线快速验证脚本（[test_sed_wav.py](test_sed_wav.py)）、30 秒婴儿哭声测试音频（[samples/babycry_30s.wav](samples/babycry_30s.wav)）及开发调试文档；闭源算法库（`.so`）、模型文件（`.mnn` / `.rknn`）及头文件（`rkaudio_sed.h`）请从瑞芯微官方音频 SDK 获取。

板端运行（以 Linux aarch64 MNN 模式为例）需要以下文件：

| 文件 | 说明 |
|---|---|
| `librkaudio_detect.so` | SED 核心算法库 |
| `librkaudio_common.so` | 音频通用基础库（AGC、FFT 等） |
| `librkaudio_nn.so` | MNN 推理引擎库（CPU 模式必需） |
| `DscFc_babycry.mnn` | 婴儿哭声检测模型（输入 `[1, 1, 60, 40]`，输出 `[1, 2]`） |
| `rkaudio_sed` | 测试 Demo 可执行文件 |

开发集成时还需要随包提供的头文件 `rkaudio_sed.h` 和示例源码 `sed_main.c`。

---

## 2. 音频输入与输出规格

- **输入音频格式**：
  - 采样率：`16000 Hz`（16 kHz）
  - 位宽：`16-bit` Signed PCM（`short`）
  - 声道数：单声道（若输入多声道，算法默认取第 1 声道）
  - **每帧送入长度**：固定 **256 个采样点**（即 `16 ms`/帧，单声道 512 字节）
- **实时输出结果（`RKAudioSedRes`）**：
  - `snr_res`：信噪比异常检测结果（`0` / `1`）
  - `lsd_res`：大声/响度检测结果（`0` / `1`），配合 `rkaudio_sed_lsd_db(st_sed)` 可获取当前 dB 值
  - `bcd_res`：婴儿哭声检测结果（`1` = 检测到哭声，`0` = 未检测到）
- **Demo 调试输出 WAV**：
  - 3 声道 16 kHz 16-bit WAV：`ch0 = SNR`、`ch1 = LSD`、`ch2 = BCD`（触发写 `10000`，未触发写 `0`，可在 Audacity 中与原音频对齐查看触发位置）。

---

## 3. 标准 C 语言调用流程

```c
#include <stdio.h>
#include "rkaudio_sed.h"

#define IN_SIZE 256

int run_sed(const char *model_path)
{
    // 1. 设置模型路径（必须在 rkaudio_sed_init 之前调用，且路径内存在初始化期间保持有效）
    if (rkaudio_sed_bcd_model_set((char *)model_path) != 0) {
        fprintf(stderr, "Failed to set model: %s\n", model_path);
        return -1;
    }

    // 2. 初始化默认参数（可按实际场景微调 AGC 与阈值）
    RKAudioSedParam *sed_param = rkaudio_sed_param_init();
    if (!sed_param) {
        fprintf(stderr, "rkaudio_sed_param_init failed\n");
        return -1;
    }

    // 示例：按需调整灵敏度（可选）
    // sed_param->sed_param->babycry_confirm_prob = 0.75f;
    // 若前端已做过 AGC、录音音量正常，可关闭 EN_AGC：
    // sed_param->model_en &= ~EN_AGC;

    // 3. 创建 SED 实例（16kHz, 16-bit, 1ch）
    void *st_sed = rkaudio_sed_init(16000, 16, 1, sed_param);
    rkaudio_sed_param_destroy(sed_param);
    if (!st_sed) {
        fprintf(stderr, "rkaudio_sed_init failed\n");
        return -1;
    }

    // 4. 校验初始化状态位（bit1=0x02 表示 AED 成功，bit2=0x04 表示 SED 模型加载成功）
    unsigned char init_res = (unsigned char)rkaudio_sed_init_res(st_sed);
    if ((init_res & 0x04) == 0) {
        fprintf(stderr, "SED model init failed, init_res=0x%02x\n", init_res);
        rkaudio_sed_destroy(st_sed);
        return -1;
    }

    // 5. 可选：设置跳帧步长（新版默认 20，省 CPU；若需更低触发延迟可调小至 5）
    // rkaudio_jump_frame_set(st_sed, 20);

    // 6. 循环送入 256 点 PCM 进行检测
    short pcm_buf[IN_SIZE];
    RKAudioSedRes sed_res;
    while (/* 每次读取 256 个 16-bit 采样点到 pcm_buf */) {
        int ret = rkaudio_sed_process(st_sed, pcm_buf, IN_SIZE, &sed_res);
        if (ret < 0) {
            fprintf(stderr, "rkaudio_sed_process error=%d\n", ret);
            break;
        }
        if (sed_res.bcd_res == 1) {
            // 检测到婴儿哭声，触发业务事件
        }
    }

    // 7. 释放资源
    rkaudio_sed_destroy(st_sed);
    return 0;
}
```

---

## 4. 应用编译与链接

集成时只需将你的应用程序（或随包提供的 `sed_main.c`）链接 SDK 提供的动态库即可。注意纯 C 工程需要显式链接 `stdc++` 和 `pthread`：

### 4.1 命令行编译示例
```bash
aarch64-linux-gnu-gcc \
    your_app.c \
    -I./include \
    -L./lib \
    -lrkaudio_detect -lrkaudio_common -lrkaudio_nn \
    -lstdc++ -lpthread -lm -ldl \
    -Wl,-rpath,'$ORIGIN' \
    -o sed_demo
```

### 4.2 CMake 链接示例
```cmake
include_directories(${CMAKE_SOURCE_DIR}/include)
link_directories(${CMAKE_SOURCE_DIR}/lib)

add_executable(sed_demo your_app.c)
target_link_libraries(sed_demo PRIVATE
    rkaudio_detect
    rkaudio_common
    rkaudio_nn
    stdc++
    pthread
    m
    dl
)
```

> 若使用随包的 `sed_main.c` 编译，请确认其中 `#define ENABLE_MNN 1`（CPU 模型）或 `#define ENABLE_NPU 1`（RKNN 模型）与所提供的模型格式一致。

---

## 5. 板端部署与验证

### 5.1 离线 WAV 测试（纯 C Demo，无 ALSA 依赖）
本仓库提供了开箱即用的纯 C 离线测试程序 [sed_wav_demo.c](sed_wav_demo.c)（自带 WAV 解析与 3 声道调试 WAV 导出，无需 ALSA 依赖），编译与板端运行如下：

```bash
# 交叉编译（Linux aarch64）
aarch64-linux-gnu-gcc -O2 -Wall -Wextra sed_wav_demo.c \
    -I./include -L./lib \
    -lrkaudio_detect -lrkaudio_common -lrkaudio_nn \
    -lstdc++ -lpthread -lm -ldl -Wl,-rpath,'$ORIGIN' \
    -o rkaudio_sed_wav_demo

# 推送到板端并运行（参数：<in.wav> <model.mnn> [out_3ch.wav|-] [jump=20] [agc=1] [prob=0.75]）
adb shell "mkdir -p /data/sed_test"
adb push rkaudio_sed_wav_demo librkaudio_detect.so librkaudio_common.so librkaudio_nn.so /data/sed_test/
adb push DscFc_babycry.mnn samples/babycry_30s.wav /data/sed_test/

# 省 CPU 模式（jump=20）
adb shell "cd /data/sed_test && chmod +x rkaudio_sed_wav_demo && \
  ./rkaudio_sed_wav_demo babycry_30s.wav DscFc_babycry.mnn - 20 1 0.75"

# 低延迟模式（jump=5）+ 导出 3 声道调试 WAV
adb shell "cd /data/sed_test && \
  ./rkaudio_sed_wav_demo babycry_30s.wav DscFc_babycry.mnn out_3ch.wav 5 1 0.75"
```

若使用 SDK 自带的预编译 `rkaudio_sed`，也可直接运行：
```bash
adb shell "cd /data/sed_test && chmod +x rkaudio_sed && \
  LD_LIBRARY_PATH=/data/sed_test ./rkaudio_sed babycry_30s.wav out.wav DscFc_babycry.mnn"
```

### 5.2 正常运行的日志示例（RK3562 实测）
```text
LOG (rkaudio_agc_param_printf(): ,134), In AGC: attack_time: 200.00 release_time: 400.00 max_gain: 15.00 max_peak: -3.00 frm_num: 4.00 bit_rate: 16.00
LOG (rkaudio_sed_init(): ,486), AGC init succeed
AED init succeed
SED-RELEASE-VERSION 3.0, ..., NPU: 0
LOG (get_model_buffer(): ,72), Info: inference by CPU
Input name: input  shape: [1, 1, 60, 40]
Output name: output  shape: [1, 2]
NN Model and session initialized successfully.
SFS init succeed
rk_audio_bcd v1.1.0 initialize successfully

Finished, speech_time = 30.000000, cost_time = 3.685593 snr_cnt: 0 lsd_cnt: 0 bcd_cnt: 95
Sed test finished
```

### 5.3 Python 免编译快速验证（附 30 秒测试音频）
如果板端已安装 `python3`，可直接用本仓库提供的 [test_sed_wav.py](test_sed_wav.py) 通过 `ctypes` 加载 `librkaudio_detect.so`，无需交叉编译即可快速验证模型、对比 `jump_frame` / `AGC` / `prob` 参数效果，并可选导出 3 声道调试 WAV。仓库已附带 30 秒 16kHz 单声道测试音频 [samples/babycry_30s.wav](samples/babycry_30s.wav)（含 3 段婴儿哭声）：

```bash
# 1. 推送 Python 脚本与 30s 测试音频到板端
adb push test_sed_wav.py samples/babycry_30s.wav /data/sed_test/

# 2. 默认省 CPU 配置（jump=20, AGC 开, prob=0.75）
adb shell "cd /data/sed_test && \
  LD_LIBRARY_PATH=. python3 test_sed_wav.py babycry_30s.wav DscFc_babycry.mnn --jump 20 --prob 0.75"

# 3. 低延迟配置 + 导出 3 声道调试 WAV（ch0=SNR, ch1=LSD, ch2=BCD）
adb shell "cd /data/sed_test && \
  LD_LIBRARY_PATH=. python3 test_sed_wav.py babycry_30s.wav DscFc_babycry.mnn \
  --jump 5 --prob 0.75 --out-wav out_3ch.wav"
```

RK3562 实测对比输出（同一份 `babycry_30s.wav`）：
```text
# --jump 20（低 CPU 占用）
[INIT] wav=babycry_30s.wav (16000Hz/16bit/1ch, pick=ch0) | init_res=0x0f | jump=20 | agc=1 (max_gain=15.0dB) | prob=0.75 | frm_len=90 | dec_len=50
[DONE] frames=1875 (30.00s) | wall=1.07s (RTF=0.036) | snr_cnt=970 | lsd_cnt=46 | bcd_cnt=164
[BCD ] 3 segment(s): 6.22s-7.31s, 23.18s-23.95s, 29.26s-29.98s

# --jump 5（触发提前约 0.24s，RTF 升至 0.132）
[INIT] wav=babycry_30s.wav (16000Hz/16bit/1ch, pick=ch0) | init_res=0x0f | jump=5 | agc=1 (max_gain=15.0dB) | prob=0.75 | frm_len=90 | dec_len=50
[DONE] frames=1875 (30.00s) | wall=3.97s (RTF=0.132) | snr_cnt=970 | lsd_cnt=46 | bcd_cnt=164
[BCD ] 3 segment(s): 5.98s-6.99s, 22.94s-23.71s, 29.18s-29.98s
```

常用参数一览（完整选项运行 `python3 test_sed_wav.py -h`）：
- `--lib`：指定 `librkaudio_detect.so` 路径（默认 `./librkaudio_detect.so`）
- `--pick-ch`：输入多声道 WAV 时抽取的声道索引（默认 `0`）
- `--agc` / `--no-agc`、`--max-gain`：控制软件 AGC 开关与最大增益（默认开启、`15.0` dB）
- `--jump`、`--prob`、`--frm-len`、`--dec-len`：分别对应 `rkaudio_jump_frame_set`、`babycry_confirm_prob`、`frm_len`、`babycry_decision_len`
- `--out-wav`：输出 3 声道调试 WAV，可在 Audacity 中与原音频对齐查看触发区间

### 5.4 调试环境变量（可选）
排查漏检/误检时，可通过环境变量导出内部中间数据（需在 `rkaudio_sed_init()` 之前设置）：
- `PATH_ORI_IN`：导出原始输入 PCM
- `PATH_NET_IN`：导出送入神经网络前的特征/音频
- `PATH_NET_OUT`：导出网络原始输出打分（int16，缩放比例约 10000，便于确认模型打分是否接近阈值）

---

## 6. 实时麦克风（ALSA）接入与多模块共享 PCM

实际产品中不建议用 `popen("arecord ...")`（会独占声卡且难以分发 PCM）。推荐采用 **“单点 `libasound` 采集 + RingBuffer 多路分发”** 架构：

![ALSA 单点采集 + RingBuffer 多模块分发架构](assets/sed_alsa_ringbuf_arch.png)

完整可编译参考源码见 [sed_alsa_demo.c](sed_alsa_demo.c)。

### 6.1 查看板端录放音设备
```bash
arecord -l   # 查看录音设备，如 card 0, device 0 -> hw:0,0
aplay -l     # 查看放音设备
```
> 若系统运行了 PulseAudio 或其他音频服务占用 `hw:0,0`（报 `Device or resource busy`），开发阶段可先停掉占用进程，或在多进程场景下通过 `/etc/asound.conf` 配置 `dsnoop` / 统一音频采集服务分发 PCM。

### 6.2 核心实现要点（`libasound` + 48k→16k 降采样 + 分发钩子）
```c
#include <alsa/asoundlib.h>
#include "rkaudio_sed.h"

#define SED_FRAME_SAMPLES  256   /* 16 ms @ 16 kHz */
#define CAP_PERIOD_FRAMES  768   /* 16 ms @ 48 kHz (3:1) */

/* 1. 采集线程每 16ms 回调一次，在此向 SED 及其他模块分发原始 PCM */
static void dispatch_pcm_frame(AppCtx *ctx, const int16_t *raw_48k, size_t frames_48k)
{
    int16_t pcm16k[SED_FRAME_SAMPLES];
    const int ch = ctx->cap_ch, pick = ctx->pick_ch;
    for (int i = 0; i < SED_FRAME_SAMPLES; i++) {
        int32_t s0 = raw_48k[(i * 3 + 0) * ch + pick];
        int32_t s1 = raw_48k[(i * 3 + 1) * ch + pick];
        int32_t s2 = raw_48k[(i * 3 + 2) * ch + pick];
        pcm16k[i] = (int16_t)((s0 + s1 + s2) / 3);
    }
    rb_push(&ctx->sed_rb, pcm16k); /* 投递给 SED 独立线程，不阻塞采集 */

    /* 可在此同步投递 raw_48k 给 VQE / ASR / 编码等其他模块 */
}

/* 2. ALSA 采集主循环（含 XRUN 自动恢复） */
while (g_running) {
    snd_pcm_sframes_t n = snd_pcm_readi(pcm, raw_buf, CAP_PERIOD_FRAMES);
    if (n == -EPIPE) {
        snd_pcm_prepare(pcm);
        continue;
    }
    if (n == CAP_PERIOD_FRAMES) {
        dispatch_pcm_frame(&ctx, raw_buf, (size_t)n);
    }
}
```

### 6.3 编译与板端实时运行
链接时额外加上 `-lasound`：
```bash
aarch64-linux-gnu-gcc -O2 sed_alsa_demo.c \
    -I./include -L./lib \
    -lrkaudio_detect -lrkaudio_common -lrkaudio_nn -lasound \
    -lstdc++ -lpthread -lm -ldl -Wl,-rpath,'$ORIGIN' \
    -o rkaudio_sed_alsa_demo
```

板端启动实时监听（参数：`<model.mnn> [alsa_dev] [duration_sec=0持续监听] [cap_ch=2] [pick_ch=0] [prob=0.70]`）：
```bash
./rkaudio_sed_alsa_demo DscFc_babycry.mnn hw:0,0 0 2 0 0.70
```
随后在 PC 或手机端外放婴儿哭声，终端将每秒打印实时拾音电平，并在检测到哭声时实时触发（RK3562 实测输出）：
```text
[SED ALSA] Capturing hw:0,0 (48000Hz/2ch/S16_LE, pick=ch0 -> 16kHz SED)... Press Ctrl+C to stop.
[13.89s] level: peak=342, lsd=-46.7 dB, bcd=0 (total_bcd=0)
[13.90s] >>> BABY CRY DETECTED! (peak=284, lsd=-46.9 dB)
[14.88s] level: peak=71, lsd=-58.1 dB, bcd=1 (total_bcd=62)
[15.01s] --- baby cry ended
```

---

## 7. 关键参数调优与现场调试指南

### 7.1 `EN_AGC` 开关与增益把控
- **何时开启 `EN_AGC`**：麦克风硬件增益偏低、远场拾音、或录音整体电平偏小（如 RMS < -35 dBFS、峰值幅值 < 3000）时，**建议开启**。
- **何时关闭 `EN_AGC`**：若前级 Codec（如硬件 ALC）/ DSP / VQE（3A）已做过 AGC，输入 PCM 正常峰值已在满量程 25%~70%（约 8000~23000），建议关闭，避免二次放大底噪导致误触发。
- **常用 AGC 参数**：
  - `frm_num`（部分旧头文件命名为 `frmlen`）：必须满足 `1 < frm_num < 256`（推荐 `4`），不可填 `256`；
  - `max_gain`：小音量场景 `15.0 ~ 20.0` dB，底噪大时降至 `5.0 ~ 10.0` dB；
  - `fRth0`（噪声门限）：默认 `-60.0` dB，底噪偏高可提到 `-50.0` dB；
  - `max_peak`：保持 `-3.0` dB 防削波。

### 7.2 触发阈值与确认帧长
| 参数 | 默认值 | 说明 |
|---|---|---|
| `babycry_confirm_prob` | `0.70 ~ 0.83` | 哭声确认概率 `(0, 1)`。漏检多调低（如 `0.55~0.70`），误报多调高（如 `0.80~0.85`） |
| `frm_len` | `90` | 滑窗统计总帧数 |
| `babycry_decision_len` | `45 ~ 50` | 窗内确认哭声的帧数阈值（须小于 `frm_len`） |
| `lsd_db`（AED） | `-35.0` | 静音/响度门限，需结合实际硬件麦底噪微调 |

### 7.3 触发延迟说明与提速调优
默认参数下，从哭声响起到触发 `bcd_res == 1` 的典型延迟约为 **1.5 ~ 2.0 秒**（每帧 256 点 @ 16 kHz = `16 ms`）：
- **网络特征窗**：模型输入 `[1, 1, 60, 40]`，约 `0.96 秒` 上下文；
- **持续确认帧数**：`babycry_decision_len = 50` 帧（`0.80 秒`）；
- **跳帧步进**：`JUMP_FRAME = 20` 时每 `0.32 秒` 推理一次（带来 `0 ~ 0.32 秒` 步进延迟）。

若业务希望响应更快（压到 **~1.0 秒**），可按如下微调（注意确认时间越短越容易把单声尖叫误报为哭声）：
```c
sed_param->sed_param->frm_len = 60;              // 默认 90
sed_param->sed_param->babycry_decision_len = 25; // 默认 50
rkaudio_jump_frame_set(st_sed, 5);               // 默认 20（单核 CPU 占用由 ~3% 升至 ~11%）
```

### 7.4 跳帧步长（`rkaudio_jump_frame_set`）与 CPU 占用
RK3562（4×Cortex-A53）纯 CPU 实测参考：
- `jump_frame = 5`：30s 音频约 `3.4s ~ 3.7s`（RTF ≈ `0.11`，约占单核 11%）
- `jump_frame = 20`：30s 音频约 `0.93s`（RTF ≈ `0.03`，约占单核 3%），适合低功耗或 CPU 紧张的场景

### 7.5 现场硬件拾音调试清单
1. **检查硬件混音器增益**：用 `amixer -c <card> scontrols` / `sget` 确认麦克风通路已打开、PGA 增益合适；若硬件 Codec 开启了硬件 ALC，请关闭 SED 软件 `EN_AGC`，避免双重 AGC 放大底噪。
2. **观测实时电平**：在推理循环中定期打印当前帧 `peak` 和 `rkaudio_sed_lsd_db(st_sed)`：
   - 正常说话/哭声时 `peak` 建议在 `1500 ~ 15000`（`lsd` 约 `-35 ~ -15 dB`）；
   - 若实测 `peak < 1000`（`lsd < -40 dB`），优先检查硬件增益或开启 `EN_AGC` 并把 `max_gain` 设至 `15 ~ 20 dB`。
3. **离线与实录对照验证**：先将已知哭声 WAV 离线跑通确认预期时间段，再用 PC/手机外放并通过板载麦克风实时采集比对，确认实录与离线检出段数及时间间隔一致。

---

## 8. 常见问题排查（FAQ）

| 现象 | 常见原因 | 解决方法 |
|---|---|---|
| 链接报 `undefined reference to std::...` / `pthread_detach` | 纯 C 目标未链接 C++ 运行时与线程库 | 链接时加上 `-lstdc++ -lpthread` |
| 运行时报找不到 `.so` | 未配置动态库搜索路径 | 运行前设置 `LD_LIBRARY_PATH=<so所在目录>`，或编译时加 `-Wl,-rpath,'$ORIGIN'` |
| 运行后 `bcd_cnt = 0`，日志无 MNN 初始化输出，`init_res = 0x02` | `sed_main.c` 未开启 `ENABLE_MNN` 或未调用 `rkaudio_sed_bcd_model_set()` | 开启 `#define ENABLE_MNN 1`，并在 `rkaudio_sed_init()` 前传入有效 `.mnn` 路径 |
| 日志报 `Error in agc init frm_num must > 1 && < 256`、`subframe_len = 0` | 头文件将 `agc_param->frmlen` 错填为 `256` | 改为 `4`（或关闭 `EN_AGC`） |
| 日志报 `parseRKNN: invalid RKNN_MAGIC!` | 提供的动态库是 NPU（RKNN）版本，但传入了 `.mnn` 模型 | 核对动态库与模型版本是否配套（MNN 库配 `.mnn`，RKNN 库配 `.rknn`） |
| 实测场景下漏检或误报偏多 | 麦克风增益或阈值与实际环境不匹配 | 录音音量偏小时开启 `EN_AGC` 并调 `max_gain`；按需微调 `babycry_confirm_prob`（0.55~0.85） |
