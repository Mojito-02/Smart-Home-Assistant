# Gemini-S1 常驻音频、PTT 与 SGP30 服务设计

- 日期：2026-07-10
- 状态：用户已确认，进入测试先行实施
- 目标平台：openvela Gemini-S1（Allwinner R528，FLAT build）
- 固件配置：`vendor/allwinnertech/boards/r528/r528s3-gemini-s1/configs/nsh_minidisplay`

## 1. 背景

当前固件已具备环境传感、RGB LED、Wi-Fi、AI Agent、LLM、UI 与 TTS 合成能力，但开发板验证暴露了四个相互关联的资源所有权问题：

1. TTS 能生成 PCM 文件，但 `ask_llm` 返回后无声。`nxplayer_playraw()` 创建的播放 pthread 属于一次性 NSH builtin 的 task group；builtin 返回时 NuttX 会取消同组 pthread。
2. TLS 连接池保存在 FLAT build 的模块静态变量中，但 socket fd 属于创建它的 task group。builtin 退出会关闭 fd，静态池却仍可能保留 `valid=true` 的失效上下文。
3. PTT 采集 FIFO 位于 `/data/ai_agent`。NuttX `mkfifo()` 创建 pseudo-fs inode，而 `/data` 是 YAFFS 挂载点；FIFO 节点被挂载点遮蔽，后续 `open()` 返回 `ENOENT`。
4. SGP30 没有单一测量所有者。后台线程、uORB fetch 和字符设备都能发起测量；vendor 驱动还把 12ms 响应等待写成 1 秒，并在后台线程中额外休眠 1 秒，破坏传感器要求的稳定 1Hz 算法节拍。

这些问题不能靠继续延长超时或增加重试解决。设计必须让跨命令状态由生命周期足够长的服务持有，一次性命令只提交请求或读取快照。

TLS 静态池跨 task group 保存失效 fd 的缺陷已经由源码确认，但现有板端日志尚不能证明它就是 `llm_test` 首次卡住或第二次 `ask_llm` 停在 `calling LLM...` 的直接原因。`llm_test` 在短输出后没有 `fflush(stdout)`，当前 64 字节、非行缓冲 stdout 可能把首行留在缓冲区。该现象仍需通过分阶段日志、绝对 deadline 和禁用跨任务复用后的板端对照验证；本设计不把尚未观测到的具体阻塞阶段写成已确认根因。

## 2. 目标

1. 文本请求完成 LLM 与 TTS 合成后，NSH 可以返回，扬声器仍完整播放。
2. 新回答采用“最新回答优先”，可以中止旧播报，不形成几十秒的语音积压。
3. 连续执行 AI 请求不得复用其他 task group 的 socket；通过分阶段日志和重复板测验证 `llm_test`/`ask_llm` 卡住现象是否消失。
4. `voice_start` 和 `voice_stop` 跨两个 NSH builtin 调用保持同一录音会话，并完成 ASR、环境决策、LED 控制与异步播报。
5. 采集 FIFO 位于 pseudo-fs `/dev`，保持 reader-first 打开顺序。
6. SGP30 由唯一服务严格按 1Hz 测量，所有消费者读取同一份 CO2eq/TVOC 快照及质量状态。
7. 传感器预热、饱和、过期或失败时，不让 LLM 把不可信值描述为确定事实。
8. 保持现有 `ask_llm`、`voice_start`、`voice_stop`、UI 和 LED 用户流程兼容。

## 3. 非目标

1. 本阶段不实现唤醒词、持续监听或全双工对话。
2. 不把整个 AI Agent 改造成常驻 daemon，也不重新启用此前有 ADB 风险的完整后台模式。
3. 不把 SGP30 描述为实验室级真实 CO2 传感器。它提供的是由 VOC 算法推导的等效 CO2。
4. 不修改温湿度、光照、接近传感器和 LED 的既有独立工作能力。
5. 不用数值截断或随意平滑掩盖物理污染、模块损坏或真实饱和。

## 4. 总体架构

系统增加三个聚焦的常驻服务，并将 TLS 改为显式任务作用域：

```text
一次性 NSH / UI 客户端
  |-- 文本请求 -------------------------> 环境快照 -> LLM -> TTS PCM
  |                                                    |
  |                                                    v
  |                                           音频输出服务 task
  |
  |-- voice_start / voice_stop -----------> PTT 采集服务 task -> ASR 文本
  |                                                            |
  +------------------------------------------------------------+

板启动 -> SGP30 服务 task -> 单一 1Hz 测量 -> 原子快照 -> UI / 工具 / Agent
```

资源所有权规则：

