# dm-rtier tracepoint 与 dmrt-trace 采集器

本文是 dm-rtier **P0** 观测链路的完整参考：内核 raw tracepoint、实例/会话
控制面、`dmrt-trace` 采集器、`events.bin`/`meta.json` 文件和测试契约。

> **本文里的 P0/P1 指功能交付优先级/阶段，不是故障严重度。**
> P0 是采集功能的第一阶段闭环：raw tracepoint + 实例/会话控制 + 采集器 +
> 文件/解码 + 测试，不包含聚合与 ML。P1 是后续的聚合/双位图阶段，当前版本
> 不支持 `agg`。仓库其他文档中的 P0/P1（审计问题严重度）是另一套语义，
> 不要与这里的阶段划分混用。

trace 是**只读观测路径**：不改变冷热决策、回收/提升策略或磁盘格式。
P0 只记录 **dispatch 和迁移决策**，不记录 I/O completion，也不宣称
`durable`/`reusable`。

## 1. 组成

```text
应用 I/O
   │
   ▼
rtier_map() ──dispatch 快照/发射──► rtier_dispatch tracepoint
   │
   ├─ promote/reclaim worker ─────► rtier_promote / rtier_reclaim tracepoint
   │
   ▼
/sys/kernel/debug/dm-rtier/instances/<id>/trace   (会话控制)
   │
   ▼
dmrt-trace ── per-CPU perf ring ──► events.bin + meta.json
                                          │
                                          └─ decode CSV
```

关键文件：

| 路径 | 作用 |
| --- | --- |
| `kernel/dm-rtier-trace-events.h` | `TRACE_EVENT` raw 定义 |
| `kernel/dm-rtier-trace-state.c` | 实例/会话、key、采样、发射区 |
| `kernel/dm-rtier-trace.c` | `CREATE_TRACE_POINTS` |
| `shared/dm-rtier-trace.h` | 归一化文件 schema |
| `tools/src/dmrt_trace.c` | collect/decode 实现 |
| `tests/integration/t45-tracepoint.sh` | 端到端契约测试 |

## 2. 编译开关

`RTIER_TRACE=y`（默认）：

- 内核编译 `dm-rtier-trace-state.o`、`dm-rtier-trace.o`；
- 创建每实例 debugfs 目录/trace 文件；
- 用户态构建 `dmrt-trace`；
- 安装/打包包含 collector 和 `dmrt-trace.8`。

`RTIER_TRACE=n` 是**预处理级删除**，不是运行时 `if (0)`：

- 不链接 trace 对象，模块中没有 `__tracepoint_rtier_*` 等符号；
- 不含 trace 字段、实例目录、会话状态；
- `--disable-trace` 不构建 `dmrt-trace`；安装/卸载/打包要清理旧二进制；
- `tests/integration/t09-source-hygiene.sh` 检查 `nm` 符号和零警告。

构建入口：

```sh
# 内核（默认 y）
make
make RTIER_TRACE=n
make tools RTIER_TRACE=n

# 只构建用户态
cd tools && ./autogen.sh && ./configure --disable-trace && make
```

`install.sh`/`scripts/dkms-install.sh` 会把该值写进 DKMS 的 `MAKE[0]`，
避免安装 y 模块却跑了 n 构建，或反过来。

## 3. 实例与会话控制

### 3.1 debugfs 布局

```text
/sys/kernel/debug/dm-rtier/instances/<instance_id>/
    dev       第一个底层设备的 major:minor（不是 DM 设备号）
    label     展示用标签
    active    仅当前 active DM table 为 1
    trace     0600 会话控制文件
```

`dev` 目前登记**第一个底层设备**（cache/SSD）的 major:minor。它不是
DM 设备的 major:minor，因此 `--target` 只做 label 的唯一匹配便利入口；
同一 label 存在多个 active 实例时 collector 必须报歧义并拒绝启动，可靠
入口是显式 `--instance-id N`。

### 3.1.1 如何找到 instance-id

`instance-id` 不是 DM 设备号（`dm-N`）、不是磁盘 label、也不是
`dev` 里的 `major:minor`。它就是 `instances/` 下的目录名。列出当前 target：

