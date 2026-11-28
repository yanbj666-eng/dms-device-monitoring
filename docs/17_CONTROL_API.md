# 17. 本机控制接口

> E1 · 2026-11-28 · 扩展需求：让本机程序（例如语音 AI 助手的 MCP 桥）在受控条件下下发设备命令、确认告警。默认关闭。

## 1. 定位与边界

- 只做两类操作：下发 Start / Stop / Reset / SetParameter，确认告警。查询类需求直接只读 SQLite（docs/06），本接口不提供查询。
- 不绕开既有机制。命令进入 `DeviceManager::sendCommand`，由会话校验状态与未决命令，照常走 ACK/超时并写入 commands 表；告警确认进入 `AlarmEngine::acknowledge`，由引擎裁决并写入 alarms 表。路径与界面按钮完全相同。
- 只监听 127.0.0.1，不对局域网开放。

## 2. 启用

在运行根的 `config/app.ini` 中配置：

```ini
[control]
enabled=true
port=9700
token=<16–128 位，只含字母、数字、_、->
```

取值规则见 docs/15 §4。令牌应随机生成（例如 32 位十六进制），只保存在运行根的 app.ini，不写进代码，不提交到 Git。修改后重启生效。

## 3. 线程与生命周期

- `ControlServer` 与 DeviceManager、AlarmEngine 同住 IO 线程：无 parent 构造 → `moveToThread(ioThread)` → 在 ioThread `started` 槽里调用 `start()`，保证 QTcpServer 在所属线程创建。
- 请求信号和结果信号都解析为直连。会话是否受理、告警确认是否命中，都能在本类发出请求信号的调用栈内同步得知。界面经 queued 连接发起的操作不会落进这个识别窗口，不会被误认成接口请求的结果。
- 退出时随 IO 线程 `deleteLater`。退出序列停止会话时，未决命令以 Cancelled 终结，连接仍在时照常回复。

## 4. 协议

- TCP、UTF-8，一行一个 JSON 对象，以 `\n` 结尾；单行上限 4096 字节，超限回复 `too_long` 并断开。
- 同时最多 4 个连接，超出回复 `too_many_clients` 并断开。
- 每个请求必须带 `token`；可带 `id`（任意 JSON 值），响应原样回显。
- 成功：`{"ok":true,...}`；失败：`{"ok":false,"error":"<代码>","message":"<说明>"}`。

### 4.1 ping

```json
{"id":1,"op":"ping","token":"..."}
{"api_version":1,"id":1,"ok":true}
```

### 4.2 command

```json
{"id":2,"op":"command","token":"...","device":"sim-tcp-02","command":"Stop"}
{"ack_status":0,"id":2,"ok":true,"result":"Succeeded"}
```

- `command`：Start / Stop / Reset / SetParameter，大小写不敏感。
- SetParameter 必须带 `sample_period_ms`，取 100–1000 的整数（协议 §4.2），越界在入口拒绝，不发帧。
- 会话受理后等终态再回复：设备 ACK，或会话的 ACK 超时（≤2000ms）；本接口另设 5000ms 兜底。
  - 设备拒绝：`{"ok":false,"error":"command_not_succeeded","result":"Rejected","ack_status":2}`；
  - 超时、取消、本地发送失败：`result` 分别为 TimedOut / Cancelled / Failed，可能带 `detail`。
- 会话不受理（设备不存在、不在 Online/Degraded、已有未决命令、不可写）：`not_accepted`，`message` 为 DeviceManager 给出的原因。
- 同一设备上一条经本接口下发的命令还没结束：`busy`。界面发起的命令不受这一限制，由会话自身"每设备一个未决命令"兜底。

### 4.3 ack_alarm

```json
{"id":3,"op":"ack_alarm","token":"...","device":"sim-tcp-03","code":"THRESHOLD_HIGH","metric_id":1}
{"id":3,"ok":true}
```

- `code`：THRESHOLD_HIGH / THRESHOLD_LOW / DATA_STALE / PROTOCOL_CRC / COMM_LOST；`metric_id` 为 0–4，0 表示设备级告警。
- 确认该键最近一条未确认记录，活跃或已恢复均可，与界面确认同语义（LLD §6）。
- 没有记录或已确认：`not_found`（引擎对这两种情况保持静默，接口把静默翻译成明确结果）。

### 4.4 错误代码

| error | 含义 |
|---|---|
| unauthorized | 令牌缺失或不匹配 |
| bad_request | 不是 JSON 对象，或字段缺失、类型、范围错误 |
| unknown_op | 不支持的 op |
| not_accepted | 会话不受理 |
| busy | 该设备上一条接口命令未结束 |
| command_not_succeeded | 已受理，但终态不是 Succeeded（看 `result`） |
| result_timeout | 兜底时间内没拿到终态，执行结果未知 |
| not_found | 没有可确认的告警 |
| too_long / too_many_clients | 资源上限，随后断开 |

## 5. 安全约束

- 只绑定 127.0.0.1；令牌定长比较；每个请求记录设备、操作与结果，日志不记录令牌。
- 白名单只有 4 个协议命令和告警确认，没有配置修改、文件、进程或查询类操作。
- 本机任何持有令牌的进程都能调用。令牌只放在运行根的 app.ini；怀疑泄露时更换令牌并重启。
- "该不该执行"由调用方负责。面向大模型的调用方必须先取得人工确认，例如语音助手先复述操作、等用户明确同意后再调用。

## 6. 调用示例（Python）

```python
import json, socket

def call(request, token, port=9700):
    request = {**request, "token": token}
    with socket.create_connection(("127.0.0.1", port), timeout=6) as s:
        s.sendall(json.dumps(request).encode("utf-8") + b"\n")
        return json.loads(s.makefile(encoding="utf-8").readline())

call({"id": 1, "op": "command", "device": "sim-tcp-02", "command": "Stop"}, token="...")
```

## 7. 测试

- `tst_controlserver`：只监听回环、令牌、畸形请求、命令受理与按 seq 关联终态、会话拒绝、busy、兜底超时、来源隔离、告警确认命中与未命中、超长行、连接上限。
- `tst_config`：`[control]` 默认关闭、取值映射、启用时的令牌校验、非法取值。
- 端到端：配合模拟器手工验证，观察界面曲线、commands 表与告警面板。
