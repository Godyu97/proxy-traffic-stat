# proxy-traffic-stat

轻量级 `sing-box` 代理流量采集与 Top-10 统计查询工具，纯 C 实现，零第三方编译依赖，通过本地 SQLite 持久化统计结果，默认输出结构化 JSON 供 AI Agent 与自动化脚本调用，同时支持人类可读表格输出。

## 特性与架构

- **低内存常驻采集**：[`src/collector.c`](src/collector.c) 通过 HTTP/1.1 Keep-Alive 轮询 `sing-box` 本地 `clash_api`（`/connections`），使用固定容量开放寻址哈希表计算单连接流量增量并按 `(client_ip, user, target)` 聚合，systemd 限制内存上限为 `MemoryMax=15M`（`MemoryHigh=12M`）。
- **零头文件依赖 SQLite**：[`src/sqlite_dl.h`](src/sqlite_dl.h) 在运行时通过 `dlopen` 动态加载系统 `libsqlite3.so.0`，无需安装 `libsqlite3-dev`。
- **分层归档控制磁盘**：[`src/db.c`](src/db.c) 将当日明细写入 `daily_staging`；每日凌晨由定时器触发归档，将前一日数据按 `pair` / `client` / `target` 三个维度各保留 Top-10 至 `daily_archive`，清理已归档的 `daily_staging` 并裁剪超过 30 天的历史记录，配合 `auto_vacuum=INCREMENTAL` 与 `PRAGMA incremental_vacuum(64)` 回收空间。
- **只读 CLI 查询**：[`src/stat_cli.c`](src/stat_cli.c) 以 `SQLITE_OPEN_READONLY` 只读打开数据库，默认输出单行 JSON（包含错误响应），可选 `--human` 输出对齐表格。

## 目录结构

```text
.
├── Makefile
├── scripts/
│   ├── install.sh      # 配置 sing-box clash_api、编译安装、注册 systemd 与 logrotate
│   └── uninstall.sh    # 停止服务、移除 clash_api 片段并清理全部文件与数据
└── src/
    ├── collector.c     # 常驻采集器 & --archive-now 归档入口
    ├── db.c            # SQLite 建表、写入、Top-10 归档、清理与统计查询
    ├── db.h            # 数据结构与数据库接口定义
    ├── sqlite_dl.h     # libsqlite3.so.0 动态加载封装
    └── stat_cli.c      # proxy-traffic-stat 只读查询 CLI
```

## 运行环境要求

- Linux（需支持 systemd、POSIX socket 与 glibc/libdl）
- 编译依赖：`gcc`、`make`、`python3`
- 运行依赖：`libsqlite3.so.0`、`systemctl`
- 代理服务：[`scripts/install.sh`](scripts/install.sh) 默认适配 `/etc/v2ray-agent/sing-box` 目录结构（包含 `sing-box`、`conf/config.json` 与 `conf/config/` 分片目录）

## 编译与安装

仅编译二进制（产物为 `proxy-traffic-collector` 与 `proxy-traffic-stat`）：

```bash
make clean all
```

在目标服务器上以 `root` 执行一键安装：

```bash
bash scripts/install.sh
```

安装脚本会自动完成以下操作：

1. 生成随机 `CLASH_SECRET` 并写入 `/etc/proxy-traffic-stat/collector.conf`（权限 `600`）。
2. 从 `/etc/v2ray-agent/sing-box/conf/config.json` 解析各 inbound 的 `type/tag -> user` 映射并写入 `/etc/proxy-traffic-stat/inbound_users.tsv`。
3. 在 `/etc/v2ray-agent/sing-box/conf/config/99_clash_api.json` 启用 `127.0.0.1:19090` 的 `clash_api`；合并与校验配置前自动备份原 `config.json`，若失败则自动回滚并重启 `sing-box`。
4. 编译并安装二进制至 `/usr/local/libexec/proxy-traffic-collector` 和 `/usr/local/bin/proxy-traffic-stat`。
5. 初始化 `/var/lib/proxy-traffic-stat/stats.db`（权限 `644`，便于普通用户或 SSH 只读查询）。
6. 安装并启用以下 systemd 单元与 logrotate 规则：
   - `proxy-traffic-collector.service`（常驻采集服务，支持 `systemctl reload` 发送 `SIGHUP` 重载 `inbound_users.tsv`）
   - `proxy-traffic-archive.service` / `proxy-traffic-archive.timer`（每日 `00:05:00` 执行 `--archive-now`）
   - `/etc/logrotate.d/proxy-traffic-stat`（轮转 `/etc/v2ray-agent/sing-box/conf/box.log`）

## 使用方法

### 本地与远程查询（默认 JSON）

```bash
# 默认查询：最近 1 天（今日实时）按 (client_ip, user, target) 聚合 Top-10
proxy-traffic-stat

# 查询最近 7 天归档 Top-10（pair 视图）
proxy-traffic-stat --range 7d --view pair

# 查询最近 30 天归档 Top-10（按客户端汇总）
proxy-traffic-stat --range 30d --view client

# 查询今日按目标地址汇总 Top-10，输出人类可读表格
proxy-traffic-stat --range 1d --view target --human
```

