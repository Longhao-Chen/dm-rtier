# 状态观测与转储协议

本文是 `dm-rtier` 观测面的**逐字段权威规格**，覆盖两路输出：

1. 内核 `rtier_status()` 生成的 `dmsetup status` 字符串（`dmradm --status`
   解析它），含一个 append-only 的 debug 扩展段；
2. `dmradm --dump` 的**只读、lenient、不修复**离线转储（人类输出与 `--json`
   同源）。

面向脚本、监控、解析器作者，以及 `dmr_status.c` / `dmr_dumpfmt.c` 与内核
`rtier_status()` 的维护者。**事实以代码为准**：本文所有段名、token 顺序、
发射条件均逐段对照 `dm-rtier-target.c` 的 `rtier_status()`（约 1854–2149 行）
与用户态解析/转储实现，发现文档摘要与代码不一致处已就地注明
「代码为准」。

> 术语约定：**cache zone**（常规/SSD 设备上的随机写缓冲与元数据区）、**顺序数据区
> （seq，含硬件 seq + 常规区）**、**chunk**、**写指针（wp，仅硬件 seq 有）**、
> **回收（reclaim）**、**提升（promote）**、**影子（shadow）**、**检查点（ckpt）**、
> **字节汇总**。

---

## 一、两条观测面

| 观测面 | 入口 | 性质 | 位置 |
| --- | --- | --- | --- |
| 在线（live） | `dmsetup status <dm>` / `dmradm --status` | 内核 `STATUSTYPE_INFO` 字符串，运行时状态与累计计数 | `rtier_status()`（`dm-rtier-target.c`） |
| 离线（offline） | `dmradm --dump` | 只读扫描磁盘元数据与设备环境，`--json` 同源 | `dmr_dump.c` / `dmr_dumpfmt.c` |

两者分工：

- **在线**回答「此刻 target 在干什么」：zone 占用、ckpt、discard、mblock 缓存、
  逐设备 reclaim、总权重、分层门、提升、影子、bio 热路径、chunk work、path B。
  解析不到新段只打警告不失败（新旧内核模块兼容）。
- **离线**回答「磁盘上放着什么」：geometry、两个超级块 + tertiary、checkpoint
  slots、chunk 映射表、逐 zone 表、派生统计、设备/模块环境。

`--dump` 的关键语义（lenient、只读、不修复）：

- **损坏照常输出、标注 `INVALID`，exit 0**：`--dump` 不是 `--check`，损坏元数据
  仍产出完整报告，逐处标注 `INVALID`。
- **只有完全没有 rtier 元数据才失败**：`dmr_dump()` 在 locate 之后检查三份超级块
  是否有任一 `DMR_MAGIC`，全无则打印 `no rtier metadata found` 并 exit 1
  （`dmr_dump.c`）。
- **两份元数据不一致只报告、不修复**：two-set diff（块级 / 映射 / 位图）打印为
  `reported only, NOT repaired`，dump 不写任何字节（t23 §2 断言 generation 与
  divergence 都存活）。
- **在线底层设备 dump 打 torn-read 警告**：`dump_check_online()` 检测设备被 DM
  设备持有，打印 `device %s is held by DM device %s: the target may be live,
  read-back can be inconsistent (torn data)`（`dmr_dump.c`），仍 exit 0。

---

## 一·五、STATUSTYPE_TABLE（`dmsetup table` 的 ctr 配置回显）

除「在线（STATUSTYPE_INFO）」与「离线（`--dump`）」两条观测面外，还有第三面：
**`STATUSTYPE_TABLE`**——`dmsetup table` 输出的 target 配置行，供 `dmsetup reload`
往返使用。

```
0 <sectors> rtier <cache> <zoned> [<key>=<value> ...]
```

- **格式**：前两个是设备路径（`major:minor`），其后是 ctr 时传入的 **`key=value`
  per-target 参数覆盖**（逐字回显，`struct rtier_target.ctr_params[]`）。未传覆盖时
  只输出两个设备路径（旧 2-arg 表形态）。
- **往返语义**：`dmsetup table` → `dmsetup reload` 会把覆盖值**原样重建**；运行期
  `param` message 的改动**不回显进 table**（table 只记 ctr 时的值），所以 reload 会
  **回退 message 改动、回到 ctr 覆盖值（或模块参数默认值，当 table 无覆盖时）**。
- **与另两面的关系**：`STATUSTYPE_TABLE` 报「ctr 时传入的覆盖」；`STATUSTYPE_INFO`
  的 `param` 段报「此刻生效值」（含 message 改动）；`--dump` 报「模块参数默认值」。
  三方口径不同，勿混用。

---

## 二、status 字符串总结构

`rtier_status()` 的 `STATUSTYPE_INFO` 分支（`dm-rtier-target.c`）按
**固定顺序**用 `DMEMIT` 拼接，输出形如：

```text
<zones> zones <free_cache>/<cache> cache
[ <unmap_seq>/<seq> sequential ]...
 ckpt <on|off> gen <N> [age <N>|age N/A]
 discard <scanning|idle> pending <N> staged <N> peak <N>
 mblocks <cached> cached <dirty> dirty <min> min <max> max
 reclaim dev0 <idle|busy|suspended> [kc_err <N>]
 reclaim dev1 <idle|busy|suspended> [kc_err <N>]
 weight-sum <N>
 [ tier hwm <N> free <N> gated <yes|no> [cache-weight <B> bzone-weight <B> cache-free <B>] ]
 [ promote scans <N> ... degraded <yes|no> [queued <N> ... suspended <yes|no>] ]
 shadow-obs reads <N> writes <N> discards <N> smr-reads <N> smr-writes <N>
 [ shadow held <N> evictions <N> invals <N> reaped <N> eff <on|off> [poisoned <N>] ]
 bio-path fast <N> slow <N> defer <N> defer-write <N> inline_us <N>
 cw-work create <N> reuse <N> collide <N> destroy <N>
 pathb readers-hi <N> writers-hi <N>
 [ migrate promoted <N> swapped <N> cooldown-skip <N> no-candidate <N> vetoed <N> swap-attempt <N> swap-enq-fail <N> swap-enq-cache <N> swap-enq-reclaim <N> swap-enq-queued <N> swap-enq-full <N> swap-enq-other <N> ssd-read-sectors <N> ssd-write-sectors <N> emergency <yes|no> ]
 param tier_enable <N> tier_promote_ghost <N> tier_promote_heat <N> tier_shadow <N>
      tier_shadow_pressure <N> tier_promote_free_hwm <N> tier_promote_heat_min <N>
      migrate_batch <N> tier_heat_age_period <N> reclaim_cache_free_hwm <N>
      reclaim_heartbeat <N> migrate_emergency_free_hwm <N> discard_batch_count <N>
      ckpt_disable <0|1> ckpt_interval_ms <N> lru_throttle_hz <N>
      flush_period <N> copy_throttle <N> swap_heat_margin <N>
  qos reclaim0 class <N> throttle <N> jobs <N>
      reclaim1 class <N> throttle <N> jobs <N>
      promote class <N> throttle <N> jobs <N>
```

约定：

- **debug 扩展段只能追加在 discard 段之后**（`dm-rtier-target.c` 注释）：
  前面的 zones/ckpt/discard 字段位置永远不动，旧解析器止于旧 token 不受影响。