```sh
sudo sh -c 'for d in /sys/kernel/debug/dm-rtier/instances/*; do
    [ -d "$d" ] || continue
    echo "instance=$(basename "$d") label=$(cat "$d/label") dev=$(cat "$d/dev") active=$(cat "$d/active")"
done'
```

示例：

```text
instance=7 label=dmr-50026B7682583C96 dev=7:1 active=1
instance=9 label=dmr-50026B7682583C96 dev=7:2 active=1
```

- `instance=7` 就是 `--instance-id 7`；
- `label` 相同不代表是同一个实例，这也是 `--target LABEL` 会报歧义的原因；
- `active=0` 时 collector 不能采集；
- target 删除/重建后 instance-id 可能变化，采集前重新读取；
- `instances/` 为空通常是 `RTIER_TRACE=n`、模块未加载或没有 active target。

debugfs 文件操作只在单次 read/write 期间持有 `debugfs_file_get()/put()`；
空闲 collector fd 不绑定 target 生命周期。dtr 先关闭入口，再等待进行中的
文件操作和后台发射生产者归零，最后取消 lease work 并释放状态。

### 3.2 session 状态机

```text
off ──prepare(T,mode)──► prepared ──activate(T)──► active
                                                     │
                                             heartbeat(T)
                                                     │
                                     stop(T) / suspend/delete
                                                     ▼
                                                 stopping
                                                     │ 排空已进入发射区生产者
                                                     ▼
                                                  drained
                                                     │ off(T)
                                                     ▼
                                                    off
```

- `token` 同时是 `session_id`；每次 `prepare` 递增该实例的
  `session_generation`。
- `stop` 先进入 `stopping`，只等待**已经进入发射区**的生产者，不等待完整
  map；排空后进入 `drained`。
- `off` 必须带正确 owner token、且状态为 `drained`；不带 token、token
  错误或仍有生产者时失败。
- `suspend`/reload/delete 会触发 `set_active(false)`；若 collector 不再
  heartbeat/stop，lease 到期回收 `stopping`/`drained` 会话，避免实例永久
  `-EBUSY`。
- 状态字符串形如 `state active session <id> generation <n> ...`；
  `final_seq` 只在 `drained` 且 session/generation 匹配时可信。

### 3.3 fast key、keyed generation 与 off 顺序

全局 static key 只表示“某个 target 在采集”，不是“当前 target 在采集”。
每实例另有只读 `dispatch_fast`：

- 未采集实例在取实例锁、`ktime_get_ns()`、完整快照和生产者引用之前早退；
- 该标志只用于早退；真正发射仍在状态锁下复核
  `mode/session/generation`。

会话 active、每实例 `keyed`、全局 active 计数和 static key 的转换由同一把
全局锁串行化；`keyed` 记录 generation，stop/off 解锁后继续撤销 key 前复验
同一 generation，旧 stop 不能关闭新会话的 key。`off` 先设置
`off_in_progress`、取消本会话 lease，再复验 owner/generation 清会话，之后
才允许下一轮 `prepare`。

## 4. raw tracepoint ABI

### 4.1 发现方式

collector **不假设** C 结构体布局。启动时读取：

```text
/sys/kernel/tracing/events/dm_rtier/<event>/format
/sys/kernel/tracing/events/dm_rtier/<event>/id
```

按 `format` 解析每个自定义字段的 `offset`/`size`/`signed`，并与本版本
期望的字段名、数量、宽度、signed 逐项校验；`common_*` 字段跳过。raw
布局差异直接失败，不会静默按错偏移解码。

### 4.2 事件与字段

三个 raw event 都带公共前缀：

```text
u64 instance_id
u64 session_id
u64 session_generation
u64 event_seq
```

`rtier_dispatch` 追加：

```text
u64 dispatch_ts_ns
u32 chunk, u32 block, u32 nr_blocks
u8 op, u8 status, u16 flags
```

`rtier_promote` 追加：

```text
u64 request_id
u32 chunk, u32 src_zone, u32 dst_zone
u64 bytes
u32 heat   /* units vary by event; see the note below */
s32 score
u64 meta
```

