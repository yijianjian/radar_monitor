# 多雷达Linux管理程序

## 需求
构建Linux程序通过交换机与多台雷达通信。
- 雷达初始状态: IP=192.168.10.160, TCP端口=2105, UDP OOB广播=255.255.255.255
- 按物理插入顺序分配IP: 192.168.10.1, 192.168.10.2, ...
- 拔出再插回: 通过序列号识别，保留原IP
- 修改OOB目标: 255.255.255.255 → 192.168.10.233
- 退出时恢复所有雷达初始状态
- **温度心跳监控**: 每隔N秒采集所有已配置雷达的温度，写入CSV文件

## 心跳监控规格

### 参数
| 参数 | 默认值 | 说明 |
|------|--------|------|
| 采集间隔 | 60秒 | 通过命令行 `-i <秒>` 配置，如 `./radar_monitor -i 30` |
| 文件名 | `temperature_log_YYYY-MM-DD_HH-MM-SS.csv` | 每次启动创建新文件（含启动时间戳） |
| 最大雷达数 | 动态 | 按实际已配置雷达数量动态增减列数 |

### CSV 文件格式
```
# M01: 192.168.10.1 SN:K1A2B3C4
# M02: 192.168.10.2 SN:radar-2
时间,M01,M02
2026-05-14 15:00:00,41.8,51.2
2026-05-14 15:01:00,42.1,0
```

### 规则
- **M编号对应IP**: M01→192.168.10.1, M02→192.168.10.2, ... (按IP后缀升序)
- **声明区**: CSV头部以 `#` 行为每一列声明雷达IP和序列号，仅开头声明一次
- **离线雷达**: 不可达时在对应列填 `0`
- **无序列号**: 声明区显示生成的ID如 `radar-1`
- **列数**: 按实际已配置雷达数量动态增减（非固定12列）
- **心跳启动**: 程序启动即自动开始

## 通信协议 (来自 Logic_ETH.c)
- 命令通道: TCP端口2105
- 消息格式: JSON-RPC 2.0 (BASIC模式: 裸JSON + \r\n)
- 关键方法:
  - device/queryInfo  — 读取参数 (identity.serial, motor.frequency 等)
  - settings/set      — 修改配置 (connectivity.network.ipv4.address 等)
  - settings/get      — 读取配置
  - settings/persist  — 保存到闪存
  - device/reboot     — 重启雷达
- 修改IP: settings/set → connectivity.network.ipv4.address
- 修改OOB: settings/set → transport.oob.targetAddress
- 读取温度: device/queryInfo → rangefinder.receiver.temperature
- **不要修改 transport.oob.targetPort** (保持出厂默认)

## 命令示例
### 读取雷达实时转速
发送: {"jsonrpc":"2.0","method":"device/queryInfo","params":{"entry":"motor.frequency"},"id":1}
返回: {"jsonrpc":"2.0","result":15.5,"id":1}

### 读取雷达温度
发送: {"jsonrpc":"2.0","method":"device/queryInfo","params":{"entry":"rangefinder.receiver.temperature"},"id":1}
返回: {"jsonrpc":"2.0","result":41.8,"id":1}

## 项目结构
radar_monitor/
├── Makefile
├── src/
│   ├── main.c           # 入口、信号处理、主循环、发现线程、命令行参数解析
│   ├── protocol.h/c     # JSON-RPC消息构建/解析 (jansson)
│   ├── radar_conn.h/c   # TCP短连接 (connect→send→recv→close)
│   ├── radar_pool.h/c   # 雷达池管理、IP分配、序列号映射、恢复
│   └── heartbeat.h/c    # 温度心跳监控、CSV文件生成
└── test/
    └── test_protocol.c  # 协议单元测试

## 程序工作流程
1. 启动 → 解析命令行参数(-i 间隔秒数) → 加载radar_map.txt映射文件 → 开启发现线程 → 开启心跳线程
2. 发现线程: 轮询192.168.10.160:2105 → 获取序列号/lot → 分配IP → 配置 → persist → reboot → 验证
3. 心跳线程: 每隔N秒 → 查询所有已配置雷达的温度 → 写入CSV文件
4. 命令: query/list/discover/restore/help/quit
5. 退出: pool_restore_all恢复所有雷达 → 退出