- **append-only 尾**：debug 段内部也遵守 append-only——`tier` 段只能追加在
  `weight-sum` 之后（塞进 reclaim 段会吞后续段）；`promote` 段尾在 `degraded`
  之后；`tier` 段字节尾在 `gated` 之后；`shadow` 段尾 `poisoned` 在 `eff` 之后；
  `bio-path` / `cw-work` / `pathb` / `migrate` / `param` / `qos` 依次追加在影子段之后，
  构成 debug 段的 append-only 尾。
- **与磁盘格式无关、不需要版本位**：status 是运行时观测，不是磁盘格式；扩展
  只追加、不重排，旧工具按固定顺序解析到旧 token 即止，新工具对缺失扩展做可选
  解析（置 false / 打印 n/a），因此无需版本协商。

---

## 三、各段逐 token 规格

以下逐段列出每个 token 的字面名、含义、计数口径、发射条件、getter 来源与
append-only 位置。**全部对照 `rtier_status()` 实际 `DMEMIT`**。

### 3.1 基础段

#### zones / cache

```
<zones> zones <free_cache>/<cache> cache
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `<zones>` | uint | 全局 zone 总数 | `rtier_nr_zones()` | 恒 |
| `<free_cache>` | uint | 未映射 cache zone 数 | `rtier_nr_unmap_cache_zones()` | 恒 |
| `<cache>` | uint | cache zone 总数 | `rtier_nr_cache_zones()` | 恒 |

来源：`rtier_status()` `dm-rtier-target.c`。退化布局（`nr_cache==0`）
被 ctr 硬拒，`0/0 cache` 不出现。

#### sequential（每设备一段）

```
 <unmap_seq>/<seq> sequential
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `<unmap_seq>` | uint | 未映射顺序数据区数 | `rtier_nr_unmap_seq_zones(meta, i)` | 每设备 |
| `<seq>` | uint | 顺序数据区总数 | `rtier_nr_seq_zones(meta, i)` | 每设备 |

来源：`dm-rtier-target.c`。**发射条件**：对每个 `dev[i]` 各打一段，
但**跳过 dev0（当 `nr_cache > 0` 时）**——dev0 只含 cache zone。因此双设备
（1 常规 + 1 zoned）布局下只有 dev1 打一段（退化布局被 ctr 硬拒，`nr_cache > 0`
恒成立，不存在「两设备各打一段」的情形）。

#### ckpt

```
 ckpt <on|off> gen <N> [age <N>|age N/A]
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `<on\|off>` | str | ckpt 是否生效 | `ckpt_enabled && !ckpt_disable` | 恒 |
| `gen <N>` | u64 | ckpt generation | `ckpt_gen` | 恒 |
| `age <N>` | u64 | 距上次 ckpt 写入毫秒数 | `jiffies_to_msecs(jiffies - ckpt_last_write)` | 有写入时 |
| `age N/A` | str | 本次会话未写过 ckpt | `ckpt_last_write == 0` → `ULLONG_MAX` 哨兵 | 无写入时 |

来源：`rtier_ckpt_status()`（`dm-rtier-ckpt.c`），`DMEMIT`
`dm-rtier-target.c`。`N/A` 用于区分「刚写完（age 0）」与「从未写过」。

#### discard

```
 discard <scanning|idle> pending <N> staged <N> peak <N>
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `<scanning\|idle>` | str | 是否有 message 触发的全盘扫描 | `discard_scan_active` | 恒 |
| `pending <N>` | uint | 排队中或在飞 discard zone 数 | `atomic_read(nr_discard_pending)` | 恒 |
| `staged <N>` | uint | 已释放未 flush 的 zone 数 | `atomic_read(nr_discard_staged)` | 恒 |
| `peak <N>` | uint | 自加载以来 pending 高水位 | `READ_ONCE(discard_pending_max)` | 恒 |

来源：`rtier_discard_status()`（`dm-rtier-discard.c`），`DMEMIT`
`dm-rtier-target.c`。`peak` 在 `discard_lock` 内维护、per-target 累计，
小设备扫描窗口 <100ms 时用户态轮询采不到非零 pending，`peak` 是可靠的高水位观测
（t22 教训）。

### 3.2 mblocks

```
 mblocks <cached> cached <dirty> dirty <min> min <max> max
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `<cached>` | uint | 元数据块缓存驻留数 | `atomic_read(nr_mblks)` | 恒 |
| `<dirty>` | uint | 脏元数据块数 | `mblk_dirty_list` 计数（持 `mblk_lock`） | 恒 |
| `<min>` | uint | 缓存下限 | `min_nr_mblks` | 恒 |
| `<max>` | uint | 缓存上限 | `max_nr_mblks` | 恒 |

来源：`rtier_mblk_status()`（`dm-rtier-mblock.c`），`DMEMIT`
`dm-rtier-target.c`。debug 扩展段首段，append-only 尾的第一段。

### 3.3 reclaim（每设备一段）

```
 reclaim dev<N> <idle|busy|suspended> [kc_err <N>]
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `dev<N>` | uint | 设备下标 | 0..nr_ddevs-1 | 每设备 |
| `<idle\|busy\|suspended>` | str | 回收状态 | `suspended`(SUSPEND 位) > `busy`(KCOPY 位) > `idle` | 恒 |
| `kc_err <N>` | int | 最近一次 kcopyd 错误码 | `copy_ctx.err` | 仅非零 |

来源：`rtier_reclaim_status()`（`dm-rtier-reclaim.c`），`DMEMIT`
`dm-rtier-target.c`。状态判定优先级 **suspended > busy > idle**。`kc_err` 为条件
token，**非零才发射**。注意：解析器 reclaim
循环只认 `kc_err`，把其他段（如 tier）塞进 reclaim 段会吞掉后续段且静默成功
（t23「both devices report a reclaim segment」必挂）。

### 3.4 weight-sum

```
 weight-sum <N>
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `<N>` | u64 | 全部 zone 权重和（有效 4KB 块总数） | `xa_for_each` 累加 `zone->weight`，RCU 只读无 `map_lock` | 恒 |

来源：`rtier_weight_sum_status()`（`dm-rtier-bitmap.c`），`DMEMIT`
`dm-rtier-target.c`。**近似值**（遍历中 zone weight 可能并发变化），
对观测足够。同 shadow-obs 一样是 debug 段里的「恒发射」锚点。

> **旧文本格式（`--legacy`）**：`weight-sum: <N> (<B>)`——块数后追加字节数
> `N × 4096`，字节数经 `dmr_fmt_bytes()` 自动换算单位（1024 进制
> K/M/G/T/P/E、3 位小数、<1KiB 显示整数 `B`）。JSON 输出
> `"weight_sum"` 外新增 `"weight_bytes"`（字节整数，不换算）。
> 内核 status 串本身不含字节（`<N>` 仍是块数），协议不受影响。

### 3.5 tier

```
 tier hwm <N> free <N> gated <yes|no> [cache-weight <B> bzone-weight <B> cache-free <B>]
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `hwm <N>` | uint | 归一化高水位门 | `rtier_reclaim_hwm_norm(reclaim_cache_free_hwm)`（>100 钳到 100，0 原样） | 有 cache |
| `free <N>` | uint | 回收判定的 cache 空闲百分比 | `rtier_reclaim_pct(nr_unmap_cache, nr_cache)`（`nr_unmap<=1 → 0` 钳制） | 有 cache |
| `gated <yes\|no>` | str | 此刻门是否挡住回收 | `rtier_reclaim_gated(hwm, pct)`（`hwm && pct >= hwm`） | 有 cache |
| `cache-weight <B>` | u64 | cache 数据区有效字节 | 非 buf 的 cache zone weight 和 × 4096 | 有 cache |
| `bzone-weight <B>` | u64 | cache 缓冲区有效字节 | buf cache zone weight 和 × 4096 | 有 cache |
| `cache-free <B>` | u64 | 空闲 cache 字节 | `nr_unmap_cache × zone_nr_blocks × 4096` | 有 cache |

