# ESP32-S3 传感器节点（协议 v1 设备端）

DMS 通信协议 v1（[docs/05](../../docs/05_PROTOCOL_SPEC.md)）的设备端实现。节点通过开发板自带的 USB 转串口接入 `dms_monitor`，上报真实传感器数据，并执行 DMS 下发的命令。

## 硬件与接线

开发板：ESP32-S3 DevKitC 兼容板（N16R8，CH343 USB 转串口）。传感器：BMP280 模块（3.3V 版），10k 旋转电位器模块。

| 模块引脚 | 开发板引脚 | 说明 |
|---|---|---|
| BMP280 VCC | 3V3 | 不要接 5V |
| BMP280 GND | GND | |
| BMP280 SCL | GPIO5 | I²C 时钟 |
| BMP280 SDA | GPIO4 | I²C 数据 |
| BMP280 CSB、SDO | 不接 | 模块默认走 I²C；地址 0x76/0x77 由固件自动探测 |
| 电位器 VCC | 3V3 | 不要接 5V，GPIO 不耐 5V |
| 电位器 GND | GND | |
| 电位器 OUT | GPIO6 | ADC1 通道 5；ADC2 与 Wi-Fi 冲突，不用 |

GPIO35~37 被芯片内置 PSRAM 占用，不能用来接外设。

## 协议映射

| 项目 | 实现 |
|---|---|
| 链路 | UART0（GPIO43/44，经板载 CH343 引出的 COM 口），115200 8N1 |
| 心跳 | 每 1000 ms 一帧；停止采集后照常发送 |
| 遥测 | 默认每 1000 ms 一帧，包含温度（°C）、气压（kPa）、电压（V），均为 float32；单个传感器失败时只发其余指标，从不发空遥测 |
| 电压 | 旋钮 0~3.3V 按 15V 满量程换算，模拟"经分压电阻测量一路 12V 电源" |
| 转速 | 没有对应硬件，不发；DMS 侧用 `metrics` 声明只有 1~3 号指标（见下文） |
| 时间戳 | 0（节点没有校准过的时钟，由 DMS 记录接收时间） |
| 命令 | Start、Stop、Reset、SetParameter（param_id=1，100~1000 ms），每条都回 ACK；参数非法回 2，未知命令回 1，结构不完整直接丢弃 |
| 重复请求 | 同一 Seq 且内容相同，直接返回上次结果，不重复执行；同一 Seq 但内容不同，回 2 拒绝；上位机静默 5 秒以上视为新会话，清空缓存 |
| Reset | 恢复默认 1000 ms 周期并开始遥测（模拟器的默认周期是 100 ms，两者不同） |

日志改走芯片原生 USB 口（USB-Serial/JTAG），UART0 只传协议帧。想看日志就把第二根线插到板子的另一个 USB 口。复位时 ROM 会在 UART0 打印一段启动信息，DMS 的解码器会把它当作乱码跳过。

## 构建与烧录（ESP-IDF v5.1.x）

在 ESP-IDF 终端（例如 EIM 创建的 PowerShell 快捷方式）中执行：

```powershell
cd firmware\esp32s3-node
idf.py set-target esp32s3
idf.py build
idf.py -p COM5 -b 921600 flash
```

## PC 上的单元测试

`dms_crc32.c` 和 `dms_frame.c` 不依赖 ESP-IDF，可以在 PC 上直接对照协议文档 §5 的固定测试向量做测试。在 VS 开发者命令行中执行：

```bat
cd firmware\esp32s3-node
mkdir build-host
cl /nologo /W4 /WX /utf-8 /I main /Fo:build-host\ /Fe:build-host\test_frame.exe test\host\test_frame.c main\dms_crc32.c main\dms_frame.c
build-host\test_frame.exe
```

## 串口一致性检查

不需要 DMS，直接通过串口逐项验证心跳、遥测和每一条命令路径（共 14 项）：

```powershell
python tools\serial_check.py COM5
```

运行前先关掉占用该串口的程序，比如 DMS。

## 接入 DMS

在运行根的 `config/devices.json` 中添加：

```json
{
  "id": "esp32-node-01",
  "name": "4号设备（ESP32实物）",
  "enabled": true,
  "transport": "serial",
  "port_name": "COM5",
  "baud_rate": 115200,
  "data_bits": 8,
  "parity": "none",
  "stop_bits": 1,
  "flow_control": "none",
  "metrics": [1, 2, 3],
  "alarm_rules": [
    {"metric_id": 1, "low": 5.0, "high": 30.0, "hysteresis": 0.5},
    {"metric_id": 2, "low": 85.0, "high": 118.0, "hysteresis": 1.0},
    {"metric_id": 3, "low": 10.0, "high": 14.0, "hysteresis": 0.2}
  ]
}
```

`metrics` 声明本节点只提供温度、气压、电压。DMS 只检查这三项是否按时更新，不会因为没有转速而把设备判为 Degraded 或报转速 DATA_STALE。不写 `metrics` 时 DMS 按四项检查。

温度上限设为 30°C，用手捏住 BMP280 就能触发告警；把旋钮拧到 10~14V 以外，会触发电压告警。

## 验证记录（2026-12-03，Windows 10 + ESP-IDF v5.1.4）

- PC 单元测试：编码结果与协议文档的心跳、遥测测试向量逐字节一致；CRC 校验值正确；解码器在乱码、半包、粘包、坏帧和组帧超时下都能恢复。
- 串口一致性检查：14/14 通过（心跳和遥测每秒 1 帧，500 ms 周期实测平均 502 ms，Reset 后 998 ms）。
- 接入 DMS：打开 COM5 后 133 ms 进入在线状态；旋钮在 8.7V 时触发"电压低于下限"告警；通过本机控制接口下发 Stop、Start、SetParameter，设备均回 ACK，结果为 Succeeded。
- 首次接入时发现：DMS 默认每台设备都提供 4 个指标，本节点接入约 3 秒后会因为没有转速进入 Degraded，并报转速 DATA_STALE。DMS 随后增加了 `metrics` 字段，配置 `[1, 2, 3]` 后不再出现，复测记录见下一条。
- 复测：运行根 `devices.json` 给本节点加上 `"metrics": [1, 2, 3]` 后重启 DMS，节点约 0.7 秒进入在线，之后持续观察 2.5 分钟一直是 Online；数据库里重启后本节点 0 条告警，温度、气压、电压各约每秒入库 1 条。同时接入的 3 台模拟设备不写 `metrics`，仍按四项检查，状态和告警正常。
