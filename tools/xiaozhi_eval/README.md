# 小智语音调用评测

这套工具评估小智听完口令后，是否把合适的动作和参数交给 App 或 Claw Agent，以及用户要等多久。每条 WAV 开启独立的设备语音会话。主机只发送 PCM，预期答案和原文留在主机上。

板端保留 Opus 编码、网络、小智云端识别、工具选择以及 MCP 握手和 `tools/list`。测试固件关闭本地唤醒，不订阅麦克风。所有 `tools/call` 在真实业务分发前被拦截。目录探索由固定的 [App 目录](../../components/lua_modules/lua_module_xiaozhi/src/xiaozhi_eval_apps.json) 应答，包含 Dino、Flappy Bird 和像素工坊。状态查询返回 `stopped`。第一条业务请求收到 Mock 回执后结束会话，App 不启动，Agent 不接收任务。测试范围不包含声学环境、唤醒、业务执行或最终播报。

## 测试板

只在可信测试网络中使用。测试接口允许上传语音并查看最近一次转写和调用参数。语音通过设备原有配置发给小智服务。请选用专用设备和可以用于测试的语料，在运行前完成配网和小智绑定，保持服务开启。避免多人同时使用同一块板。

先按 [板卡指南](../../application/edge_agent/boards/espressif/esp_mosaico/README.md) 和 [工程构建指南](../../.agents/build-and-test.md) 准备 ESP-IDF、BSP、Board Manager 和该板可正常编译的 sdkconfig。以下命令从仓库根目录开始，使用独立的构建目录和配置。

```bash
cd application/edge_agent
mkdir -p build_xiaozhi_eval
cp sdkconfig build_xiaozhi_eval/sdkconfig
export ESP_BMGR_ASSIST_PREFLIGHT=0
idf.py -B build_xiaozhi_eval -D SDKCONFIG="$PWD/build_xiaozhi_eval/sdkconfig" menuconfig
idf.py -B build_xiaozhi_eval build
```

在 **App Config → Native Services** 中开启 `CONFIG_APP_XIAOZHI` 和 `CONFIG_APP_XIAOZHI_EVAL` 后保存。确认固件分区布局和板上系统匹配并备好原固件。对已经使用相同布局和系统镜像的开发板，可用 `idf.py -B build_xiaozhi_eval -p "$PORT" app-flash` 仅更新主应用。结束测试后恢复原应用。普通构建默认关闭评测开关，不注册评测接口。

## 准备口令

以下命令在仓库根目录运行。使用 Python 3.10+ 和 PyYAML。自备 WAV 时只需要 PyYAML。

```bash
python3 -m pip install PyYAML
python3 -m unittest discover -s tools/xiaozhi_eval
```

[cases.yaml](cases.yaml) 包含 8 对 App 和 Agent 近似意图、4 个对照场景，每个场景有两种说法。每个音色一个目录，按场景和从 1 开始的序号命名，如 `melo/A03-1.wav`。录音使用 16 kHz、单声道、16 位有符号小端 PCM WAV，每条最长 15 秒。程序预检整批音频，拒绝静音和错误格式，裁去最后一个绝对幅值达到 256 的采样点之后的静音。文件开头的静音保留。建议先试听录音，并固定同一份音频做版本比较。

也可以下载 [sherpa-onnx 的中英双语 MeloTTS 模型](https://github.com/k2-fsa/sherpa-onnx/releases/download/tts-models/vits-melo-tts-zh_en.tar.bz2)，解压后离线生成 WAV。合成只读取口令文本。每次合成可能存在差异，请复用已生成的文件。

```bash
python3 -m pip install sherpa-onnx numpy
python3 tools/xiaozhi_eval/audio.py --model /path/to/vits-melo-tts-zh_en --out /tmp/melo
```

## 执行与复核

将 `BOARD` 设置为可访问测试板的 HTTP 地址。结果目录应为空或尚未创建。

```bash
export BOARD=http://192.168.1.42
python3 tools/xiaozhi_eval/run.py --board "$BOARD" --wav /tmp/melo \
    --only A03-1,G03-1,N01-1 --out /tmp/xz-smoke
python3 tools/xiaozhi_eval/run.py --board "$BOARD" --wav /tmp/melo \
    --seed 42 --save-audio --out /tmp/xz-full
python3 tools/xiaozhi_eval/score.py /tmp/xz-full
```

`--only A03` 选择整个场景。`--wav` 可重复指定不同名称的目录。`--repeat 3` 重复三轮，两个音色全量运行共 240 条。`--seed` 固定各轮随机顺序。重复播放只能反映同一输入的稳定性。服务端的历史上下文是否保留由小智服务决定。

- `report.html` 是可离线打开的报告。筛选预期路由和失败样本，展开查看原话、转写、预期、实际参数及查询顺序。可选的 `--save-audio` 会在结果目录保存注入音频，报告仅对哈希匹配的 WAV 提供回放。
- `results.csv` 与 `summary.json` 分别提供逐条评分和聚合统计。单独运行 `score.py` 直接使用结果目录内的 `cases.yaml` 和 `traces.jsonl` 重新评分，无需连接设备。
- `traces.jsonl` 在每条会话结束时立即写入，含实际发送的 PCM 哈希、固件版本、启动标识、会话编号和原始调用。请按语音记录的敏感程度保管。

## 计时和判分

`POST /api/xiaozhi/eval` 接收 `application/octet-stream` 格式的裸 PCM。一次只允许一个会话，忙时返回 409。主机通过 `GET /api/xiaozhi/eval` 轮询，用 `boot_id` 和 `generation` 防止串样。主机不自动重发 POST。重启、串样、配对或主机等待超过 65 秒时停止批次并保留已采集的数据。

板端按 60 ms 一帧发送 960 个采样点，末帧补零并继续发送静音供云端断句。板端单调时钟记录注入开始、最后一个保留采样点、首次非空转写、回复结束和各工具请求，单位为微秒。所有体验延迟从最后一个保留采样点起算，扣除末帧补零，不包含 HTTP 上传、轮询和建连时间。时间证据缺失时留空。

| 指标 | 口径 |
| --- | --- |
| 路由正确率 | 首个业务工具名正确的次数除以应调用次数 |
| 调用命中率 | 工具名和动作均正确的次数除以应调用次数 |
| 参数准确率 | 全部参数通过的次数除以调用命中次数 |
| 完整命中率 | 工具、动作、参数全部正确的次数除以应调用次数 |
| 误触发率 | 对照组发生业务请求的次数除以有效对照数。明确禁止探索的查询违规单列 |
| 延迟 | 按最近秩法给出样本数和 P50、P90、P95。另报 2、5、10 秒内完整命中率 |
| 成对命中率 | 同一对意图、说法序号、音色和轮次下，两条均完整命中的比例。缺一侧时跳过该对 |

`apps.list`、`apps.describe`、`apps.status` 只记作探索。首个其他动作即定案，包括无效请求。注入结束后观察 15 秒。没有业务动作时，必须有非空转写和完整 TTS 结束信号才能认定未调用。超时保留在分母中，采集错误和注入不完整在矩阵中单列并排除出有效样本。

App 严格比较 ID、命令、字段类型、值和多余改动。色值忽略大小写和开头的 `#`，纯色和完整坐标允许等价默认值。Agent 的 `text` 按 `must_convey` 逐项检查，`checks` 中的正则列表需同时满足。这是规则近似，同义词、否定、前后矛盾和识别错误需要结合原话、转写及实际请求复核。