| 资源 | 唯一所有者 | 客户端可做的操作 |
|---|---|---|
| NxPlayer、播放线程、`/dev/audio/pcm0p` | 音频输出服务 | 提交 PCM、挂起/恢复、查询状态 |
| NxRecorder、采集线程、`/dev/audio/pcm0c`、采集 FIFO | PTT 采集服务 | 启动、停止、查询、取得 ASR 文本 |
| SGP30 I2C 测量节拍、基线和最新快照 | SGP30 服务 | 读取快照、等待下一样本 |
| HTTPS keep-alive socket | 创建它的显式 TLS session | 在同一 task group 内复用并关闭 |

音频与 PTT 服务必须通过 `task_create()` 建立独立 task group；SGP30 继续由板启动阶段创建的常驻 vendor kthread 承载。任何跨 NSH 命令工作都不能挂在一次性 builtin 的 pthread 上。

### 4.1 跨 task IPC 与服务单例

音频与 PTT 统一使用 NuttX POSIX named message queue，不保留“等价邮箱”分支：

- 固定命令队列分别为 `/ai_audio_cmd` 和 `/ai_cap_cmd`，`mq_maxmsg=4`。
- 每次同步调用创建名字不超过 31 字节的单响应 reply queue，名称格式为 `/ai_r_<pid>_<request_id>`；客户端最终负责 close/unlink。
- 命令和回执按值携带 `version`、`opcode`、service generation、request ID、reply queue 名和固定长度 payload。PTT STOP 回执最多携带 512 字节 UTF-8 文本及 `truncated` 标志。
- 所有消息结构都小于当前 `CONFIG_MQ_MAXMSGSIZE=1024`。禁止传递指针、fd、`mqd_t`、pthread mutex/condition 或 semaphore。
- 只使用有界的 `mq_timedsend()`/`mq_timedreceive()`；服务即使无法投递迟到回执，也必须完成已经入队命令的本地清理。

request ID 由 FLAT 地址空间中的单一、boot-scoped 原子计数器分配，service generation 在每次重建时递增。`ensure_started()` 用原子状态 `{STOPPED, STARTING, RUNNING, UNHEALTHY}` 选出唯一创建者；RUNNING 必须在 500ms 内通过 PING/READY 回执并匹配 generation。只有旧 PID 已不存在时才能 unlink 旧命令队列并创建新服务；一次 `ensure_started()` 最多执行首次创建加一次重建，3 秒仍无 READY 则返回错误，绝不启动第二个资源所有者。

客户端等待超时不等于服务已经清理资源。可能阻塞的 NxPlayer、NxRecorder 和 ASR finish 由服务同 task group 的 operation worker 执行，命令主循环监控单调时钟 deadline 和 heartbeat。worker 错过硬 deadline 时服务进入 UNHEALTHY 并终止自己的 task group；下一次 `ensure_started()` 仅在旧 PID 消失后清理严格命名的队列/文件并重建，旧上下文和 fd 永不复用。若旧 PID 仍存在，返回 `-EBUSY`，不得冒险建立双 owner。

## 5. 音频输出服务

### 5.1 模块边界

新增：

- `packages/ai_agent/src/voice/audio_output_service.c`
- `packages/ai_agent/src/voice/audio_output_service.h`

公开接口只表达命令，不暴露 NxPlayer 指针或设备 fd：

```c
int audio_output_service_ensure_started(void);
int audio_output_submit(const char *pcm_path, uint64_t request_id,
                        int start_timeout_ms);
int audio_output_suspend(uint32_t capture_generation, int timeout_ms);
int audio_output_resume(uint32_t capture_generation, int timeout_ms);
int audio_output_get_status(struct audio_output_status_s *status);
```

调用 `audio_output_submit()` 后，调用者无论返回值如何都不再删除 PCM：入队前校验或 `mq_timedsend()` 失败时由 wrapper 删除；`mq_timedsend()` 成功时所有权立即且不可逆地转给服务。入队后等待 STARTED 回执超时只表示客户端未取得启动结果，PCM 仍由服务在完成、替换、取消或失败时删除。

### 5.2 服务启动与通信

- 服务按需启动，使用独立 task group，任务名为 `ai_audio_out`；启动与重建遵循 4.1 的 PING/READY 单例协议，不能用固定 sleep 猜测就绪。
- command queue 拥塞且 200ms 内无法入队时，wrapper 返回 `-EAGAIN` 并删除尚未转移所有权的 PCM。
- 只合并连续到达的 SUBMIT：保留最后到达的一个，其余逐个记为 `CANCELED_SUPERSEDED` 并删除 PCM。SUSPEND、RESUME 和 QUERY 是 FIFO barrier，不能被合并、吞掉或越过。
- SUSPEND 会删除全部待播 PCM、停止当前播放并完成 NxPlayer 清理后进入 SUSPENDED；SUSPENDED 期间新 SUBMIT 在取得文件所有权前返回 `-EBUSY`，wrapper 删除 PCM。只有 generation 匹配的 RESUME 才能恢复 IDLE。