通过 SSH 远程调用示例（请将 `<HOST>` 替换为实际服务器地址或 SSH 别名）：

```bash
ssh root@<HOST> "proxy-traffic-stat"
ssh root@<HOST> "proxy-traffic-stat --range 7d --view pair"
ssh root@<HOST> "proxy-traffic-stat --range 30d --view client"
ssh root@<HOST> "proxy-traffic-stat --range 1d --view target --human"
```

### CLI 参数说明

| 参数 | 可选值 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `--range` | `1d` \| `7d` \| `30d` | `1d` | 统计时间范围 |
| `--view` | `pair` \| `client` \| `target` | `pair` | 聚合视图维度 |
| `--human` | - | 关闭 | 输出对齐文本表格，而非 JSON |
| `--db` | 文件路径 | `/var/lib/proxy-traffic-stat/stats.db` | 指定 SQLite 数据库路径 |
| `-h`, `--help` | - | - | 显示帮助信息 |

### 统计口径与 JSON 输出说明

- **流量单位与方向**：
  - `rx_gb`：下行流量（`download`，服务端返回给客户端），按 `bytes / 1073741824.0` 四舍五入保留 2 位小数（GiB）。
  - `tx_gb`：上行流量（`upload`，客户端发出）。
  - `total_gb`：`rx_bytes + tx_bytes` 转换后的总流量，Top-10 排序依据为 `(rx_bytes + tx_bytes)` 降序。
- **视图维度（`--view`）**：
  - `pair`：按 `(client_ip, user, target)` 聚合。
  - `client`：按 `(client_ip, user)` 聚合（`target` 为 `null`）。
  - `target`：按 `target` 聚合（`client_ip` 与 `user` 为 `null`；其中 `target` 优先取 `metadata.host`，为空时回退为 `destinationIP:destinationPort` 或 `unknown`）。
- **时间范围口径（`--range`）**：
  - `1d`：查询今日 `daily_staging` 实时累积数据。
  - `7d` / `30d`：查询 `daily_archive` 中过去 7 天或 30 天内**已完成归档的历史自然日**（`stat_date < today`），`days_counted` 表示实际统计到的有效天数。

正常 JSON 返回示例：

```json
{"range":"1d","view":"pair","updated_at":"2026-12-17T14:50:00+08:00","days_counted":1,"top10":[{"rank":1,"client_ip":"203.0.113.10","user":"alice","target":"example.com","rx_gb":1.25,"tx_gb":0.18,"total_gb":1.43}]}
```

错误 JSON 返回格式（退出码 `1` 为运行时/数据库错误，`2` 为参数错误）：

```json
{"error":"db_unavailable","message":"failed to open statistics database"}
```

## 配置文件说明

`/etc/proxy-traffic-stat/collector.conf` 支持的配置项：

| 配置键 | 默认值 | 有效范围 / 说明 |
| --- | --- | --- |
| `CLASH_HOST` | `127.0.0.1` | `clash_api` 监听 IPv4 地址 |
| `CLASH_PORT` | `19090` | `clash_api` 端口 |
| `CLASH_SECRET` | 安装时随机生成 | `Bearer` 鉴权密钥 |
| `DB_PATH` | `/var/lib/proxy-traffic-stat/stats.db` | SQLite 数据库路径 |
| `INBOUND_USERS_PATH` | `/etc/proxy-traffic-stat/inbound_users.tsv` | `type/tag<TAB>user` 映射文件 |
| `POLL_MS` | `1000` | 轮询间隔毫秒数（限 `200`–`5000`） |
| `FLUSH_SEC` | `300` | 刷盘间隔秒数（限 `30`–`3600`） |

## 运维监控与卸载

### 查看内存与磁盘占用

在服务器本地执行（远程可通过 `ssh root@<HOST> "..."`）：

```bash
systemctl show -p MemoryCurrent proxy-traffic-collector
ps -eo pid,rss,comm | grep -E 'proxy-traffic|sing-box'
du -sh /var/lib/proxy-traffic-stat /usr/local/bin/proxy-traffic-stat /usr/local/libexec/proxy-traffic-collector
```

### 彻底卸载并恢复无 `clash_api` 的 `sing-box` 配置

```bash
bash /opt/proxy-traffic-stat/scripts/uninstall.sh
```

若在源码仓库目录中执行，也可运行：

```bash
bash scripts/uninstall.sh
```

卸载脚本会停止并移除 systemd 服务与定时器、备份当前 `config.json` 后删除 `99_clash_api.json` 并重新 `merge` / `check` / 重启 `sing-box`，随后清理二进制、logrotate 配置、`/etc/proxy-traffic-stat` 与 `/var/lib/proxy-traffic-stat`。