来源与语义：

- 头三个 token 来自 `rtier_tier_status()`（`dm-rtier-reclaim.c`），每次
  读取实时计算、**不存状态**；门判定算术在共享头 `dm-rtier-reclaim-hwm.h`
  （内核判定点、getter、单测同一份代码）。`hwm` 是归一化值（模块参数
  `reclaim_cache_free_hwm`，默认 20）；`free` 是**判定口径**（`nr_unmap<=1` 钳到
  0），与 `dmsetup status` 的 free/total 交叉断言只在 free > 1 时做（t23 §7）。
- 字节尾来自 `rtier_tier_weight_status()`（`dm-rtier-bitmap.c`），
  `xa_for_each` **近似值**，weight 按 4K 块换算成字节。
- **发射条件**：`rtier_tier_status()` 返回 true 才发射，即 `nr_cache > 0`；
  **无 cache 时不发射该段**（退化布局，已 ctr 硬拒，仅防御性判定；门在那里
  不适用，报 gated 会误导）。
- **append-only 位置**：tier 段只能追加在 `weight-sum` 之后；字节尾
  `cache-weight/bzone-weight/cache-free` 在 `gated` 之后，旧解析器止于 gated
  忽略字节尾。
- **旧文本格式（`--legacy`）**：字节尾三个字段经 `dmr_fmt_bytes()` 换算单位显示
  （如 `cache-weight 43.912G, bzone-weight 103.492M, cache-free 22.250G`）；
  JSON 保持字节整数（`"cache_weight": N` 等，t23 的字节交叉验证走 JSON 提取）。

### 3.6 promote

```
 promote scans <N> moved <N> ghost <N> submits <N> retries <N> aborts <N>
   cooldowns <N> gated <N> alloc_fail <N> heat-sum <N>
   eff-ghost <on|off> eff-heat <on|off> eff-gate <open|closed> degraded <yes|no>
   [queued <N> resident <N> gave-up <N> promote-err <N> ghost-drops <N>
    drained <N> gated-scan <N> suspended <yes|no>
    batch-enq-fail <N> ghost-hit-promoting <N> ghost-hit-cooldown <N>]
   [heat-hist <c0> ... <c63> heat-top <chunk>:<heat> ...]
```

| token | 类型 | 含义 | 口径 |
| --- | --- | --- | --- |
| `scans` | u64 | 扫描轮数 | per-target 累计（`promote->lock` 内快照） |
| `moved` | u64 | 成功搬迁数 | 同上 |
| `ghost` | u64 | ghost 表有效条目数 | 遍历 ghost 表、跳过 UNMAPPED/TOMBSTONE 哨兵 |
| `submits` | u64 | 提交请求数 | per-target 累计 |
| `retries` | u64 | 续传重试数 | per-target 累计 |
| `aborts` | u64 | 放弃数 | per-target 累计 |
| `cooldowns` | u64 | 冷却/耗尽限频次数 | per-target 累计；ghost 各 give-up（含 gate reject）置 cooldown 时 +1，candidate -EINTR 耗尽丢弃也计入；读路径冷却跳过另计 `ghost-hit-cooldown` |
| `gated` | u64 | work 入口复评拒绝数 | per-target 累计 |
| `alloc_fail` | u64 | 分配失败数 | per-target 累计 |
| `heat-sum` | u64 | 热度和快照（**老化折半前**，本轮访问净热度） | **上一轮老化 pass 快照**，不扫 `heat[]` |
| `eff-ghost` | on/off | ghost 生效态 | `rtier_promote_ghost_eff()`（两级 AND + ctr 降级） |
| `eff-heat` | on/off | heat 生效态 | `rtier_promote_heat_eff()` |
| `eff-gate` | open/closed | 提升门判定 | `rtier_promote_gate_open()`（使用点判定） |
| `degraded` | yes/no | ctr 时初始化失败降级 | `promote->degraded` |
| `queued` | u64 | 队列占用 | promoting ghost 条目 + 占用的 heat_cands 槽 |
| `resident` | u64 | 驻留 target zone 数 | 上述条目中 `target != UNMAPPED` 者 |
| `gave-up` | u64 | 五条预期让出路径 | 已搬走/active 耗尽/reclaim 持锁/buf 形状/驻留 target 消失 |
| `promote-err` | u64 | 通用复制错误 | per-target 累计 |
| `ghost-drops` | u64 | 探测窗全 promoting 丢弃 | per-target 累计 |
| `drained` | u64 | 排空丢掉的请求 | per-target 累计 |
| `gated-scan` | u64 | 扫描侧整批拒绝 | per-target 累计 |
| `suspended` | yes/no | SUSPEND 位 | `RTIER_PROMOTE_SUSPEND_BIT` |
| `batch-enq-fail` | u64 | batch 提升入队失败 | 直接类比 swap 的 `swap-enq-fail` |
| `ghost-hit-promoting` | u64 | ghost 读命中「promoting 中」条目 | ghost 提交路径跳过计数 |
| `ghost-hit-cooldown` | u64 | ghost 读命中「冷却中」条目 | ghost 提交路径跳过计数 |
| `heat-hist` | 64×u32 | 热度直方图（64 个幂律桶，m=0.3，0..65535） | 上一轮老化 pass 快照（**折半前**），各桶 chunk 计数 |
| `heat-top` | (u32:u32)* | 最热 top-K（chunk:heat） | 上一轮老化 pass 快照（**折半前**），门槛 heat>0，仅非空槽 |

来源：`rtier_promote_status()`（`dm-rtier-promote.c`），`DMEMIT`
`dm-rtier-target.c`。

- **计数口径**：`scans`..`alloc_fail`、`gave-up`..`gated-scan` 均为 per-target
  **累计**；`heat-sum` 是上一轮老化 pass 的**快照**；`queued`/`resident` 是**队列
  占用快照**（「驻留有界 ≤ 在队请求数」不变式的直接观测面）。
- **eff-\* 内核计算生效态，sysfs 推不出**：`eff-ghost`/`eff-heat` 是 `tier_enable`
  与各机制开关的两级 AND（叠加 ctr 降级）；`eff-gate` 是提升门在**使用点**的判定
  （cache-free 高水位、headroom、reclaim-gate 交叉校验、nr_cache 防御性判定），
  sysfs 单看参数推不出来（t23 §8 用 reclaim 门开关验证 eff-gate 的 open/closed
  往返）。