### 5.3 PCM 文件生命周期

- 专用目录固定为 `/data/ai_agent/audio_out`。TTS 写入 `tts_<generation>_<request_id>.tmp`，关闭成功后原子重命名为同名 `.pcm`。
- request ID 来自 4.1 的单一原子计数器，不能继续复用固定的四个轮换文件。
- 服务完成单例确认后，启动时删除专用目录中严格匹配上述 `.tmp`/`.pcm` 规则的孤儿文件，以及迁移清单中的旧 `tts_out_[0-9].pcm`；不得删除其他普通 PCM。
- 当前播放完成、被新回答替换或启动失败后，服务删除对应 PCM。
- 音频格式固定为 s16le、16kHz、单声道；服务在播放前校验路径前缀、文件存在、大小非零且为 16 位样本对齐。

### 5.4 最新回答优先

服务 command task 独占 NxPlayer 控制权，播放 pthread 和 operation worker 都位于同一 task group：

1. 收到最新请求。
2. 若旧回答正在播放，由同组 stop worker 调用 `nxplayer_stop()`；command task 继续处理 heartbeat 和硬 deadline。
3. 删除旧 PCM。
4. 设置 `/dev/audio/pcm0p` 并调用 `nxplayer_playraw()`。
5. NxPlayer 增加生命周期事件适配器：`STARTED` 只能在 `AUDIOIOC_START` 成功后发出，`FINISHED(rc)` 只能在设备、队列和文件完成 cleanup 后发出；回调只向服务内部队列复制事件。
6. 服务收到同 generation 的 STARTED 后才向 submit 回复成功；3 秒内先收到错误 FINISHED 或没有 STARTED，记为 `play_start` 失败。禁止用固定 sleep、裸读 `nxplayer_s.state` 或仅凭 `nxplayer_playraw()==OK` 判断已出声。
7. 客户端不得跨 task group 调用 `nxplayer_stop()`、`pthread_join()` 或 `nxplayer_release()`。
8. FINISHED 后删除 PCM，并保存 `COMPLETED`、`FAILED`、`CANCELED_SUPERSEDED` 或 `CANCELED_PTT` 终态。

播放启动硬 deadline 为 3 秒，stop/cleanup 硬 deadline 为 5 秒；自然播放 deadline 按 `PCM 字节数 / 32000 bytes/s + 5 秒` 计算并封顶 120 秒。播放完成仍是异步结果，写入状态结构和脱敏日志。

### 5.5 状态

```text
STOPPED -> STARTING -> IDLE -> STARTING_PLAYBACK -> PLAYING -> IDLE
                         |              |                |
                         +----------> SUSPENDING <-------+
                                        |
                                        v
                                   SUSPENDED -> IDLE

STARTING / STARTING_PLAYBACK / PLAYING / SUSPENDING -> UNHEALTHY
UNHEALTHY -> STOPPED（旧 task group 消失后由 ensure_started 重建）
```

`voice_status` 扩展显示播放服务状态、当前 request ID、最后错误阶段和错误码。

## 6. PTT 采集服务

### 6.1 模块边界

保留现有 voice channel 公共命令，内部将 direct PTT task 固化为独立、可重复使用的服务：

```c
int voice_capture_service_ensure_started(void);
int voice_capture_start(int timeout_ms);
int voice_capture_stop_with_text(char *text, size_t text_size,
                                 int timeout_ms);
int voice_capture_get_status(struct voice_capture_status_s *status);
```

服务拥有 NxRecorder、FIFO、PCM 缓冲、录音 worker 和 ASR session。`voice_start`、`voice_stop` 使用 4.1 的 `/ai_cap_cmd` command/reply MQ；STOP 回执按值携带最多 512 字节 UTF-8 文本，public wrapper 收到后再拷贝到调用者 buffer。IPC 消息不得包含 `text` 指针或任何调用者同步对象。

### 6.2 FIFO 与启动顺序

- 固定 FIFO 路径改为 `/dev/voice_cap.pcm`。
- 删除 Phase 21 的 `/data`/`/dev` A/B 探针及其 destructive `unlink()`。
- 每次启动先清理服务自己遗留的 `/dev/voice_cap.pcm`；清理后 `mkfifo()` 返回 `EEXIST` 视为冲突，不再盲目当作成功。
- 保持正确顺序：