`heat` 的口径分三类，不能跨类直接比较：

- **扫描决策事件**：`SCAN_CANDIDATE`、`SCAN_SKIP_HEAT_MIN`、`SCAN_SKIP_COOLDOWN`、
  `SCAN_SKIP_NOT_SMR`、扫描侧 `GATE_REJECT` 使用本轮扫描的**折半前**热度，
  可互相比较；
- **swap 决策事件**：`SWAP_ATTEMPT`、`SWAP_VETO` 使用候选的**折半后**热度，
  与受害侧同口径（用于 `hot - victim > margin`），不可与扫描决策事件直接比较；
- **worker/ghost/enqueue 等事件**：使用发射时 `READ_ONCE(promote->heat[chunk])`
  的**活数组快照**，与当轮扫描快照也不保证同值。

`rtier_reclaim` 追加：

```text
u64 request_id
u32 chunk, u32 src_zone, u32 dst_zone
u64 bytes
u32 weight
u64 meta
```

`meta` 是打包字段，避免超过 tracepoint 参数上限：

```text
bits  0..15  retry (u16)
bits 16..23  action (u8)
bits 24..31  origin (u8)
bits 32..39  reason (u8)
bits 40..47  status (s8, two's complement)
```

collector 解码时拆出这些字段并显式小端写文件。

### 4.3 dispatch 状态

`rtier_dispatch` 记录的是 **dispatch 尝试**，不是完成状态。每个通过采样并
成功进入发射区的 `rtier_map()` 尝试记录一条，包括提前返回：

| status | 名称 | 含义 |
| --- | --- | --- |
| 0 | OK | target 接受本次 dispatch（含内联完成） |
| 1 | KILL | dying 设备或未对齐 bio |
| 2 | REQUEUE | chunk work 入队失败 |
| 3 | EMPTY_FLUSH | 空写 preflush |
| 4 | REMAP | 零长度非写 remap |

`op`：0=READ、1=WRITE、2=DISCARD、3=WRITE_ZEROES、4=FLUSH、5=OTHER。
`flags` 当前只有 bit0=`DMRT_F_FUA` 可见信息。

map 路径在入口先做实例 fast 检查和 `sample:N` 采样；只有抽中的请求才在
提前返回之前快照 instance/session/generation、时间戳、操作和范围。
`dm_accept_partial_bio()` 之后再更新拆分后的范围。chunk work 调用返回后
只用快照 + 返回码发射，**绝不再读 bio/bio-context**，因为内联完成可能已经
推进/结束了 bio。文件里的 `ts_ns` 是入口 `dispatch_ts_ns`，不是 perf 发射
时间；被采样淘汰的 bio 不取快照、不读时钟。

归属在入口确定：发射时尝试 pin 同一三元组；会话停止/generation 变化/实例
切换即丢弃，不编号、不转挂新会话。

## 5. 采样、event_seq 与丢失

`event_seq` 是 per-session、跨所有事件类型和 CPU 的全局序号，从 1 开始。
只有实际发射的事件才分配序号并计入 `final_seq`。

`sample:N`：

- dispatch 在实例 fast 检查之后、实例锁/时钟/完整快照/生产者引用之前采样；
- 被采样淘汰的 bio 不分配序号，不算空洞；
- 抽中的 dispatch 使用 `pre_sampled`，进入发射区时不再二次采样；
- promote/reclaim 目前在发射区采样；采样语义相同，但采样成本已落在
  发射路径上。

`stop` 返回的 `final_seq` 是实际发射事件总数。collector 按**全会话**汇总
校验，不能按每 CPU 子序列判断缺口（CPU0 收 1,3、CPU1 收 2 是合法的）。
`PERF_RECORD_LOST` 的 payload `lost` 累加；只有 `final_seq == records` 且
1..final_seq 全部收到，才算可信完整尾部。

测试钩子 `tier_debug_trace_drop_last` 让下一条事件“编号但不写 ring”，用于
构造尾部丢失；仅测试使用。

## 6. 迁移事件

### 6.1 request 身份