- **发射条件**：`ps.emitted`，即 `tier_enable` 非 0 **或**任一状态非初始
  （degraded / 队列非空 / 任一计数非零）才发射；从未开启过提升的新建 target
  **不发射**。
- **append-only 位置**：promote 段在 tier 段之后；尾 `queued`..`suspended` 在
  `degraded` 之后，旧解析器止于 degraded。
- **观测性缺口修复**：`batch-enq-fail`/`ghost-hit-promoting`/
  `ghost-hit-cooldown` 是 `suspended` 之后、`heat-hist` 之前的 append-only 追加，
  旧解析器止于 `suspended` 或更早。`batch-enq-fail` 是 batch 提升入队失败的计数
  （与 swap 段 `swap-enq-fail` 同类的静默失败修复）；`ghost-hit-promoting`/
  `ghost-hit-cooldown` 让「ghost 读命中但被 promoting/冷却跳过」可见，不再把
  「健康空闲」与「每次都被跳过」混为一谈。`gave-up` 增加第五条路径（驻留 target
  消失），此前该分支调用 `rtier_promote_give_up()` 但不计数。
- **`heat-hist`/`heat-top`**：per-chunk 热度的有界表示，与 `heat-sum`
  同批在老化 pass 快照、`promote->lock` 内写一次；`Σ heat-hist == nr_chunks`、
  各桶计数 = full 落桶计数（有界段放不下完整数组，完整转储走 `--status --heat` 读
  debugfs，见 usage）。`heat-top` 门槛 `heat>0`（观测全局冷热分布，非仅提升候选
  `>= heat_min`），最小元替换、仅非空槽。
- **快照取「老化折半前」的值**：scan 循环先对每个 chunk 统计 `sum/hist/top`、再执行
  老化折半（`rtier_heat_age`）写回，因此 `heat-top` 报告折半前的实际热度（最高
  65535，而非折半后的 32767）、`heat-sum` 是访问热度而非稳态热度；
  `heat-hist` 用 64 个幂律桶覆盖 0..65535：
  `n_k = (1 + (65536^0.3 - 1) * k / 63)^(1/0.3)`，k=0..63；桶 0 = 热度 0，
  桶 k = `[ceil(n_(k-1)), ceil(n_k)-1]`。`dmradm --status` 的人类输出按
  8 行 × 8 列展示（行标为热度范围）。
  （与 `--heat` 读活数组对照时注意：快照后数组随即折半，活数组约等于 `heat-sum/2`
  加上随后 bump）。**提升候选判定（`>= heat_min`）改用折半前的值**（有效阈值
  `0..65535`，`>=65536` 即关闭 batch 提升），但候选队列排序/swap 仍使用折半后
  热度，保证 swap 两侧的热度口径一致。
- **兼容性**：`heat-hist` 从 32 个值扩为 64 个值（观测扩展内部的 token 宽度变化，
  其余段位置不变）；旧版 `dmradm` 需与本模块同步升级后再读取 `--status`。

### 3.7 shadow-obs

```
 shadow-obs reads <N> writes <N> discards <N> smr-reads <N> smr-writes <N>
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `reads` | u64 | cache 侧读命中 | `READ_ONCE(obs_reads)` | 恒 |
| `writes` | u64 | cache 侧写命中 | `READ_ONCE(obs_writes)` | 恒 |
| `discards` | u64 | cache 侧 discard 命中 | `READ_ONCE(obs_discards)` | 恒 |
| `smr-reads` | u64 | SMR 常驻读命中（命中率未命中侧） | `READ_ONCE(smr_reads)` | 恒 |
| `smr-writes` | u64 | SMR 常驻写命中（未命中侧） | `READ_ONCE(smr_writes)` | 恒 |

来源：`rtier_shadow_status()`（`dm-rtier-promote.c`），`DMEMIT`
`dm-rtier-target.c`。**无条件 cache 命中观测、恒发射**（同 weight-sum），
与 `tier_enable` 无关——影子失效率的直接证据源。影子失效率 =
`(writes + discards) / (reads + writes + discards)`（取两快照算增量，计数累计）。
读命中率 = `reads / (reads + smr-reads)`、写命中率 =
`writes / (writes + smr-writes)`（分母含 SMR 未命中侧；discard 不计入读/写命中率，
`smr-reads/smr-writes` 只落 bio 路径的 READ/WRITE）。
**每个完成映射的 bio 恰好观测一次**：inline fast path 预检 defer 后由 worker
重放时，观测只在最终处理该 bio 的一侧计入（`rtier_promote_bio_observe()`），
mapping 路径不观测；因此 reads/writes/smr-* 与 `bio-path` 的请求数可直接互校。
**工具派生显示**：默认分组以百分比展示命中率和影子失效率；分母为 0 或必要计数
缺失时显示 `-`。旧文本在 `loss rate` 后追加 `read hit <R>, write hit <R>`（`%.4f`
比率），JSON 追加 `read_hit_rate`/`write_hit_rate`（`%.6f`）；这两种兼容格式在
分母为 0 时仍显示 0.0。

### 3.8 shadow

```
 shadow held <N> evictions <N> invals <N> reaped <N> eff <on|off> [poisoned <N>]
```

| token | 类型 | 含义 | 口径 | 发射 |
| --- | --- | --- | --- | --- |
| `held` | u64 | 当前影子持有量（挂载重建） | `promote->held` | 条件 |
| `evictions` | u64 | 零回写驱逐累计 | `promote->evictions` | 条件 |
| `invals` | u64 | cache 写失效累计 | `promote->invals` | 条件 |
| `reaped` | u64 | 压力回收累计 | `promote->reaped` | 条件 |
| `eff` | on/off | 影子生效态 | `rtier_shadow_eff_local()`（两级 AND + degraded + nr_cache 防御性判定） | 条件 |
| `poisoned` | u64 | 超重试界隔离的 reset zone 数 | `promote->poisoned` | 条件 |

来源：`rtier_shadow_status()`（`dm-rtier-promote.c`），`DMEMIT`
`dm-rtier-target.c`。

- **发射条件**：`ss.emitted`，即 `tier_enable` 非 0 或任一影子状态非初始
  （held/evictions/invals/reaped/poisoned 任一非零）才发射；从未开启的新建
  target 不发射，关闭后再置 0 也消失（shadow-obs 不消失，它恒发射）。
- `eff` 是内核计算生效态，sysfs 推不出。
- **代码为准**：`poisoned <N>` 是 shadow 段在 `eff` 之后的 append-only 尾 token，
  `tools/README.md` 的 status 摘要未列它（旧内核不发射，旧
  解析器按可选解析、缺失置 false 不失败）。

### 3.9 bio-path

```
 bio-path fast <N> slow <N> defer <N> defer-write <N> inline_us <N>