```text
mkfifo
-> open(O_RDONLY | O_NONBLOCK)
-> nxrecorder_setdevice(/dev/audio/pcm0c)
-> nxrecorder_recordinternal(...)
-> 置位 writer_started 并唤醒 capture worker
-> capture worker 读到首个非空 PCM 块
-> reader 进入稳定采集并回复 RECORDING
```

writer-first 会在 NxRecorder 的阻塞 `O_WRONLY` 上死锁，禁止恢复该顺序。

### 6.3 启停握手

- `voice_start` 先调用 `audio_output_suspend(capture_generation, 3000)`。该原子命令排空待播、停止当前播放并完成 NxPlayer cleanup；未取得 SUSPENDED 回执时返回 `-EBUSY`，不得打开 `/dev/audio/pcm0c`。录音期间所有新 TTS submit 均被拒绝，不能用一次 cancel 加一次 IDLE 查询替代 suspend。
- `nxrecorder_recordinternal()` 返回 OK 后由服务置位 `writer_started`；capture worker 在此之前不得 read，在此之后以有界重试读取。服务只有收到首个非空 PCM 块后才回复 RECORDING。
- 首块硬 deadline 为 3 秒。期间只有 EOF/EAGAIN 或没有非空块时按 `stage=first_chunk` 回滚 recorder、reader 和 FIFO。
- capture worker 是 FIFO 的唯一 reader，并且不直接执行 TLS I/O。PCM chunk 通过有界内部队列交给 ASR worker；单个流式 ASR chunk write 的绝对 deadline 为 1 秒。队列拥塞或流式 ASR 失败时，采集继续写入 batch fallback，不能阻塞 FIFO reader。
- `voice_stop` 先置 `stop_requested`，再由同组 stop worker 调用 `nxrecorder_stop()` 使 writer 关闭。capture worker 继续读到 EOF，处理尾部 PCM 后退出；服务随后 join worker、release recorder、关闭 reader、unlink FIFO，最后发送 ASR end frame或执行 batch ASR。服务 task 不得在 worker 退出后第二次读取 FIFO。
- recorder stop、FIFO drain 和 capture cleanup 硬 deadline 为 5 秒；ASR 使用同一个 30 秒 `voice_stop` 总 deadline 的剩余时间。超时先关闭 ASR socket解除网络阻塞；NxRecorder worker 仍不退出时按 4.1 进入 UNHEALTHY，不把客户端超时谎报为“清理完成”。
- PTT 在所有成功、空文本、错误和重建路径中用同一 capture generation 调用 `audio_output_resume()`。新 PTT 服务启动时也必须解除上一 generation 遗留的 suspend；generation 不匹配的迟到 resume 无效。
- 快速 `voice_start`/`voice_stop` 是受支持场景，不允许因 NxRecorder 尚未进入 RECORDING 而永久 join。

### 6.4 状态

```text
STOPPED -> IDLE -> STARTING -> RECORDING -> STOPPING -> RECOGNIZING -> IDLE
                    |             |            |             |
                    +-------------+------------+-----------> ERROR
ERROR -> IDLE（下一次显式 start 执行一次全新初始化）
任一 operation worker 错过硬 deadline -> UNHEALTHY -> STOPPED
```

ASR 成功后返回 UTF-8 文本；空文本是有效结果，显示“未识别到语音”，不调用 LLM。

## 7. SGP30 单一采样服务

### 7.1 唯一测量所有者

将生产配置实际使用的 R528 vendor uORB kthread 收敛为唯一硬件测量入口：

- 服务在板启动注册后立即运行，不依赖是否已有 uORB 订阅者。
- 只有服务可以执行 `MEASURE_AIR_QUALITY`。
- 字符设备、CO2 uORB fetch、TVOC uORB fetch、环境工具和 UI 只能读取缓存快照，不得触发新测量；CO2 与 TVOC fetch 不能各测一次。
- active vendor driver 必须公开受支持的 48-bit serial getter，基线代码不得从日志解析 serial。
- 代码级回归测试必须确保生产路径中只有服务模块调用底层 measure 函数或测量 ioctl。

### 7.2 采样节拍