- 每个入队/执行中的迁移请求有稳定 `request_id`（不是 chunk 号），重试复用；
- request 保存创建时的 `session_id`/`generation`，旧请求不会把事件记到
  新会话；
- 迁移决策（scan/gate/veto 等）也带 request_id 或 0，并记录
  `origin/reason/status`；
- 实例生命周期内 request_id 不因 `prepare` 重置。

### 6.2 promote action

| action | 名称 | 含义 |
| --- | --- | --- |
| 0 | ghost_submit | ghost 命中直接置 PROMOTING 并入队 |
| 1 | ghost_skip_promoting | ghost 条目已在 promoting |
| 2 | ghost_skip_cooldown | ghost 条目在冷却窗 |
| 3 | scan_candidate | 老化扫描选出的 top-K 候选 |
| 4 | scan_skip_cooldown | 扫描侧 per-chunk 冷却跳过 |
| 5 | scan_skip_not_smr | 非 SMR 常驻，跳过 |
| 6 | scan_skip_heat_min | 热度低于门槛，扫描跳过 |
| 7 | gate_reject | 提升门拒绝 |
| 8 | swap_attempt | swap 候选已选 |
| 9 | swap_veto | 热差否决 swap |
| 10 | enqueue | 入队成功 |
| 11 | enqueue_fail | 入队失败 |
| 12 | start | worker 开始复制 |
| 13 | retry | -EINTR/active 重试 |
| 14 | map_published | 映射已在内存发布（**非 durable**） |
| 15 | abort | 复制放弃 |
| 16 | give_up | 请求放弃/目标已消失 |

在同一个持续 active 的 trace 会话内，且 target 未进入 suspend/dtr/删除/
dying 时，发过 START 的 promote 请求必须以 `MAP_PUBLISHED` 或 `GIVE_UP`
结束：-EINTR 重试耗尽补同 request_id 的 `GIVE_UP`（reason=EINTR），目标已
达成/源已不是 SMR 的冗余请求也补 `GIVE_UP`。以下生命周期边界/显式例外不
保证逐请求终态：
- collector stop/off 或 session 切换：旧 session 的未决请求不会再有事件；
- suspend/reload：trace 在 promote quiesce 之前停用，排队请求保留到恢复，
  仍绑定旧 session_id/generation，不能补进旧会话；worker 的 active-zone
  suspend 返回和 -EINTR 后 suspend 返回都不补终态；
- dtr/删除目标：`rtier_promote_dtr()`/quiesce 丢弃队列与 workqueue；设备
  dying 时 worker 直接返回，均不逐请求发终态；
- 运行期 `tier_enable` 关闭触发的 `rtier_promote_drain()`：排队请求被静默
  清空，由 `drained` 计数代表，不逐请求发终态（显式 target-side 例外）。

### 6.3 reclaim action

| action | 名称 | 含义 |
| --- | --- | --- |
| 0 | candidate | 选出 victim |
| 1 | start | 开始复制/回收 |
| 2 | copy_done | 复制完成（bytes 取 invalidate 前源 weight） |
| 3 | retire | `unmap + retire` 已执行（**尚不可复用**） |
| 4 | error | copy/bitmap/flush 失败 |
| 5 | reuse | shadow 零拷贝驱逐，bytes=0 |

已发 START 的请求在无目标 zone（ENOSPC）或最终 metadata flush 失败时，
必须发同 request_id/session/chunk 的 `DMRT_RA_ERROR` 终端事件；flush 错误
埋点使用请求建立时的局部身份快照，不从可能已改成 bzone 的 rzone 借用。
空 zone 的 retire 事件在真正 unmap/retire 之后发射。buffer merge 和只读救援
分支同样发 START，成功发 RETIRE、失败发 ERROR，不允许只留 CANDIDATE 的
“在途”请求。

P0 **不**声称 durable/reusable：

- `map_published` 只表示映射已在内存发布；
- `retire` 只表示已 unmap/retire，不表示 metadata flush 已持久化、也不表示
  可以立即重新分配；
- 真正的持久化边界和可复用状态留待后续格式扩展。

## 7. 用户态 collector

### 7.1 命令与选项