```

| token | 类型 | 含义 | 口径 |
| --- | --- | --- | --- |
| `fast` | u64 | 内联完成的 BIO 数 | `READ_ONCE(bio_fast)` |
| `slow` | u64 | worker 首发（无内联尝试）BIO 数 | `READ_ONCE(bio_slow)` |
| `defer` | u64 | 读侧内联移交 worker 数 | `READ_ONCE(bio_defer)` |
| `defer-write` | u64 | 写侧内联移交 worker 数 | `READ_ONCE(bio_defer_write)` |
| `inline_us` | u64 | 内联处理累计 μs | `READ_ONCE(bio_inline_us)` |

来源：`dm-rtier-target.c`，字段声明 `dm-rtier-target.c`。

- `defer/fast` 比率 = **预检失效率**（preflight 位图 pin 失败移交），是 fast path
  收益的核心判定面（D1/D2）。
- 均为 target 上的 **WRITE_ONCE 计数器**，`READ_ONCE` 无锁读，**benign race**。

### 3.10 cw-work

```
 cw-work create <N> reuse <N> collide <N> destroy <N>
```

| token | 类型 | 含义 | 口径 |
| --- | --- | --- | --- |
| `create` | u64 | 新发布的 chunk work 数 | `READ_ONCE(cw_create)` |
| `reuse` | u64 | bio 复用已有 chunk work 数 | `READ_ONCE(cw_reuse)` |
| `collide` | u64 | 新建 work 输掉 `xa_cmpxchg` 竞态、未发布即释放 | `READ_ONCE(cw_collide)` |
| `destroy` | u64 | chunk work 拆除（refcount 归零） | `READ_ONCE(cw_destroy)` |

来源：`dm-rtier-target.c`，字段声明 `dm-rtier-target.c`。

- **代码为准**：任务大纲只写了 `create/reuse` 两个 token，实际 `DMEMIT` 是
  **四个**（`create/reuse/collide/destroy`），本文以代码为准全部列出。
- `create` vs `reuse` 是 per-bio churn 信号；`destroy` 是拆除交叉检查。WRITE_ONCE
  计数器，benign race。

### 3.11 pathb

```
 pathb readers-hi <N> writers-hi <N>
```

| token | 类型 | 含义 | 口径 |
| --- | --- | --- | --- |
| `readers-hi` | uint | 单 chunk 并发内联读者峰值 | `READ_ONCE(readers_peak)` |
| `writers-hi` | uint | 单 chunk 峰值 pending 写者 | `READ_ONCE(writers_peak)` |

来源：`dm-rtier-target.c`，字段声明 `dm-rtier-target.c`。

- `readers-hi == 0` 表示读共享从未生效；`writers-hi > 1` 表示写者竞争（t29
  结构性断言真相源）。
- **token 名是 `-hi` 不是 `-peak`**：避免与 discard 段的 `peak N` 撞词（t22-discard-scan.sh
  §1 的 `disc_peak` grep 匹配任何 `peak N`，`-peak` 命名已实测撞车修过）。详见
  [`pathb-protocol.md`](pathb-protocol.md)。

### 3.12 migrate

```
 migrate promoted <N> swapped <N> cooldown-skip <N> no-candidate <N> vetoed <N> swap-attempt <N> swap-enq-fail <N> swap-enq-cache <N> swap-enq-reclaim <N> swap-enq-queued <N> swap-enq-full <N> swap-enq-other <N> ssd-read-sectors <N> ssd-write-sectors <N> emergency <yes|no>
```

统一迁移观测段（合并迁移管理器，append-only 尾，`pathb` 之后）。来源
`rtier_migrate_status()`（`dm-rtier-promote.c`），发射条件 = `tier_enable` 非 0 或
任一计数字段非零或 emergency 为真。

| token | 含义 | 计数口径 |
| --- | --- | --- |
| `promoted` | 累计提升（SMR→SSD）成功次数 | 复用 promote 段的 `moved` |
| `swapped` | 累计带内 swap 成对次数（提热+逐冷） | swap 分支入队成功后 `swapped++` |
| `cooldown-skip` | 因 per-chunk 冷却跳过「刚逐」候选的次数（swap + batch 两分支） | `cooldown_skip++` |
| `no-candidate` | swap 因无热候选未发生的次数 | `no_candidate++` |
| `vetoed` | swap 因「最热 SMR 相对最冷 SSD 的热差 ≤ swap_heat_margin」（默认 0 = `hot > victim` 严格否决）被拒的次数 | `vetoed++` |
| `swap-attempt` | swap 分支选出「非冷却热候选」的次数 | `swap_attempts++` |
| `swap-enq-fail` | swap 入队失败总次数（swap_worth 通过但 enqueue 失败） | `swap_enq_fail++` |
| `swap-enq-cache` | 入队失败因「chunk 是 cache 常驻」（层已对齐） | `swap_enq_fail_cache++` |
| `swap-enq-reclaim` | 入队失败因「SMR zone 在 reclaim 中」 | `swap_enq_fail_reclaim++` |
| `swap-enq-queued` | 入队失败因「ghost promoting 或已在 heat_cands」 | `swap_enq_fail_queued++` |
| `swap-enq-full` | 入队失败因「heat_cands 队列满」 | `swap_enq_fail_full++` |
| `swap-enq-other` | 入队失败因「未映射/重映射/空 SMR」 | `swap_enq_fail_other++` |
| `ssd-read-sectors` | copy 引擎读 SSD 的累计扇区数（降级/缓冲合并源） | `READ_ONCE(ssd_read_sectors)` |
| `ssd-write-sectors` | copy 引擎写 SSD 的累计扇区数（提升目标） | `READ_ONCE(ssd_write_sectors)` |
| `emergency` | 实时紧急模式状态 | `rtier_migrate_emergency_now()`（free < `migrate_emergency_free_hwm`） |

- `promoted` 复用 promote 段的 `moved`：两者是同一计数器，migrate 段是统一视图，
  不是新计数器。
- `cooldown-skip` 语义从「swap 分支」扩为「swap + batch promote 两
  分支的 OUT 冷却跳过」；`vetoed` 是 append-only 追加（旧内核止于 no-candidate）。
- `ssd-read-sectors`/`ssd-write-sectors` 是 copy 引擎的 **SSD 数据 I/O**
  扇区记账，**只在数据 copy 成功时累加**（每 chunk 的 dm_io 成功后），元数据 flush
  不计入；`emitted` 判定**必须包含这两项**——降级由 `reclaim_cache_free_hwm` 门控、
  不依赖 `tier_enable`，否则「`tier_enable=0` + 仅降级」时整段被吞。扇区 ×512 = 字节。
- 用户态解析 `dmr_status_parse_migrate()`（`tools/src/dmr_dumpfmt.c`），缺失置
  `seen=false` 不失败；`--json` 与人类输出同源。
- **旧文本格式（`--legacy`）**：`ssd-read-sectors`/`ssd-write-sectors` 后追加字节括号
  （`N × 512`，经 `dmr_fmt_bytes()` 换算单位）；JSON 新增
  `ssd_read_bytes`/`ssd_write_bytes`（字节整数）。
- **swap 观测**：`swap-attempt`..`swap-enq-other` 是 append-only 追加
  （旧内核止于 `vetoed`）。账目闭合：`swap-attempt == swapped + vetoed +
  swap-enq-fail`；`swap-enq-fail == cache + reclaim + queued + full + other`。
  这补掉了「swap 分支入队失败静默」的盲区——之前 `swapped=vetoed=no-candidate=0`
  无法区分「健康无事可做」与「入队一直失败」。最近一次 swap 决策（候选 chunk、热/
  受害热度、outcome）走 debugfs `dm-rtier/<label>/swap`（与 `heat` 同目录）。

### 3.13 param

```
 param tier_enable <N> tier_promote_ghost <N> tier_promote_heat <N> tier_shadow <N>
      tier_shadow_pressure <N> tier_promote_free_hwm <N> tier_promote_heat_min <N>
      migrate_batch <N> tier_heat_age_period <N> reclaim_cache_free_hwm <N>
      reclaim_heartbeat <N> migrate_emergency_free_hwm <N> discard_batch_count <N>
      ckpt_disable <0|1> ckpt_interval_ms <N> lru_throttle_hz <N>
      flush_period <N> copy_throttle <N> swap_heat_margin <N>