- active vendor driver 的 `0x2008 MEASURE_AIR_QUALITY` 响应等待从 1,000,000us 恢复为 Sensirion/仓内参考实现的 12,000us，并使用可调度 sleep，不能继续 `up_udelay()` 忙等 1 秒。
- 使用 `CLOCK_MONOTONIC` 的绝对 deadline，按 start-to-start 每秒发起一次测量；不能在 12ms 响应等待后再固定 sleep 1 秒。
- 某次超时后跳过错过的 deadline，不连续突发补采样。
- 一次测量尝试在同一锁内原子更新 attempt timestamp、update sequence、质量状态和最后错误；成功时同时更新 CO2eq、TVOC、sample timestamp 和 sample sequence。
- CO2eq 与 TVOC 必须来自同一次 I2C 响应，共享同一个 sample timestamp 和 sample sequence。

### 7.3 快照接口

```c
enum sgp30_quality_e {
    SGP30_QUALITY_WARMING_UP,
    SGP30_QUALITY_VALID,
    SGP30_QUALITY_SATURATED,
    SGP30_QUALITY_STALE,
    SGP30_QUALITY_IO_ERROR,
};

struct sgp30_snapshot_s {
    uint64_t update_sequence;
    uint64_t sample_sequence;
    uint64_t last_attempt_us;
    uint64_t sample_timestamp_us;
    uint16_t co2eq_ppm;
    uint16_t tvoc_ppb;
    enum sgp30_quality_e quality;
    int last_error;
    uint8_t consecutive_failures;
    bool has_sample;
    bool baseline_restored;
    bool humidity_compensated;
};

int sgp30_service_get_snapshot(struct sgp30_snapshot_s *snapshot);
int sgp30_service_wait_next(uint64_t after_update_sequence,
                            struct sgp30_snapshot_s *snapshot,
                            int timeout_ms);
```

`update_sequence` 在每次完成的测量尝试或可见状态变化后递增；`sample_sequence` 只在一对新数值成功写入时更新。失败时保留最后成功数值与 sample timestamp，消费者必须以 quality/`has_sample` 判断可用性，不能把 `update_sequence` 当作数值代次。

### 7.4 质量判据

- `WARMING_UP`：INIT、reset、服务重启或迟到基线应用后的前 15 个成功 1Hz 样本；首次测量前最多也保持 2.5 秒 WARMING_UP。
- `VALID`：CRC/I2C 成功，样本年龄不超过 2.5 秒，CO2eq 位于 400..59999ppm、TVOC 位于 0..59999ppb。
- `SATURATED`：TVOC 等于 60000ppb，或 CO2eq 等于 60000ppm。保留数值供诊断，但 LLM 只能说明“传感器已饱和，无法量化”。
- `STALE`：最近一次尝试没有错误，但最后成功样本年龄超过 2.5 秒，或 INIT 后 2.5 秒仍没有成功样本。
- `IO_ERROR`：最近一次测量发生 I2C、CRC、协议或范围错误；越界值使用 `-ERANGE`，保留上一个成功样本仅供诊断。

`sgp30_service_get_snapshot()` 在返回时按固定优先级重算 quality：最近一次尝试失败 -> IO_ERROR；否则无及时成功样本 -> STALE；否则成功样本计数少于 15 -> WARMING_UP；否则命中 60000 -> SATURATED；否则 VALID。初始 2.5 秒例外按 WARMING_UP。成功尝试清零 `last_error` 和失败计数。

连续 3 次测量失败后，服务执行一次传感器重新初始化并重新进入 WARMING_UP；两次 re-init 至少间隔 30 秒，失败分支仍按绝对 1Hz/退避 deadline 运行，禁止当前代码中的无 sleep 快速 reset。

### 7.5 基线与湿度补偿

- 基线文件固定为 `/data/ai_agent/sgp30_baseline.json`，version=1，字段为 48-bit sensor serial、`saved_at_unix_s`、CO2eq baseline、TVOC baseline 和 CRC32。CRC32 对上述字段的规范化键序列计算，不依赖 JSON 空白或字段顺序。
- 服务启动先解析候选文件并校验结构、CRC 和 serial。板上没有 RTC，只有 `ntpc_status().nsamples > 0` 才表示本次启动取得可信时间；不能用“年份大于某值”或 TLS 的强制设时替代。
- NTP 已同步时，在 INIT 后、首个 measure 前恢复不超过 7 天的候选基线；NTP 较晚同步时可在 INIT 后前 10 分钟内恢复一次，恢复后重新计 15 个 WARMING_UP 成功样本。超过窗口则本次启动不再迟到注入旧基线。
- SGP30 命令映射不对称：GET 返回 CO2eq、TVOC，SET wire 参数为 TVOC、CO2eq。文件字段与 ioctl 参数必须按名字显式映射，禁止发送结构体裸内存；两条命令分别做字节级回归。
- reset/re-init 后若内存中已有通过 serial、CRC 和年龄验证的基线，在下一次 measure 前重新应用；否则重新学习。
- 无恢复基线时，连续算法运行满 12 小时后首次保存；有恢复基线时连续运行满 1 小时后首次刷新，之后最多每小时一次。reset、re-init 或超过 2.5 秒的测量中断会重置对应连续运行计时。
- GET baseline 仍由唯一 sensor owner 执行；文件记录按值交给低优先级 work item，用同目录临时文件、`fsync()`、`rename()` 原子更新，YAFFS I/O 不得阻塞 1Hz 测量循环。
- 每 10 秒读取一次年龄不超过 30 秒、物理范围有效的 SHTC3 缓存，不得为补偿触发另一条同步传感器采集。绝对湿度按 `216.7 * (RH/100 * 6.112 * exp(17.62*T/(243.12+T))) / (273.15+T)` 得到 g/m3，四舍五入为 mg/m3 后调用 `SNIOC_SET_HUMIDITY`；driver 负责协议 fixed-point 编码。
- `humidity_compensated=true` 仅表示最近 30 秒内成功写入过有效补偿。缓存过期、计算越界或 ioctl 失败都置 false，但不得阻塞或改变 1Hz deadline。