```sh
dmrt-trace collect [--target NAME | --instance-id ID] --out DIR \
    [--mode access|sample:N] [--duration SEC] [--rings PAGES] \
    [--allow-version-mismatch]

dmrt-trace decode FILE
```

| 选项 | 默认 | 说明 |
| --- | --- | --- |
| `--target NAME` | — | 按唯一 debugfs label 选 active 实例 |
| `--instance-id ID` | — | 按数字实例 id 选；可靠入口 |
| `--out DIR` | 必填 | 新/空目录；独占锁 |
| `--mode` | `sample:16` | `access`=全量，`sample:N`=1/N |
| `--duration SEC` | 10 | 采集时长；信号/early stop 可提前结束 |
| `--rings PAGES` | 64 | 每 CPU 每事件 perf ring 页数，必须是 2 的幂 |
| `--allow-version-mismatch` | 否 | 只放宽来源信息，不绕过文件 schema |

当前 P0 打开**全部 online CPU**；`--cpus` 仅为兼容解析，尚未用于过滤。
`--target` 与 `--instance-id` 至少给一个且**不能同时给**。`agg` 不接受。

先列出实例（`instance=` 后的数字就是 `--instance-id`）：

```sh
sudo sh -c 'for d in /sys/kernel/debug/dm-rtier/instances/*; do
    [ -d "$d" ] || continue
    echo "instance=$(basename "$d") label=$(cat "$d/label") dev=$(cat "$d/dev") active=$(cat "$d/active")"
done'
```

示例：

```sh
# 直接采集 60s，全量 dispatch
sudo dmrt-trace collect --instance-id 7 \
    --out /var/log/dmrt/run-$(date +%s)-$$ --mode access --duration 60

# 1/16 采样，输出 CSV
sudo dmrt-trace collect --target dmr-50026B7682583C96 \
    --out /tmp/dmrt-run --mode sample:16 --duration 30
dmrt-trace decode /tmp/dmrt-run/events.bin > /tmp/dmrt-run/events.csv
```

### 7.2 权限与依赖

需要：

- root 或足够的 debugfs/perf 权限；
- 可写的 `/sys/kernel/debug/dm-rtier/instances/<id>/trace`；
- `perf_event_open` 权限（通常 root）；
- tracefs 可读的 `events/dm_rtier/*/format`/`id`；
- 模块 `RTIER_TRACE=y` 且已加载，实例 active。

debugfs 只读时 collector 显式失败，不会自行 remount 宿主；t45 在只读
debugfs 下会 SKIP。

### 7.3 启动顺序

1. 解析/校验 `--target`/`--instance-id`，歧义或找不到直接失败；
2. 校验/创建输出目录并加独占锁（**先锁后查**旧档）；
3. 打开 debugfs `trace`，读 state；
4. 计算 token（pid+monotonic），`prepare <token> <mode>`，读回并确认
   generation/session；
5. 读三个 event 的 `format`/`id`，校验字段；
6. 从 `/sys/devices/system/cpu/online` 解析 CPU 集合；
7. 对每个 online CPU × 三个事件打开 perf event、mmap ring、设置 filter：
   `instance_id == ... && session_id == ... && session_generation == ...`；
8. 全部 ring 就绪后统一 `PERF_EVENT_IOC_ENABLE`，再 `activate <token>`；
9. 创建 `events.bin`（O_EXCL）、写文件头、进入 200ms 轮询 drain；
10. 每轮检查 hotplug、heartbeat；异常走 finalize。

任何 CPU/事件 ring 失败都中止，不接受“部分 fd 成功”。

### 7.4 停止与 finalize

```text
stop <token>
  → 读 trace：state == drained、session/generation 匹配
  → 读 final_seq
  → PERF_EVENT_IOC_DISABLE
  → drain 所有 ring
  → off <token>
  → 校验 records/lost/seq 集合
  → 写 meta.json
```

suspend/delete/lease 过期时 heartbeat/stop/off 可能失败；collector 不直接
退出，而是尽量 drain 已映射 ring。只有 `drained`、token、generation 匹配
才采信 `final_seq`；否则写 `final_verified=false`、
`tail_unverified=true`，并保留部分档。`early_stop` 记录提前结束原因。