```

per-target 参数快照段，`migrate` 之后、`qos` 之前，
**恒发射**。这是 19 个行为/调优参数的**生效值**——target 实际在用的值，来自
`struct rtier_metadata.params`（ctr 从模块参数默认拷贝、被 table `key=value` 覆盖、
被运行期 `param` message 改写）。来源 `rtier_params_status()`
（`dm-rtier-promote.c`），无锁 `READ_ONCE`（benign race，与其他运行期 getter 同形态）。

| token | 含义 |
| --- | --- |
| `tier_enable` | 提升主开关（0 = 全部提升路径禁用） |
| `tier_promote_ghost` | ghost 即时提升开关 |
| `tier_promote_heat` | 热图批量提升开关 |
| `tier_shadow` | SMR 影子 zone 开关 |
| `tier_shadow_pressure` | 影子压力回收门（% 下限） |
| `tier_promote_free_hwm` | 提升门：cache 空闲百分比下限 |
| `tier_promote_heat_min` | 热候选最小热度（判定用**折半前**的热度，有效 0..65535；无钳制，≥65536 等价于禁用 batch 提升；候选队列/swap 仍用折半后热度） |
| `migrate_batch` | 每轮扫描入队上限 |
| `tier_heat_age_period` | 老化/扫描周期（秒，钳制 1..86400） |
| `reclaim_cache_free_hwm` | 回收门：cache 空闲百分比下限 |
| `reclaim_heartbeat` | 回收 work 心跳重试周期（秒，钳制 1..3600） |
| `migrate_emergency_free_hwm` | 紧急回收门（% 下限，0 = 关闭） |
| `discard_batch_count` | 物理 discard 批上限（zone 数） |
| `ckpt_disable` | 检查点镜像关闭（0/1） |
| `ckpt_interval_ms` | 检查点节流间隔（毫秒） |
| `lru_throttle_hz` | LRU 旋转节流（Hz） |
| `flush_period` | 元数据周期 flush 周期（秒，钳制 1..3600） |
| `copy_throttle` | copy 引擎绝对带宽上限（%，钳制 1..100；reclaim 每 pass、promote 每请求读，运行期可调） |
| `swap_heat_margin` | swap 最小热差阈值（0..65535，0 = 只要求 `hot > victim`；65535 ≈ 关闭 swap） |

- **`PARAMETERS` 显示 25 项**：19 个 per-target 参数 + 6 个全局 debug 钩子
  （`tier_debug_copy_slice` / `tier_debug_bdev_dying` /
  `tier_debug_reclaim_invalidate_fail` / `tier_debug_zone_readonly` /
  `migrate_debug_cooldown_secs` / `migrate_debug_ghost_cooldown_secs`）。
  另有 4 个模块参数不在本段：`zone_size_mb`、`tier_debug_flush_primary_fail`、
  `tier_debug_trace_drop_last`、`tier_debug_trace_key_delay_ms`。
- **`ckpt_disable` 是 bool**：内核在段内发 `0|1`；`--status` 人类/JSON 输出恢复
  sysfs 的 `N|Y` 表示（与既有观测契约一致）。
- 用户态解析 `dmr_status_parse_params()`（`tools/src/dmr_dumpfmt.c`），缺失置
  `seen=false` 不失败（`--status` 对 19 个 per-target 值回退读 sysfs，旧内核兼容）；
  `--json` 与人类输出同源（同一组字符串）。

### 3.14 qos

```
 qos reclaim0 class <N> throttle <N> jobs <N>
     reclaim1 class <N> throttle <N> jobs <N>
     promote class <N> throttle <N> jobs <N>