### 7.6 单位契约

- 服务内部和产品 JSON 使用 `tvoc_ppb`。
- 通用 uORB `sensor_tvoc.tvoc` 的声明单位是 ppm，因此发布到该 topic 时除以 1000；环境快照读取后再明确转换为 ppb。
- UI、日志、Agent prompt 必须显示单位，CO2eq 必须称为“等效 CO2”。

### 7.7 消费者与 JSON 契约

`read_sgp30` 和 `diagnose_environment` 始终输出 `sgp30_quality`、`sgp30_usable`、`sgp30_update_sequence`、`sgp30_age_ms` 和 `sgp30_last_error`。只有 VALID 时，兼容字段 `co2eq_ppm`/`tvoc_ppb` 才作为可用于结论的数值输出；其他状态若已有样本，只在 `sgp30_raw_co2eq_ppm`/`sgp30_raw_tvoc_ppb` 中保留诊断值。

`ok` 表示工具/综合诊断命令成功执行，`sgp30_usable` 才表示空气质量可量化。UI 在非 VALID 状态显示 WARMING_UP、SATURATED、STALE 或 IO_ERROR，不得永久回填旧数字 cache。Agent 与内置 skills 只有在 VALID 时才能套用通风阈值；SATURATED 只给非量化警告，其余状态说明暂不可用。SGP30 不可用不能阻断温湿度、光照、接近和 LED 流程。

## 8. TLS 任务作用域

模块静态连接池不能再保存跨 builtin task 的 socket。设计采用显式 session：

```c
int vela_tls_session_init(struct vela_tls_session_s *session,
                          const char *host, const char *port);
int vela_https_request_session(struct vela_tls_session_s *session, ...);
int vela_tls_session_close(struct vela_tls_session_s *session);
```

规则：

1. session 初始化时复制并绑定唯一 `(host, port)`，live context 不得改绑。session 保存创建时的 `getpid()`；每次 request 和 close 都先校验 owner，不匹配时返回 `-EPERM`，且不得读取、关闭或 free 其他 task group 的 fd/context。
2. LLM 与 TTS 位于不同 origin，不能共享 session。`ask_llm` 创建只绑定 DeepSeek host 的 `llm_session`，LLM 完成后关闭；随后创建只绑定 Volc TTS host 的 `tts_session`，仅在该 host 的多个 TTS 分段间复用，返回前关闭。
3. PTT 服务若执行流式 ASR，使用自己 task group 和 ASR origin 绑定的 session，并在识别结束或服务重建时关闭。
4. 无显式 session 的简单调用使用单次连接并立即关闭。删除 direct command 对所有模块静态 socket pool 的依赖，不能在新 task group 中对旧 fd 调用 close-notify 或 close。
5. 每次 HTTPS 请求从 `CLOCK_MONOTONIC` 计算一个总绝对 deadline。DNS/connect/TLS handshake 合计最多 15 秒，写请求最多 15 秒，收到响应后的单次 read idle 最多 30 秒，包含允许重试在内的整次请求最多 120 秒；所有 `WANT_READ`/`WANT_WRITE` 循环都使用剩余时间，不能重新开始相对超时。
6. GET/HEAD 在连接级错误后可用全新 context 自动重试一次。POST 仅在尚未写出任何应用层字节时允许透明重试；一旦写出任意字节，除非调用者同时提供可去重 request ID 并显式标记 `retry_safe`，否则直接返回原错误，禁止可能重复计费或重复执行的重放。
7. 健康连接关闭时，TLS close-notify 最多等待 1 秒；握手、写、读或协议错误路径跳过 close-notify，直接关闭本 task group 拥有的 socket 并 free context。
8. `llm_test` 和 `ask_llm` 在进入网络调用前必须 `fflush(stdout)`。脱敏日志区分 `init`、`dns`、`connect`、`handshake`、`write`、`first_byte`、`read`、`done`，并记录 request ID、耗时和 rc；不得打印 API Key、Authorization 或响应中的敏感凭据。

