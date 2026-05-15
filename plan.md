# 多雷达Linux管理程序 - 实现计划

## Context

需要构建一个 Linux 程序，通过交换机与多台雷达实时交互。雷达初始状态均为 `192.168.10.160:2105`（TCP）和 UDP OOB 广播 `255.255.255.255`。程序需要按物理插入顺序重新分配 IP（`192.168.10.1` 起），并在退出时恢复雷达初始状态。

## 协议分析（来自 Logic_ETH.c）

- **命令通道**：TCP 端口 2105，支持两种帧格式
  - **BASIC 模式**：裸 JSON + `\r\n`（我们采用此模式，简单可靠）
  - COMPOSITE 模式：netstring 头 + CRC16 + JSON + `\r\n`
- **OOB 数据流**：UDP，目标地址/端口可配置
- **关键 JSON-RPC 方法**：
  - `device/queryInfo` — 读取参数（序列号、转速等）
  - `settings/set` — 修改配置（IP、OOB目标等）
  - `settings/get` — 读取配置
  - `settings/persist` — 保存到闪存
  - `device/reboot` — 重启雷达
- **修改IP**：`settings/set` → `connectivity.network.ipv4.address`
- **修改OOB目标**：`settings/set` → `transport.oob.targetAddress`

## 项目结构

```
radar_monitor/
├── Makefile
├── src/
│   ├── main.c              # 入口、信号处理、主循环
│   ├── protocol.h          # JSON-RPC 消息构建/解析
│   ├── protocol.c          # 协议实现
│   ├── radar_conn.h        # 单雷达TCP连接管理
│   ├── radar_conn.c        # 连接、发送、接收
│   ├── radar_pool.h        # 多雷达池管理
│   └── radar_pool.c        # 发现、IP分配、状态恢复
└── test/
    └── test_protocol.c     # 协议单元测试
```

## 依赖

- **jansson** — JSON 构建/解析（`apt install libjansson-dev`）
- 标准 POSIX socket、pthread、signal

## 核心模块设计

### 1. protocol.c — JSON-RPC 消息构建

```c
// 构建请求 JSON 字符串
char* protocol_build_request(const char* method, json_t* params, int id);
// 解析响应，提取 result
json_t* protocol_parse_response(const char* response);
// 构建 settings/set 请求（设置IP、OOB等）
char* protocol_build_settings_set(const char* entry, json_t* value, int id);
// 构建 device/queryInfo 请求
char* protocol_build_query(const char* entry, int id);
```

### 2. radar_conn.c — 单雷达 TCP 连接

```c
// 连接雷达：TCP connect → 发送 JSON-RPC → 接收响应
// 每个操作是一次完整的短连接（雷达accept一次只处理一个连接）
int radar_send_command(const char* ip, int port, const char* request, char** response);
```

流程：
1. `socket()` → `connect()` 到 IP:2105
2. `send()` 发送 JSON + `\r\n`
3. `recv()` 接收响应（以 `\r\n` 分隔）
4. `close()` 断开

### 3. radar_pool.c — 雷达池管理

**状态机**：
```
新雷达插入 → [发现] → 查询序列号 → [分配IP] → 配置 → 持久化 → 重启 → [在线]
雷达拔出 → [离线]（保留IP映射）
雷达插回 → [发现] → 查询序列号 → [匹配已有IP] → 恢复配置 → [在线]
```

**数据结构**：
```c
typedef struct {
    char serial[64];        // 雷达序列号（唯一标识）
    char ip[16];            // 分配的IP地址
    bool online;            // 是否在线
} radar_entry_t;

typedef struct {
    radar_entry_t* radars;
    int count;
    int next_ip_suffix;     // 下一个可用IP后缀（1, 2, 3...）
    pthread_mutex_t lock;
    char mapping_file[];    // 序列号→IP 持久化文件
} radar_pool_t;
```

**IP分配策略**：
- 新雷达：分配 `192.168.10.{next_ip_suffix}`，`next_ip_suffix++`
- 已知序列号：复用之前的IP
- 持久化映射到 `radar_map.txt`，程序重启不丢失

### 4. main.c — 主程序

**启动流程**：
1. 加载序列号→IP映射文件
2. 启动发现线程（轮询 `192.168.10.160:2105`）
3. 进入命令循环（用户输入）
4. 注册 SIGINT/SIGTERM 处理

**命令示例**（readme.txt 中的例子）：
```
> query 192.168.10.1 motor.frequency
雷达 192.168.10.1 转速: 15.5 Hz

> list
在线雷达: 192.168.10.1 (SN: ABC123), 192.168.10.2 (SN: DEF456)
```

**退出流程**（SIGINT/SIGTERM）：
1. 对每个已配置雷达：恢复 IP → `192.168.10.160`
2. 恢复 OOB 目标 → `255.255.255.255`
3. `settings/persist` → `device/reboot`
4. 清理退出

**发现线程**：
1. 尝试 TCP connect 到 `192.168.10.160:2105`
2. 成功 → 发送 `device/queryInfo` 获取序列号
3. 查找映射表 → 新雷达分配IP / 旧雷达复用IP
4. 发送 `settings/set` 设置 IP、OOB 目标地址和端口
5. `settings/persist` → `device/reboot`
6. 等待雷达重启 → 在新IP验证连接
7. 加入在线雷达池
8. sleep 后继续轮询（发现下一台）

## 实现顺序

1. **protocol.c** — JSON消息构建和解析（可独立测试）
2. **radar_conn.c** — TCP连接、发送、接收
3. **radar_pool.c** — 雷达池管理、IP分配、持久化
4. **main.c** — 主程序、信号处理、命令行接口
5. **test/** — 单元测试

## 验证方案

1. 编译：`make`
2. 单元测试：`make test && ./test_protocol`
3. 实际测试（需要雷达硬件）：
   - 启动程序 `./radar_monitor`
   - 插入第一台雷达 → 观察到IP变为 `192.168.10.1`
   - 插入第二台雷达 → 观察到IP变为 `192.168.10.2`
   - 命令 `query 192.168.10.1 motor.frequency` → 返回转速
   - 拔出 `192.168.10.2` → 再插回 → IP仍为 `192.168.10.2`
   - Ctrl+C 退出 → 所有雷达恢复初始状态