尾部校验：

- `final_seq` 缺失或归属不可信 → `tail_unverified`；
- `final_seq != records` → `tail_unverified`；
- 1..final_seq 有缺口/重复 → `tail_unverified`；
- `PERF_RECORD_LOST` payload 非零 → `tail_unverified`；
- 合法 0 条记录不标丢失。

ring 解析按 `data_head - data_tail` 逻辑剩余量校验每条 record；record 可
跨 ring 尾部，必须两段拷贝。`data_tail` 的 release barrier 在发布 store
之前。`PERF_RECORD_THROTTLE`/UNTHROTTLE 是通知，不携带事件；真正的丢弃由
LOST payload 计数。

### 7.5 输出目录与 meta.json

`events.bin` 和 `meta.json` 位于 `--out`：

```text
DIR/
  .dmrt-trace.lock        独占锁（退出时删除）
  events.bin              归一化事件
  meta.json               采集元数据
```

`--out` 必须是新目录或空目录；collector **先**用 O_EXCL 锁文件独占，再
检查已有 `events.bin`/`meta.json`。已有档案/锁时拒绝启动，不覆盖旧档，
也禁止并发 collector 混写。events.bin 先 fsync/close；meta 先写
`.meta.json.tmp.<pid>`、fsync，再用不覆盖的 link 原子发布，最后 fsync
目录。

`meta.json` 示例：

```json
{
  "instance_id": 7,
  "session_id": 123456789,
  "session_generation": 3,
  "mode": "sample:16",
  "final_seq": 12345,
  "final_verified": true,
  "records": 12345,
  "lost": 0,
  "tail_unverified": false,
  "early_stop": false,
  "start_mono_ns": 123456789000000000,
  "end_mono_ns": 123456849000000000,
  "format_hash": "0x0123456789abcdef",
  "srcversion": "ABC123...",
  "allow_version_mismatch": false,
  "file_schema_version": 1
}
```

字段说明：

| 字段 | 含义 |
| --- | --- |
| `instance_id` | 采集的 debugfs 实例 |
| `session_id` | owner token |
| `session_generation` | 每次 prepare 递增 |
| `mode` | access 或 sample:N |
| `final_seq` | stop 采信的最终事件数；不可信时为 0 |
| `final_verified` | stop 状态/session/generation/终值全匹配 |
| `records` | 实际解码/写入的记录数 |
| `lost` | PERF_RECORD_LOST payload 累加 |
| `tail_unverified` | 部分档/尾部丢失/序号缺口 |
| `early_stop` | suspend/delete/heartbeat 失败等提前结束 |
| `start_mono_ns`/`end_mono_ns` | 事件/采集单调时钟边界 |
| `format_hash` | 三份 raw format 文本与事件名的 FNV-1a 组合（来源追溯） |
| `srcversion` | 运行中 `dm_rtier` 模块 srcversion |
| `allow_version_mismatch` | 用户是否允许来源信息不一致 |
| `file_schema_version` | `events.bin` 文件 schema 版本 |

**来源信息与 schema 分离**：`format_hash`/`srcversion` 只用于追溯来源，
不参与 `file_schema_version`/`body_size`/`len` 的兼容性判断；
`--allow-version-mismatch` 不能绕过这些文件 schema 校验。

### 7.6 decode

```sh
dmrt-trace decode DIR/events.bin > events.csv
```

输出每条记录一行，带 `record,type=<dispatch|promote|reclaim>,seq=...,cpu=...,ts=...`
前缀和对应 `dispatch`/`promote`/`reclaim` 字段；`op`/`status`/`action`/`origin`/
`reason` 以符号名输出（未知值打印 `UNKNOWN`），promote/reclaim 的 `status` 是
（负）errno（0 输出 `OK`），常见值打印成 `-EIO` 这类名字、其余保留数字。
例外：`action=ENQUEUE_FAIL` 是入队决策事件，`status` 固定为 0，失败类别由
`reason`（`CACHE`/`RECLAIM`/`QUEUED`/`FULL`/`OTHER`）表达；不要把它的
`status` 当 errno 读。未知类型、长度不符、截断、短文件头/记录头/body 都非零
退出。解码器只按文件 `file_schema_version`/body 宽度/`len` 校验，不重新读取
raw format。