## 9. 统一数据流

### 9.1 文本请求

```text
ask_llm
-> 获取环境快照和 SGP30 质量状态
-> 执行现有 LED 决策
-> 创建 DeepSeek origin-bound LLM session 并请求
-> 生成简短回答
-> 关闭 LLM session
-> 创建 Volc origin-bound TTS session，分段合成并写唯一 PCM
-> 提交音频服务并等待启动接受
-> 关闭 TTS session
-> NSH 返回，音频服务继续播放
```

### 9.2 PTT 请求

```text
voice_start
-> audio_output_suspend(capture_generation)，原子停止并拒绝新 TTS
-> PTT 服务启动并确认首个 PCM 块
-> NSH 返回 recording

voice_stop
-> PTT 服务停止、清理 FIFO、完成 ASR
-> audio_output_resume(capture_generation)
-> 返回识别文本
-> 复用文本请求的环境、LLM、LED、TTS 路径
```

### 9.3 环境读取

```text
SGP30 服务 1Hz 更新快照
-> env_housekeeper 读取快照
-> UI、diagnose_environment、Agent 使用同一 sequence
```

`diagnose_environment.ok` 表示诊断命令本身成功执行；空气质量是否可用于结论必须由独立的 `sgp30_usable` 判断，`sgp30_quality` 提供不可用原因。只有 `sgp30_usable=true` 时 Agent 才能使用 CO2eq/TVOC 数值阈值。SGP30 失败不得阻断光照、接近、温湿度和 LED 操作。

## 10. 错误处理与可观测性

所有日志使用统一字段：`service`、`request_id`、`state`、`stage`、`rc`。API Key、Token、Authorization 和完整凭据禁止输出。

| 子系统 | 阶段 | 行为 |
|---|---|---|
| 音频 | `service_start` | 条件等待就绪；失败一次自动重启，连续失败禁用自动播报 |
| 音频 | `queue_submit` | 返回明确错误，调用者删除未转移所有权的 PCM |
| 音频 | `setdevice` / `play_start` | 保存错误状态，删除 PCM，保留文字回答 |
| 音频 | `play_complete` | 删除 PCM，状态回到 IDLE |
| PTT | `fifo_create` / `fifo_open` | 完整打印路径与 errno，不再笼统返回 `-5` |
| PTT | `capture_start` / `first_chunk` | 超时回滚 recorder、fd 和 FIFO |
| PTT | `capture_stop` / `asr` | 使用同一总 deadline；所有退出路径按 generation 恢复音频；worker 超时则服务进入 UNHEALTHY |
| TLS | `init` / `dns` / `connect` / `handshake` | owner/origin 校验和 15 秒连接阶段 deadline；失败 context 在本 task group 直接释放 |
| TLS | `write` / `first_byte` / `read` / `done` | 15 秒写、30 秒 read idle、120 秒总 deadline；POST 写出字节后不透明重试 |
| SGP30 | `warming_up` / `saturated` / `stale` | 保留状态，不向 LLM输出确定空气质量结论 |
| SGP30 | `io_error` | 保留其他传感器和 LED 功能；连续 3 次失败才 reset |

## 11. 测试设计

### 11.1 红灯回归

新增或强化的测试必须在当前旧实现上失败：

1. 拒绝 `CAP_FIFO_PATH AGENT_DATA_DIR`，要求 `/dev/voice_cap.pcm`。
2. 要求删除 `audio_capture_run_fifo_probe()`，保留 reader-first 顺序。
3. 要求 one-shot `tts_speak()` 不直接持有 NxPlayer；播放必须提交给独立 task 服务。
4. 要求 `voice_start` 使用原子 SUSPEND，录音期间 submit 返回 `-EBUSY`，所有 PTT 退出路径按 generation RESUME。
5. 要求 PCM 使用唯一文件名，并由服务在完成、替换和失败后删除。
6. 要求 direct command 不使用跨 task 的静态 TLS socket pool；session owner/origin 不匹配返回 `-EPERM`，且不触碰 fd。
7. 要求 TLS deadline 使用同一单调时钟绝对截止点；POST 写出任何应用字节后不自动重试。
8. 要求 `llm_test`/`ask_llm` 在网络调用前刷新输出，并可观测全部 TLS 阶段。
9. 要求 SGP30 的 0x2008 响应等待为 12ms，生产代码只有一个测量入口。
10. 要求 CO2eq/TVOC 快照同 sequence、同 timestamp，并携带质量状态；getter 根据当前单调时钟重新计算 STALE。
11. 要求 JSON/UI/Agent 在 `sgp30_usable=false` 时不把 raw/cache 数值作为空气质量结论。