## 编译运行
sudo apt install libjansson-dev
cd radar_monitor && make && make test

# 默认心跳60秒
./radar_monitor

# 指定心跳间隔（秒）
./radar_monitor -i 30

# 查看命令行帮助
./radar_monitor -h

## 程序配置

### 编译时常量 (src/radar_pool.h)
修改网络参数需重新编译（`make`）：

| 宏 | 默认值 | 说明 |
|---|---|---|
| `RADAR_DEFAULT_IP` | `"192.168.10.160"` | 雷达出厂 IP，发现线程轮询此地址 |
| `RADAR_DEFAULT_OOB` | `"255.255.255.255"` | 雷达出厂 OOB 目标（广播） |
| `RADAR_HOST_IP` | `"192.168.10.233"` | 主机 IP，雷达 OOB 数据发往此地址 |
| `RADAR_PORT` | `2105` | TCP 命令端口 |
| `MAX_RADAR_COUNT` | `254` | 最大雷达数量 |
| `RADAR_MAP_FILE` | `"radar_map.txt"` | 序列号→IP 映射持久化文件 |

### 运行时常量 (src/radar_pool.c)

| 宏 | 默认值 | 说明 |
|---|---|---|
| `REBOOT_WAIT_SLEEP` | `8` | 雷达 reboot 后等待秒数 |
| `CMD_RETRIES` | `5` | 每条命令最大重试次数 |
| `CMD_RETRY_DELAY` | `1` | 重试间隔秒数 |

### 其他编译时常量

| 文件 | 宏 | 默认值 | 说明 |
|---|---|---|---|
| `main.c` | `DISCOVER_INTERVAL_SEC` | `3` | 发现线程轮询间隔 |
| `radar_conn.c` | `CONNECT_TIMEOUT_SEC` | `3` | TCP 连接超时 |
| `radar_conn.c` | `RECV_BUFFER_SIZE` | `4096` | 接收缓冲区大小 |

## 命令发送方式

### 方式一：同一终端交互（推荐）

程序在前台运行，直接在终端输入命令：

```
$ ./radar_monitor -i 30
=== Radar Monitor ===
Heartbeat interval: 30s

Discovery and heartbeat threads started. Type 'help' for commands.
> list
> query 192.168.10.1 motor.frequency
> quit
```

按 `Ctrl+C` 或输入 `quit` 退出。

### 方式二：后台运行 + FIFO 管道

```bash
# 创建命名管道（仅需一次）
mkfifo /tmp/radar_cmd

# 后台启动程序，从管道读取命令
./radar_monitor -i 30 < /tmp/radar_cmd &
# 或在 tmux/screen 中启动

# 从另一个终端发送命令
echo "list" > /tmp/radar_cmd
echo "query 192.168.10.1 motor.frequency" > /tmp/radar_cmd
echo "quit" > /tmp/radar_cmd
```

**注意**：通过 FIFO 发送命令后，必须发送 `quit` 让程序正常退出恢复雷达。如果直接 `kill`，退出恢复逻辑不会执行，雷达将保持在修改后的 IP。

### 方式三：前台管道

```bash
echo -e "list\nquery 192.168.10.1 motor.frequency\nquit" | ./radar_monitor -i 30
```

注意命令会立即全部执行，不会等待发现完成。

## 已知注意事项
1. 网络连通性: Linux VM需要桥接到192.168.10.x网段
2. 雷达序列号为空: 部分雷达未烧录序列号，程序fallback到lot号，都为空则生成 "radar-N"
3. TCP连接重试: 雷达的TCP server一次只accept一个连接，命令间已添加延迟(1秒)应对
4. OOB端口: 不修改transport.oob.targetPort，保持出厂默认
5. 退出恢复: 所有已配置雷达在程序退出时恢复IP→192.168.10.160, OOB→255.255.255.255
6. 必须用 `quit` 或 `Ctrl+C` 退出，直接 `kill -9` 不会恢复雷达