## 8. 文件格式

`shared/dm-rtier-trace.h` 是文件 schema 的单一来源；所有值显式小端：

文件头 64B：

```text
u32 magic           "DMRT" = 0x54524d44
u16 file_version    DMRT_FILE_SCHEMA_VERSION (1)
u16 header_size     64
u32 flags           0
u32 endian          0x01020304
u64 instance_id
u64 session_id
u64 session_generation
u64 start_mono_ns
u64 end_mono_ns
u32 max_record_size 256
u32 reserved        0
```

记录头 40B：

```text
u16 type            1=dispatch, 2=promote, 3=reclaim
u16 len             含记录头的总长
u32 flags
u64 ts_ns
u32 cpu
u32 reserved
u64 instance_id
u64 event_seq
```

body 固定宽度：dispatch 16B、promote 42B、reclaim 38B。body 不重复记录头/
文件头已有的 instance/session/ts/seq。`len` 必须等于
`DMRT_REC_HDR_SIZE + body_size(type)`；未知 type、长度不符、截断都失败。

## 9. 与 P0 范围有关的限制

- 只记录 dispatch 和迁移决策，不记录 completion/最终 I/O 状态；
- 不声称 durable/reusable；`map_published`/`retire` 只表示内存/映射状态；
- 不提供聚合（`agg`）；P1 聚合/双位图等能力未实现；
- `sample:N` 是**采样**，不是无损抽样；统计意义上的频率需结合 `mode`；
- `--target` 依赖唯一 label；多 active 同 label 必须用 `--instance-id`；
- 性能开销未做严格基准；正式训练/仿真前应先按目标 workload 采样验证。

## 10. 测试与验证

`tests/integration/t45-tracepoint.sh` 覆盖：

- 实例/会话 prepare/activate/stop/drained/off、错误 token、lease；
- 旧 stop 不撤销新会话 key；
- `--target` 歧义拒绝与 `--instance-id`；
- 输出目录独占、已有 archive/并发 collector 拒绝；
- dispatch 两段式、32 写/读的真实数量、EMPTY_FLUSH；
- `sample:16` 的选择子集与 final_seq==records；
- suspend/delete 提前 finalize、tail_unverified、lease 回收；
- KILL 死亡路径、尾部丢失检测；
- 真实 promote/reclaim 迁移事件（candidate/start/copy-done/retire、
  ghost submit/start/map-published）和 `format_hash`/`srcversion` 元数据。

`tests/unit` 钉住 `shared/dm-rtier-trace.h` 的文件头/记录头/body 尺寸；
`t09` 检查 `RTIER_TRACE=n` 无 tracepoint 符号和双构建零警告。

## 11. 排查

| 现象 | 检查 |
| --- | --- |
| 找不到实例 | `ls /sys/kernel/debug/dm-rtier/instances`；模块是否 y/loaded |
| `--target` 歧义 | 同一 label 多 active；改用 `--instance-id` |
| debugfs 只读 | `mount \| grep debugfs`；t45 会 SKIP，collector 显式失败 |
| perf 权限失败 | root/cap_perfmon；检查 `/proc/sys/kernel/perf_event_paranoid` |
| ring/filter 打开失败 | 检查 tracefs `format`/`id`，CPU online 集合 |
| `final_verified=false` | 采集期间 suspend/delete/heartbeat 失败或 stop 未 drained |
| `tail_unverified=true` | 查看 `lost`/`records`/`final_seq`；可能 ring 不够或测试钩子 |
| 文件无法 decode | 检查 schema 版本、长度、是否截断；`--allow-version-mismatch` 不修 schema |

## 12. 参考

- `tools/README.md` 的 `dmrt-trace` 用法
- `tests/integration/t45-tracepoint.sh`
- 内部设计文档 `CONSTRAINTS.md`「十五、tracepoint 与采集器」与 `TODO.md`
  阶段五十三（不随发布导出）