```

**活体 QoS 快照**，status 串**新最尾**（`param` 之后），**恒发射**。
三个 entry 各报一个复制引擎的当前 ioprio 类别、绝对节流上限与在飞复制 I/O 数：

| token | 含义 | 来源 |
| --- | --- | --- |
| `class <N>` | `enum rtier_qos_class` 值：0 user / 1 reclaim / 2 promote / 3 emergency | `copy_ctx.qos_class` |
| `throttle <N>` | 令牌桶绝对上限（%，≥100 = 不限；紧急 100、否则 90） | `copy_ctx.throttle` |
| `jobs <N>` | 在飞复制 I/O 数（令牌桶占用） | `copy_ctx.num_io_jobs` |

来源 `rtier_qos_status()`（`dm-rtier-reclaim.c`），无锁读（benign race，throttle 由
同一个跑复制的 ordered worker 写，快照可能报上一轮的值）。`reclaim0` 恒 `class 1 /
throttle 90 / jobs 0`（dev0 只含 cache、永不回收，属防御性冗余）；`reclaim1` 紧急态
转 `class 3 / throttle 100`。用户态解析 `dmr_status_parse_qos()`
（`tools/src/dmr_dumpfmt.c`），缺失置 `seen=false` 不失败；人类/JSON 把 class 映射为
`user/reclaim/promote/emergency` 字符串，`--json` 与人类输出同源。

> 与 `reclaim` 段 `idle|busy|suspended` 的区别：那是 **kcopy 在飞状态**
> （`RTIER_RECLAIM_KCOPY` bit），本段 `jobs` 是令牌桶记账的 in-flight 数，两者口径
> 不同；qos 段不报告「是否 idle」。

---

## 四、dmradm --status 解析行为

`dmr_status_parse()`（`tools/src/dmr_status.c`）按**固定顺序**逐 token
解析 `STATUSTYPE_INFO` 字符串：

1. `<zones> zones <free>/<cache> cache`
2. 可选 `<unmap>/<seq> sequential`（0 或 1 段，双设备模型
   dev0 被内核跳过）
3. `ckpt ...`
4. `discard ...`
5. debug 扩展（依序可选）：`mblocks` → `reclaim dev<N>`×N → `weight-sum` →
   `tier` → `promote` → `shadow-obs` → `shadow` → `bio-path` → `cw-work` →
   `pathb` → `migrate` → `param` → `qos`

关键语义：

- **解析不到新段只打警告不失败**（新旧内核模块兼容）：每个 debug 段都被
  `IS(tok, "段名")` 守卫，token 缺失即跳过、置 `seen=false`，输出打印 `n/a`
  或（整个 debug 段都缺时）`(mblocks/reclaim/.../shadow unavailable: the loaded
  kernel module has no status debug extension)`。这**不是失败**，exit 0。
- **「缺失」与「畸形」不同**：子解析器（`dmr_dumpfmt.c` 的
  `dmr_status_parse_*`）返回 **1 = token 耗尽 = 段缺失（可选跳过）**，返回
  **-1 = 畸形段 = 解析失败**（`Failed to parse the status string of %s
  (module/tool mismatch?)`，exit 1）。`NEED()` 在串尾返回 NULL 后 `IS()` 为
  NULL 安全比较，因此中途耗尽也算「缺失」。
- **固定顺序**：解析器不搜索 token，只按已知顺序前进；`promote` 段解析器消费
  到其最后一个 token 后手工 `strtok_r(NULL)` 前进一步，才能继续找 `shadow-obs`。
- **默认是分组文本报告**：`CAPACITY`、`TIERING`、`PERSISTENCE`、
  `I/O COUNTERS (cumulative)`、`DIAGNOSTICS`。25 个模块参数的 `PARAMETERS`
  分组默认不打印，`--verbose` 追加（与 `-H` / `-w` 一样是可选细节面）。只重排现有
  数据，不改变内核段、计数口径或采集方式；缺失的可选字段不作为零处理。分组中的容量
  统计和分层门使用的空闲百分比分开显示。下面列出的旧版单行文本布局由
  `status --legacy` 保留，推荐脚本直接读取 `--json`（`module_params` 始终输出，
  不受 `--verbose` 影响）。`-H` / `--heat` 仍可追加完整逐 chunk 热度表（来自
  debugfs），与原有内核热度摘要独立。
- **`-w` 追加 best-effort 在线写指针视图**（`DMR_STATUS_WP`）：
  `status_print_wp_view()`（`dmr_status.c`）只读打开底层设备、跳过 busy
  检查，逐 zone 打印 `id/dev/type/cond/wp_sector/wp_block/len/cap`；**读与并发写
  竞争**，输出标注 `best effort, races with concurrent writes`，勿据单次快照下结论。
- **`--json` 输出同源 JSON**（`DMR_JSON`）：`dmr_status_print_json()` 镜像人类
  输出全部字段，键名与 `struct dmr_status_state` 及其子结构体字段一致；可选段按
  `_seen` 标志**省略键**（缺失不失败，与人类 `n/a` 同语义）；布尔用
  `true/false`、sysfs 模块参数保持字符串（`n/a` 兜底）、自由文本字段走
  `dmr_dump_json_escape()`；`-w` 在 `--json` 下忽略（stderr 提示）。
- **shadow loss rate 是工具派生值**：内核只发 `shadow-obs` 三个计数；工具
  `dmr_shadow_loss_rate()`（`dmr_status.c`）算
  `(writes+discards)/(reads+writes+discards)`。旧文本打印 `loss rate <R>`（`%.4f`）、
  JSON 打印 `shadow_obs.loss_rate`（`%.6f`）；这两种格式在分母为零时保持原有值 0。
- **文本字节值以 1024 进制换算**：分组报告使用 `B`、`KiB`、`MiB`、`GiB` 等
  明确单位，`--legacy` 沿用 `dmr_fmt_bytes()` 的 K/M/G/T/P/E（3 位小数，
  <1 KiB 显示整数 `B`）。扇区按每扇区 512 B 换算。**JSON 一律保持字节整数**
  （`weight_bytes`、`cache_weight`、`read_bytes`、`ssd_read_bytes` 等），不做该格式化。
- **设备行格式**（`--legacy`）：`device0 (<name>): <free_cache>/<cache> cache`
  与 `device1 (<name>): <unmap_seq>/<seq> sequential` 对称（此前 device0 为
  固定措辞 `cache-only`）；JSON 的 `devices[]` 中 device0 为
  `{"name": ..., "cache_only": true, "cache_unmapped": N, "cache": N}`（保留
  `cache_only` 布尔兼容）。device0/device1 的名字来自用户给定的底层设备路径，
  单设备 `--status` 时 device1 名从 DM table（`backend devices` 的 major:minor）
  解析补齐。
- **`stat` 行**（`--legacy`）：来自 `/sys/block/<dm>/stat` 字段 3/7/9（读扇区、
  写扇区、在飞 IO），`read sectors N (<B>), write sectors N (<B>), inflight N`
  ——扇区换算字节（×512）同走 `dmr_fmt_bytes()`；JSON 为
  `"stat": {"read_sectors": N, "read_bytes": N, "write_sectors": N,
  "write_bytes": N, "inflight": N}`。

---

## 五、--dump 输出与 --json

`dmr_dump()`（`tools/src/dmr_dump.c`）先 `dmr_locate_metadata()`，
再探测三份超级块；任一 `DMR_MAGIC` 存在即继续（否则 `no rtier metadata found`
失败），随后收集 geometry / 超级块 / ckpt / 映射 / zone / diff / 环境，最后按
`DMR_JSON` 选择人类或 JSON 打印。命令用法见 `../tools/README.md`「Dumping the
metadata」节。

### 5.1 各 section

| 节 | 内容 | 关键字段 |
| --- | --- | --- |
| §1 Geometry | 每设备 type/capacity/quantized/zones/block_offset/runt_sectors，全局 zone size/total/边界/chunks/usable/reserved | `zone id boundary (nr_zoned_zones)` |
| §2 Super blocks | primary、secondary、tertiary 三份超级块 + comparison + locate probe | `active`、`gens match/DIFFER`、`INVALID (magic/CRC/version/read mismatch)` |
| §3 Recovery checkpoint | SMR zone 0 的 tertiary + 两个 checkpoint slot（A/B） | `features`、slot 字段、`chosen slot`、`minimum replacement SSD` |
| §4 Chunk mapping table | chunk→zone 映射、zone→chunk 反表、residency、buffered、conflicts、wp 后有效块报告、two-set diff | `source set`、`conflicts`、`reported only, NOT repaired`；JSON 的 `chunks` 数组用 `null` 表示未映射（与 §5 的 `chunk`/`bzone` 字段同款，**不是 0**——0 是合法 zone id） |
| §5 Zone table | 逐 zone 一行：id/dev/type/cond/wp_sector/wp_block/len/cap/shorter/reset/non_seq/runt/usable/role/chunk/bzone/weight | `role`、`weight` |
| §6 Derived statistics | free cache/seq、readonly+offline、reclaim reserve、role×cond 占用直方图、**逐 role 字节汇总**（含 `shadow-residue`，zone 数之和 == 设备 zone 总数）、chunk 利用率分布 | `role summary (zones \| capacity bytes \| valid bytes)` |
| §7 Environment | 模块参数 + tier 参数 + 每设备 queue/device sysfs | `module dm_rtier: loaded`、各 sysfs 键 |

另附 `Warnings` 段（人类）与 JSON `warnings` 数组：在线 torn-read 警告等在此。

### 5.2 角色分类（role）

`dmr_dump_zone_role()`（`tools/src/dmr_dumpfmt.c`）按磁盘元数据分类，判定
顺序：readonly/offline 条件 → runt → tertiary+ckpt（zoned 设备首 zone）→
meta-set0/meta-set1（两个元数据组 extent）→ data（chunk dzone）/ cache（chunk
bzone）→ cache（其余 cache zone）→ free。另有 `shadow-residue`（未映射顺序 zone
带非零位图，挂载时内核自动 reset）与 `unknown`。

**reclaim reserve 刻意不进分类**：哪些顺序 zone 被内核保留是纯内存事实（挂载时
从 unmap 列表挑选、无磁盘标记），声称某 zone 是 reserved 只是猜测——§6 只打计数
（`dmr_dumpfmt.c` 顶部注释、`dmr_internal.h`）。

### 5.3 选项

| 选项 | 作用 |
| --- | --- |
| `--dump-map` | 打印完整 chunk 映射表 + zone→chunk 反表（默认只打汇总） |
| `--dump-zones` | 打印完整逐 zone 表（默认只打非 free zone + 汇总） |
| `--dump-bitmap=<id>` | 打印单 zone 有效位图：valid blocks（first/last）、runs、wp 后有效块 |
| `--json` | 输出 JSON（section1..7 + bitmap + warnings 数组） |

### 5.4 人类与 JSON 同源

人类与 JSON 共享同一 collector（`dmr_dump.c` 的 `dump_collect_*`），JSON 只换
打印层：

- **字段名一致**：JSON 的 `section1..section7` 对应人类 §1..§7，字段名如
  `section1.zone_id_boundary_nr_zoned_zones`、`section2.primary.gen`、
  `section2.comparison.active`、`section5.zones[0].role`、`section6.*`、
  `section7.module_params.*` 与人类字段一一对应（t23 §1 用 jq 逐项断言）。
- **`--dump-bitmap` 在 JSON 不丢**：`dump_print_json_bitmap()` 与人类
  `dump_print_bitmap()` 共用 `dump_bitmap_collect()`（`dmr_dump.c`），
  共享同一份 zone/bitmap 数据，只差格式化。
- **JSON 转义**：`dmr_dump_json_escape()`（`dmr_dumpfmt.c`）处理 `"` `\`
  `\b \f \n \r \t` 及 `<0x20` 的 `\u00xx`，纯函数进 `tests/unit`。