状态机和邮箱逻辑使用可在主机运行的小型 C harness 或现有测试框架验证，不只依赖字符串搜索。

### 11.2 回归套件

继续运行现有 voice、TTS、PTT、LED、UI 和 SGP30 Python 回归。旧的结构性测试若与新所有权模型冲突，应先改成能复现用户症状的测试，再改实现，不能为了通过而删除断言。

### 11.3 构建与打包

1. 完整构建 Gemini-S1 `nsh_minidisplay`。
2. 使用标准 R528 NAND 打包流程。
3. 校验 `image/nsh.fex` 与 `nuttx/vela.bin` SHA256 一致。
4. 记录镜像路径、大小、时间和 SHA256。

### 11.4 开发板验收

1. 连续执行 10 次 `llm_test` 和 10 次文本 AI 请求，无卡住、断开或失效 TLS 复用；日志每次均到达 `done` 或在 120 秒内给出明确失败阶段。
2. 每次回答可听；NSH 在提交播放后返回；新回答能中止旧播报。
3. 连续完成 3 次 `voice_start -> 说话 -> voice_stop`，得到 ASR 文本、环境决策、LED 动作和播报。
4. 执行一次快速 start/stop，确认不会死锁，FIFO 最终不存在。
5. `voice_start` 后出现首个非空 PCM 块；日志不再包含 Phase 21 probe 或 `/data/ai_agent/voice_cap.pcm`。
6. 冷启动检查 SGP30 前 15 秒为 `WARMING_UP`，随后按 1Hz 更新。
7. 验证 `VALID`、`SATURATED`、`STALE`、`IO_ERROR` 四种运行状态及 reset 后重新预热。
8. 在洁净空气中观察饱和值是否恢复；若长期保持饱和，转入污染、供电、模块真伪或损坏排查，不以软件伪造正常值。
9. 检查所有输出，确认无完整密钥或 Token。

## 12. 兼容性与迁移

- 用户命令保持不变：`ask_llm`、`voice_start`、`voice_stop`、`voice_status`。
- `voice_status` 增加 playback、capture、last stage/rc 字段。
- UI 保持现有布局，只将不可用空气质量显示为状态而不是旧缓存值。
- 启动时清理旧版 `tts_out_*.pcm` 和本服务命名空间下的孤儿文件。
- `/data` 继续用于普通 PCM、配置和基线文件；只有 FIFO 必须迁移到 `/dev`。
- Phase 21 A/B 探针在正式实现中删除，不能进入最终比赛镜像。

## 13. 实施边界与顺序

实现计划应拆成可独立验证的纵向步骤：

1. 先建立能判红的 capture path、TTS task lifetime、TLS task scope 和 SGP30 single-owner 测试。
2. 实现音频输出服务和 task-scoped TLS，验证连续文本请求与异步播报。
3. 修复 `/dev` FIFO 并将 direct PTT 收敛到采集服务，验证启停与 ASR。
4. 收敛 SGP30 单一 1Hz owner、快照和质量状态，再接入基线与湿度补偿。
5. 合并运行回归、构建、打包和开发板验收。

每一步只解决对应根因，不捆绑无关 UI 重构或完整 Agent daemon 改造。

## 14. 完成判据

设计完成后的固件必须同时满足：

- TTS PCM 能通过 SPK-L 完整播出，命令退出不会终止播放。
- 新回答可替换旧播报，临时 PCM 不泄漏。
- 连续 LLM/TTS 调用不跨 task group 复用 fd。
- TLS session 只用于创建时绑定的 origin，所有网络失败均在 120 秒总 deadline 内返回，POST 不发生不安全重放。
- PTT FIFO 在 `/dev`，三次完整启停及一次快速启停均成功。
- ASR 文本进入与文本命令相同的环境决策、LED 和播报路径。
- SGP30 只有一个 1Hz 测量所有者，快照带质量状态和统一单位。
- 不可信 SGP30 数据不会驱动确定性空气质量结论。
- 现有温湿度、光照、接近、LED、Wi-Fi、LLM 和 UI 功能无回归。
- 完整构建、打包、哈希校验和开发板验收全部通过。