- **角色名**：`dmr_dump_role_name()`（`dmr_dumpfmt.c`）是 role 枚举到字符串
  的单一映射，人类与 JSON 复用，避免两套措辞漂移。

---

## 五·五、status geometry 段（INFO 段最末尾，`qos` 之后）

```
geometry zone-blocks <n> zone-mb <n> src <zoned-hw|sb|ctr-param|default> secondary <zoned|regular>
```

内核**生效**的几何唯一的外部窗口。存在理由：主/次超级块的地址是 zone size 的
函数，写错的 `zone_size_mb=` 不会产生几何错误，而是让 loader 读到无关块并在
那里失败（与空盘/异种元数据无从区分）。各 token：

| token | 含义 |
| --- | --- |
| `zone-blocks` / `zone-mb` | 内核实际使用的 zone 大小（4KB 块数 / MiB）|
| `src` | 来源：`zoned-hw` 硬件报告、`sb` 二级设备本地块 0 的超级块、`ctr-param` ctr 形参、`default` 模块缺省 |
| `secondary` | 容量层类型：`zoned`（SMR）或 `regular`（普通 HDD）|

`dmsetup table` 末尾回显的 `zone_size_mb=` 只说明内核**收到**了什么形参
（且保证 table 往返不丢几何），它说明不了**用了**什么值与来源——两者互补，
不要互相替代。解析：位置在 `weight-sum` / `tier` / `reclaim` / `discard` /
`bio-path` / `cw-work` / `pathb` / `migrate` / `param` / `qos` **之后**，
未知段一律只告警不失败（append-only 协议）。t42 交叉断言本段与 `--dump` 的
落盘值、以及设备类型。 `dmradm --status`（人类与 `--json` 同源）解析并打印该段；解析不到（旧内核）时打印一行 `(geometry unavailable: ...)` 而不是失败——append-only 协议对解析侧同样成立。

## 六、扩展约定与测试锚点

新增功能的可观测「三件套」：

1. **磁盘新结构进 `--dump` 对应 section**：lenient、只读不修复，损坏标 `INVALID`
   仍输出。
2. **运行时新状态进 `rtier_status()` 的 debug 段 append-only 尾**：只能追加在
   discard 段之后，前面字段位置不动；私有状态经 getter 暴露（声明进
   `dm-rtier.h`，实现落元数据层文件，`target.c` 不 include `internal.h`），
   `--status` 解析不到新段只打警告不失败。
3. **纯格式化/分类逻辑放 `dmr_dumpfmt.c` 进 `tests/unit`**：zone role 分类、
   JSON 转义、`tier/promote/shadow-obs/shadow/bio-path/cw-work/pathb` 各段纯
   解析器都集中在这里，单测直接执行同一份代码（非副本）。

测试锚点（t23 `tests/integration/t23-debug-dump.sh` 模式）：

- **独立真相源交叉验证**：dump 与 `sb_field`/`blkzone report`/sysfs/`dmsetup
  status` 交叉断言；status 与原始 `dmsetup status` 字符串逐字段对照。
- **字节汇总用 dmsetup free/total 区数 × 区大小交叉断言**：`tier cache-free`
  与 `cache-weight/bzone-weight` 以 `free_cache × ZONE_BLOCKS × 4096` 为独立
  真相源（t23 §7）。
- **无独立真相源的新段做结构性断言**：mblocks（dirty ≤ cached ≤ max）、
  weight-sum（≤ `nr_zones × ZONE_BLOCKS` 松散界）、「两个设备各打一段 reclaim」。
- **命名教训**：`pathb readers-hi/writers-hi` 用 `-hi` 而非 `-peak`——`-peak` 会
  撞 discard 段的 `peak N`，使 t22-discard-scan.sh §1 的 `disc_peak` grep 误匹配
  任何 `peak N`（已实测修过）。新增 token 前先检查是否与既有 token 撞词。

---

## 附：源码定位索引

| 主题 | 位置 |
| --- | --- |
| `rtier_status()` 全部 DMEMIT | `dm-rtier-target.c` |
| getter 声明 | `dm-rtier.h`（mblk/weight-sum/reclaim/tier/tier_weight）、`758-759`（shadow） |
| `rtier_mblk_status` | `dm-rtier-mblock.c` |
| `rtier_reclaim_status` / `rtier_tier_status` | `dm-rtier-reclaim.c` / `765` |
| `rtier_qos_status` | `dm-rtier-reclaim.c` |
| `rtier_weight_sum_status` / `rtier_tier_weight_status` | `dm-rtier-bitmap.c` / `666` |
| `rtier_promote_status` / `rtier_shadow_status` | `dm-rtier-promote.c` / `2715` |
| `rtier_discard_status` | `dm-rtier-discard.c` |
| `rtier_ckpt_status` | `dm-rtier-ckpt.c` |
| `dmr_status_parse`（主解析） | `tools/src/dmr_status.c` |
| 各段纯解析器 | `tools/src/dmr_dumpfmt.c`（`dmr_dump_parse_*` 系列） |
| `dmr_dump` / 各 section / JSON | `tools/src/dmr_dump.c`（`dmr_dump_*_json` 系列函数） |
| role 分类 / JSON 转义 | `tools/src/dmr_dumpfmt.c` |
| 集成测试交叉验证 | `tests/integration/t23-debug-dump.sh` |

相关文档：`usage.md`（命令用法）、`design.md`（总体设计）、
`metadata-format.md`（磁盘格式逐字段）、`../tools/README.md`（dump/status 用法）。
