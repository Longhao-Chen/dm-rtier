# dm-rtier 设计文档

> 本文是 `dm-rtier` 的**机制细节**文档：数据流、并发与锁、各子系统的协议。
> 协议细节与实现冲突时，以代码为准。

---

## 〇、文档定位与分工

`dm-rtier` 的文档分四层，本文是第三层「机制细节」：

| 文档 | 定位 | 本文如何处理 |
| --- | --- | --- |
| [`metadata-format.md`](metadata-format.md) | 磁盘格式**逐字段**权威翻译（超级块、元数据区、映射表/位图、checkpoint 镜像、runt、恢复语义） | 磁盘格式只给总览 + 不变量，字段细节见对应文档 |
| [`status-protocol.md`](status-protocol.md) | `rtier_status()` / `dmradm --status` / `--dump` / `--json` 的**逐 token** 协议 | 观测只给设计原则，逐 token 语法见对应文档 |
| [`pathb-protocol.md`](pathb-protocol.md) | 路径 B（读无 cw）读写者协议的**逐条正确性论证** | 读热路径只写协议要点，论证见对应文档 |
| [`usage.md`](usage.md) | 使用手册 + **术语表**（术语统一定义在此） | 术语沿用它的定义，不在本文另立 |

分工原则：本文只写机制细节的**结论与协议**，磁盘格式字段、逐 token 语法、
路径 B 论证等易漂移细节分别指向上面各自的专题文档；本文不贴源码快照，
只引用函数名/常量名用于定位；所有函数名/常量名都可 `grep` 到（写完后已逐一核对）。

---

## 一、设计目标与问题

**问题**：host-managed SMR 硬盘的顺序写区（sequential write required zone）只能
从写指针位置顺序追加，无法随机写。这让绝大多数文件系统和应用无法直接使用
（`mkfs.ext4` 之类工具裸写顺序区会直接 I/O error）。

**解法**：dm-rtier 在此类设备上暴露一个**可随机写的块设备**。它把上层的随机写
吸收到可随机写的区域，再在后台搬迁到顺序区，对上层完全隐藏顺序写约束。上层
看到的是 4KB 逻辑块、drive-managed 语义的普通块设备。

**两设备分层**：本 fork 固定为「常规设备（SSD）+ 一个 host-managed zoned 设备
（SMR）」的两设备模型（`rtier_ctr()` 强制 `argc == 2`）：

- **SSD（常规设备）**：提供元数据 + 随机写缓存（cache zone）。随机写缓冲 + 读
  热数据常驻，是前台 I/O 的主战场。
- **SMR（顺序设备）**：顺序归档层。数据经回收（reclaim）从缓存搬迁到顺序数据
  区，冷数据长期驻留。

**本 fork 的定位**：这是内核 `dm-zoned` 的树外重命名分支（DKMS 模块 `dm_rtier`、
DM target `rtier`、工具 `dmradm`），在「与上游一致」的基础 zone 管理 / 元数据
读写 / reclaim 骨架之上，加入了一批**算法级扩展**（详见第十二节）：全局 zone id
重排、恢复 checkpoint 镜像、runt zone、SSD 物理 discard、状态观测扩展、分层存储
（cache 空闲高水位门控 + 类内冷优先）、热图 + ghost 提升、SMR 影子 zone、读热
路径无锁化（路径 B）。

---

## 二、总体架构

```
上层（文件系统 / 应用）
        │  4KB 随机读写 block device
        ▼
┌──────────────────────────────────────────────────────────┐
│  device-mapper target  "rtier"                            │
│    rtier_map()  →  per-chunk 工作项哈希 → 内联 / workqueue │
│    （读：路径 B 无锁读；写：cache 直写 / 顺序追加 / bzone）│
└───────┬──────────────────────────────────────┬───────────┘
        │ 元数据层（mblock 缓存 / map_lock / 位图）      │
┌───────▼──────────────────────────────────────▼───────────┐
│  元数据层：超级块 + chunk 映射表 + 有效块位图 + 影子表     │
│  （mblk 红黑树 + LRU + shrinker；flush 工作写回推进 gen）  │
└───────┬──────────────────────────────────────┬───────────┘
        │ 常规设备（SSD）                    │ 顺序设备（SMR）
  元数据 + cache zone（随机写）          顺序数据区（顺序归档）
```

**内核/用户态边界**：

- **内核（运行时）**：`dm_rtier.ko` 注册名为 `rtier` 的 DM target，负责 bio 热
  路径、回收/提升/影子/discard 各子系统、元数据 flush、checkpoint 镜像写入。
- **用户态（`dmradm`，离线 + 在线观测）**：`--format`（写两套元数据）、
  `--check`/`--repair`/`--relabel`（校验/修复）、`--start`/`--stop`（libdevmapper
  创建/移除 target）、`--dump`（只读全量转储）、`--status`（解析在线状态）、
  `--dump-ckpt`/`--recover-from-smr`（checkpoint 摘要/恢复）。

**两设备全局 zone id 布局**：全局 zone id 空间 **SMR 在前（id 0 起）、SSD 在后**：

- 内核：`rtier_fixup_devices()` 置 `dev[1].zone_offset = 0`（zoned 设备）、
  `dev[0].zone_offset = bdev_nr_zones(SMR)`（常规设备）。
- 用户态：`bdev[1].block_offset = 0`、`bdev[0].block_offset =
  nr_zoned_zones × zone_nr_blocks`。

这样 SMR 数据 zone 的全局 id（`0..nr_zoned_zones-1`）在扩容 SSD 时不会移动，
恢复逻辑无需 delta 平移。注意设备数组仍是「常规设备在前」（`dev[0]`/`dev[1]`），
与地址顺序相反——`dmr_block_to_bdev()`/`dmr_sector_to_bdev()` 必须取
「`block_offset` 最大且 ≤ 目标」的设备，不能取数组里第一个命中的。

---

## 三、核心概念

术语统一定义见 [`usage.md`](usage.md) 术语表，此处只给机制要点。

### 3.1 zone 分类

设备按固定大小切成 zone。按能力分四类（`dm-rtier.h` 的状态位）：

| 类别 | 状态位 | 说明 |
| --- | --- | --- |
| 随机数据区 = cache zone | `RTIER_CACHE` | 常规设备（SSD）模拟出的 zone，可随机写 |
| 常规区（conv，仅 zone 0） | `RTIER_RND` | zoned 设备 zone 0 的 conventional 区，tertiary SB + checkpoint 的家，需原地重写 |
| 顺序区（seq，硬件） | `RTIER_SEQ` | zoned 设备上的顺序写必需/优先区，只能从写指针追加 |
| 软件顺序区（seq，软件） | `RTIER_SEQ_SOFT` | zoned 设备上**除 zone 0 外**的 conventional 区，**随机写**、无硬件写指针、无 `ZONE_RESET`，归入 seq 池 |

按用途另有一组位：`RTIER_META`（元数据）、`RTIER_DATA`（顺序数据区）、
`RTIER_BUF`（缓冲 zone / bzone）、`RTIER_RESERVED`（预留给回收）。异常态：
`RTIER_OFFLINE` / `RTIER_READ_ONLY` / `RTIER_SEQ_WRITE_ERR`。

「随机数据区」专指 cache zone（`RTIER_CACHE`，SSD 侧）——SMR 的 conventional 区
（除 zone 0）归入顺序池（`RTIER_SEQ_SOFT`）但保持随机写，不是独立的随机数据区。
顺序数据区是 chunk 经回收迁移到 SMR 之后的落点（`RTIER_DATA`），含硬件顺序区
与常规区。

### 3.2 chunk 与映射

上层地址空间按 zone 大小切成 **chunk**（不翻译）。每个 chunk 通过映射表
（`struct rtier_map`，每项 `dzone_id` + `bzone_id`）指向一个数据 zone（dzone）。

- 映射是「每个 chunk 一条 8 字节条目」，4KB 块装 512 条（`RTIER_MAP_ENTRIES`）。
- 未映射的 chunk（`RTIER_MAP_UNMAPPED` = `UINT_MAX`）读返回零、discard 是 no-op。
- 若 dzone 是顺序区且写入不是追加到写指针（非对齐写），另分配一个可随机写 zone
  作**缓冲 zone（bzone）**承接该写。读取需同时查两个 zone 的有效块位图，bzone
  有效的块优先。`struct dm_zone` 的 `bzone` 字段双向关联：数据 zone 指其缓冲
  zone，缓冲 zone 指回数据 zone。

### 3.3 有效块位图

每个 zone 一份位图，标记哪些 4KB 块承载有效数据。覆写与 discard 通过清位实现
失效；回收据此计算 zone 的 `weight`（有效块数）判断是否值得搬迁。

### 3.4 写指针 wp 与哨兵纪律

内核对**无有效写指针**的 zone 上报 `wp = ULLONG_MAX`：满 zone（`FULL`）、只读、
离线、常规 zone（`NOT_WP`）。**禁止 `wp - start` 运算**——直接相减会溢出并截断
为 `unsigned int` 后作位图循环上界，造成堆越界（本 fork 修掉的 bug）。用户态
必须用 `dmr_zone_wp_block()`（`tools/src/dmr.h`）：满 zone 返回 `zone_nr_blocks`、
哨兵或 `wp < start` 返回 0、结果钳制到 `zone_nr_blocks`。内核内部对应
`rtier_zone_wp_block()`（`dm-rtier-zone.c`）。任何新增用到 wp 的代码都要走这个
helper，或自行处理哨兵。

### 3.5 全局 zone id 与 `nr_cache_zones`

zone-id **边界是 SMR 的 zone 数**（`nr_zoned_zones`，内核 `zmd->dev[1].nr_zones`、
盘上 ckpt 的 `nr_zoned_zones`）。`nr_cache_zones`（`dm-rtier-internal.h`）只是
「SSD 仿真 zone 数」，**不是边界**，不参与任何 zone id 计算。它与「可用 cache
数据 zone 总数」`zmd->nr_cache` 是两个量（后者 = `nr_cache_zones − 2×nr_meta_zones
− (runt ? 1 : 0)`，从不递减）。访问器 `rtier_nr_cache_zones()` 返回的是
`zmd->nr_cache`，不是 `zmd->nr_cache_zones`——写 checkpoint 时必须直接读
`zmd->nr_cache_zones` 字段。

### 3.6 runt zone（量化布局，计数两侧不对称）

工具接受 zoned 设备容量非 zone 整数倍（runt）。全局地址空间按
`nr_zones × zone_nr_sectors` 量化，runt 占一个全局 zone id 和 bitmap 槽但**永不
分配**；它在 SMR 真实末尾与 SSD `block_offset` 之间留一个洞，无人寻址。

**两侧计数不对称（必须保持）**：

- **SMR 的 runt 不计 usable**：内核 `rtier_init_zone()` 判
  `len != zone_nr_sectors` 就标 `RTIER_OFFLINE` 并提前 `return`，`nr_useable_zones`
  不递增；工具 `dmr_locate_metadata()` 同理 `continue`。
- **SSD 的 runt 仍计 usable**：内核 `rtier_emulate_zones()` 先 `nr_cache_zones++` /
  `nr_useable_zones++`，**再**标 `RTIER_OFFLINE`。只是不可分配。

「被计入 usable」与「可分配」是两件事。走查按设备（`block_offset` 升序），不要用
全局扇区游标。详见 [`metadata-format.md`](metadata-format.md)。

---

## 四、磁盘格式（总览）

块大小恒 4KB。**逐字段细节、偏移、恢复语义见 [`metadata-format.md`](metadata-format.md)**，
此处只给布局图 + 关键不变量。

### 4.1 布局图

```
SSD（常规设备，全局 zone id 从 nr_zoned_zones 起）：
  primary SB  ── 在全局块 nr_zoned_zones × zone_nr_blocks（不在全局块 0）
  secondary SB ── 下一个元数据 zone
  每套 = SB + chunk 映射表(nr_map_blocks) + 影子表(nr_shadow_blocks) + 位图(nr_bitmap_blocks)

SMR（顺序设备，全局 zone id 0 起）：
  zone 0（须为常规区/conv）：
    block 0 : tertiary SB（身份 + 特性位，不参与几何校验）
    slot A / slot B（ping-pong，每槽）:
      checkpoint SB + map 镜像 + 影子表镜像 + per-block CRC 数组
```

### 4.2 关键不变量

- **超级块两套 + 魔数两处定义**：`RTIER_MAGIC`（`dm-rtier-internal.h`）与
  `DMR_MAGIC`（`tools/src/dmr.h`）必须同步，取值 `'RTIR'`（`0x52544952`，
  小端落盘 `RITR`），刻意区别于 dm-zoned 的 `'DZBD'` 使两者互拒。checkpoint 魔数
  `RTIER_CKPT_MAGIC` / `DMR_CKPT_MAGIC` 取值 `'RTCK'`，两处同步。
- **primary 不在全局块 0**：`sb_block = nr_zoned_zones × zone_nr_blocks`（内核
  `rtier_write_sb()` 用 `sb->zone->id << zone_nr_blocks_shift` 算绝对块号；primary
  SB 的 zone->id = nr_zoned_zones）。只有 tertiary SB 在 SMR 块 0。写超级块走
  `dmr_write_super(..., tertiary)` 的显式形参，不要从 gen/offset 推断。
- **两套副本以 generation 选优**：`rtier_load_sb()` 取 gen 高者，一套损坏可从另一
  套恢复；flush 用「log 集先写、log SB gen 翻转、再写主集」的批原子性。
- **结构体逐字节一致 + packed**：`struct rtier_super` ↔ `struct dm_rtier_super`、
  `struct rtier_map` ↔ `struct dm_rtier_map`、`struct rtier_ckpt_super` ↔
  `struct dm_rtier_ckpt_super`。元数据版本 `RTIER_META_VER` / `DMR_META_VER` = 1
  （fork 从 1.0.0 起算、首个发布格式）。
- **checkpoint 镜像（RTCK + 双槽 ping-pong）**：只镜像 map（加影子表），不镜像
  位图。写序 = 镜像 → CRC → flush → SB，撕裂写 = CRC 失配 = 整槽拒绝。内核 CRC 数组
  **逐页分配**（`ckpt_crc_pages[]`），访问逐页寻址。镜像刷新信号 `ckpt_map_seq++`
  单点落在 `rtier_shadow_set_disk()`（影子表磁盘写漏斗）。
- **影子表**：`nr_shadow_blocks = ceil(nr_chunks/1024)` 块，紧跟 map 之后，每 chunk
  一个 `__le32` zone id，`RTIER_SHADOW_UNMAPPED`（0xFF）= 无影子。

---

## 五、I/O 数据流

```
bio
 └─ rtier_map()                        入口，按 chunk 拆分（跨 zone 的 bio 先 dm_accept_partial_bio 切齐）
     └─ rtier_queue_chunk_work()       按 chunk 号哈希到 per-chunk 工作项；
                                        chunk 空闲且 op 属 fast path 集合时内联，否则进 workqueue
         ├─ 读（路径 B）：read_acquire → 内联 rtier_handle_bio_fastpath(cw=NULL)
         ├─ 写（无读者在飞）：建 cw + is_inline=1 → 内联 D2b
         └─ 其余：排队 + queue_work → worker rtier_chunk_work()
              └─ rtier_handle_bio() → handle_read / handle_write / handle_discard
```

### 5.1 bio 入口与按 chunk 串行化

`rtier_map()`（`dm-rtier-target.c`）先做 dying 检查、块对齐检查，把跨 zone 的 bio
切成整 zone 内，再交给 `rtier_queue_chunk_work()`。**按 chunk 串行化是关键设计**：
同一 chunk 的所有 bio 进入同一个 per-chunk 工作项顺序处理，保证顺序区写指针推进
不被并发打乱；不同 chunk 之间并行。工作项本体是 `struct dm_chunk_work`，挂在分片
xarray（`chunk_rxtree[RTIER_CHUNK_TREE_SHARDS]`）里，带 per-cw spinlock。

### 5.2 内联 fast path

chunk 无挂起 work 时，READ/WRITE/DISCARD/WRITE_ZEROES bio 在提交者上下文内联处理
（D1/D2b 直通），只有「chunk 已有 work 在队/在跑」才走 workqueue。两个正确性支柱：

- **INLINE 标记协议**：`cw->is_inline` 置位期间，同 chunk 的并发 bio 只
  `bio_list_add`、绝不 `queue_work`（「排队 ≠ 等待」；queue_work 会与内联处理并行
  破坏 per-chunk 串行）。内联收尾在 chunk_lock 临界区内完成「查 bio_list → 决定
  移交 → 清标记 → 放创建引用」单点交接。
- **预检钉住 + miss 移交**：内联路径绝不等待自己提交的 I/O。处理前用
  `rtier_bitmap_pins_acquire()` 把本 bio 所需位图 mblk 全部钉住（dzone/bzone 按
  「到 zone 末尾」的范围铁律，影子位图 P2/P4 全 zone）；任一 miss 即把 bio
  **无损放回队头移交 worker**。

**禁止任何「submit 后 wait」形态**（不只在 mblk——free_zone 的 seq reset 与
`blkdev_report_zones` 同款禁令）：块层把 `current->bio_list` 包在整个
`->submit_bio` 外，内联期间提交的 bio 要等 map 返回才派发，等待永不醒。落地
金丝雀：`rtier_get_mblock_slow()` 入口 `WARN_ON_ONCE(current->bio_list)`。

移交（defer）只在上报点做一次（unwind + 队头回放 + per-bio 引用），queue_work/
清标记/放引用只在收尾单点。defer unwind 次序 = 先 `bioctx->zone = NULL` +
`rtier_put_chunk_mapping` 后显式 `rtier_deactivate_zone`（反序会撞 W6 内联 reset
死锁）。完整位图消费清单 W1–W6 / P1–P5 见本文 §五（I/O 数据流）。

### 5.3 读（无锁读，路径 B）

读**不再建 cw**，改用 per-chunk `chunk_readers`/`chunk_writers` 原子计数。读命中走
`rtier_get_chunk_mapping_lockless()`（`dm-rtier-zone.c`）：锁外 `READ_ONCE` 读映射 →
`rtier_activate_zone` → 查 RECLAIM 位 → 复验映射。这与你
`rtier_lock_zone_reclaim()` 置位后复验 active 构成**双向协议**。LRU 旋转受
`lru_throttle_hz` 节流（共享头 `dm-rtier-lru-throttle.h`；「put 侧承担旋转」只对
无锁读成立）。完整读写者协议与正确性论证见 [`pathb-protocol.md`](pathb-protocol.md)。

### 5.4 写

- 目标是 cache zone：直接随机写，置有效位（validate dzone + invalidate
  bzone，W3）。
- 目标是 sequential zone 且写入紧接写指针：追加写，推进 `wp_block`（D2b direct
  write）。
- 目标是 sequential zone 但写入不对齐：写入缓冲 zone（必要时先分配 bzone，W4）。
  分配永远只取 cache zone（`alloc_flags = CACHE if nr_cache`）；chunk 只有经回收
  迁移才会落到顺序区。退化布局（nr_cache==0）被 ctr 硬拒；`rtier_bio_alloc_dev()`
  恒返回 0，不存在 RND 分配回退。

### 5.5 discard / write-zeroes

只清有效块位图。SSD 侧真正空间释放分两层：

- **逻辑层**：位图清空后 zone 权重归零，由回收（`rtier_reclaim_empty`）或 bio 路径
  的 `rtier_put_chunk_mapping()`（只对缓冲 zone 直接释放）摘回 unmap 列表。
  `rtier_reclaim_empty` 覆盖 SSD cache 与 SMR 常驻两类空数据 zone（weight==0 且无缓冲的已映射 seq zone 也是回收候选、不受 reserved 空池门控；
  硬 seq 的物理复位经 flush-first reset worker 异步执行，unmap 先落盘再
  ZONE_RESET）。
- **物理层**：`rtier_free_zone()` 把常规设备上的 cache zone 挂进 discard staging
  列表；`rtier_flush_metadata()` 在锁区内成功路径把 staging 按批次 splice 进
  discard 队列；`discard_wq` 的 worker 逐 zone `blkdev_issue_discard()`。

全盘首次 TRIM 不自动执行（live reload 时 ctr 读到的元数据可能落后），由
`dmsetup message <dm> 0 discard` 显式触发。zoned 侧只用 zone reset，不走 discard。
细节见第九节。

### 5.6 flush

`rtier_flush_work()` 由独立的有序工作队列（`rtier_fwq_*`）驱动：调
`rtier_flush_metadata()` 把脏 mblk 写回（log 集 → log SB gen 翻转 → 主集 → 主 SB）、
推进 generation、处理排队的 flush bio、最后调 `rtier_discard_splice_staging()`。

详细协议见本文 §五（I/O 数据流）与
[`pathb-protocol.md`](pathb-protocol.md)。

---

## 六、回收 reclaim

`dm-rtier-reclaim.c` 的延迟工作项周期性运行，每个后端设备一个实例
（归 `struct rtier_migrate.reclaim[]` 持有，经 `rtier_dev_reclaim()` 访问）。

### 6.1 触发策略

| 参数 | 值 | 含义 |
| --- | --- | --- |
| `reclaim_cache_free_hwm`（模块参数，per-target） | 20% | cache 空闲比例 ≥ 此值时停止回收（分层存储高水位门） |
| `reclaim_heartbeat`（模块参数，per-target） | 10 秒 | 无可回收或门关闭时，reclaim work 的重入队周期（心跳重试） |

判定链：`rtier_should_reclaim()` 先查 SUSPEND、dev0 短路、FORCE 一次性
旁路，最后唯一判定是 tiering 门——`rtier_migrate_decide() == EVICT`（cache 空闲低于
回收线，或 `hwm=0` 的 gate-off 哨兵）。复制 ioprio 为 IDLE 让路，因此不需要「空闲才
回收」与「繁忙强制/停回收」的让路职责。门判定算术单一来源是共享头
`dm-rtier-reclaim-hwm.h`：`hwm=0` 恒回收、`hwm=100` 只是「≈恒回收」
（`p_unmap==100`、cache 全空无可迁数据时门仍不判 EVICT，但此时无数据可迁）、
`>100` 钳到 100。手动触发：`dmsetup message <dev> 0 reclaim`（同样受门控）。

### 6.2 搬迁方向与候选选择

- **bzone → 顺序数据区**（合并非对齐写，`rtier_reclaim_buf` / `rtier_reclaim_seq_data`）。
- **cache 数据区 → 顺序数据区**（腾出可随机写资源，`rtier_reclaim_rnd_data`）。

搬迁经 `dm_io()` 直连（显式 ioprio），只复制有效块，完成后更新映射与
位图、复位源 zone。
回收源只有 cache 数据区（SMR 常规区归入顺序池，不是独立随机数据区）；
回收目标只有顺序数据区（硬件 seq + 常规区）。
候选选择是**类内冷优先**（对上游的刻意偏离）：buffer 候选取 LRU 头（最冷），不取
「最重」（最重的满 buffer 往往最热，应最后迁走）。**只保证类内最冷，不保证跨类
顺序**——non-buffer 数据 zone 第一趟可锁即返回，冷 buffer 仅当数据 zone 都不可锁
才被选中。文档不得写「热数据最后走」。

`reclaim_cache_free_hwm` 门判定算术在共享头 `dm-rtier-reclaim-hwm.h`（内核 +
tests/unit 同一份代码）。reclaim work 尾部 requeue 走心跳（per-target
`reclaim_heartbeat`，默认 10 秒）而非无条件 delay-0 重排，禁热旋；-EINTR
（reclaim 的 progress 恒 NULL，TERMINATE 打断没有进度）用短延迟
`RTIER_RECLAIM_EINTR_DELAY`（HZ/20）让 waiter 完成交接，并计入
`err_streak`，达到上限后回落心跳；成功 pass（`ret == 0`）必须在
`!rtier_should_reclaim()` 早退之前清零 `err_streak`（`-EBUSY` 不清）。worker
自身的尾部排程用 `queue_delayed_work()`，避免覆盖并发的 delay-0 紧急请求；
`rtier_schedule_reclaim()` / `rtier_reclaim_force_one()` 仍用
`mod_delayed_work(..., 0)`。

---

## 七、分层提升（SMR → SSD）

`dm-rtier-promote.c` 把热的 SMR 常驻 chunk 搬回 SSD，与回收的降级方向互补。判定/
协议算术单一来源是两个共享头 `dm-rtier-tier-heat.h` / `dm-rtier-tier-ghost.h`。

### 7.1 heat（批量方向）+ ghost（即时方向）

- **heat**：per-chunk u16 热度数组，**永不清零**（跨迁移存活；清零 = bug）。SMR
  常驻 chunk 的**读与写都加热**（已映射 SMR chunk 的写不产生 cache 映射，bzone
  缓冲 + reclaim_buf 整区复制恰是高代价模式）。u16 饱和自增、老化 pass 折半。数组
  **无锁遍历**（`READ_ONCE`/`WRITE_ONCE`、benign race），不得持 spinlock 或 map_lock
  走全数组；status 的 heat-sum 读老化 pass 快照，不得扫 heat[]。kvzalloc 配 kvfree。
- **ghost**：512 槽开放寻址表（探测窗 8 槽、`RTIER_GHOST_PROBE_LIMIT`）只记「最近
  被降级 chunk」。空槽哨兵 `RTIER_PROMOTE_UNMAPPED`（= `RTIER_MAP_UNMAPPED`，
  0xFF 初始化），删除用墓碑 `RTIER_PROMOTE_TOMBSTONE` 懒删除。**推入点唯一**：
  `rtier_reclaim_rnd_data()` 成功分支 map_lock 临界区内、且 `rtier_is_cache(dzone)`
  （rnd 源是 SMR 内部搬迁不是降级）。条目只能在提升 work 成功后摘除。

### 7.2 同步域与锁序

同步域只有**一把 `promote->lock`**（spinlock，覆盖 ghost 表 + heat_cands + 全部计数
器）。锁序 **map_lock → promote->lock，绝不反向**；持锁不跨 kcopyd/flush/alloc/等待。

### 7.3 复制状态与续传

提升复制状态**必须自有 ctx**（`&zrc->copy_ctx` 传提升 = 双等待者同位误唤醒 = 数据
在飞即判有效的 P0 损坏）。复制进度走独立 `sector_t *progress` 参数（NULL = 从 0 开始
不回报，reclaim 三调用点恒传 NULL；因此 reclaim 的 -EINTR 只来自 TERMINATE，没有
可续传进度，走 reclaim work 尾部短延迟 + err_streak 回落，不按提升切片处理）。
**-EINTR 是设计内行为不是错误**（并发读置 TERMINATE），提升必走**续传重试**：续传前
复验源 wp_block/weight（快照存 copy_wp/copy_weight），变则整体重来；**retry 双计数**
（active 100 / eintr 3 各自独立）；耗尽置 10s 冷却限频；任一 ghost abandon/
give-up（含 gate reject）也在 `promote->lock` 内原子置 cooldown，读路径按
`ghost-hit-cooldown` 跳过，避免每次读都重新分配 request_id。非 -EINTR 错误放弃
不重试。**不得写「热图兜底」**——热图与 ghost 同一套复制流程、同一 TERMINATE 抢占
（持续高压读的 chunk 延迟到读压消退，语义可接受）。

### 7.4 work 形态与退避

单一 ordered worker（`promote->work`）+ 内嵌队列（ghost 表 + heat_cands 数组，零
运行时分配）。每轮恰好一个到期请求（`next_ts <= now`）。**退避延迟恒 HZ/10**；
**回合结束自续队是硬规则**（队列非空必须按 `promote_rearm_delay()` 自续，只有空才
不自续；退避路径只更新 next_ts、不得自行 mod_delayed_work）。**suspend 三件套** =
置位 → cancel（timer 项）→ flush（在飞项），缺一不可。失败路径全部有计数
（gave-up / gated / gated-scan / drained / ghost-drops / promote-err）。

### 7.5 参数与禁用

`tier_heat_age_period` 钳制 [1, 86400]；`migrate_batch` 钳制 [1, 16]
（`RTIER_TIER_PROMOTE_QUEUE_MAX`）；`tier_promote_free_hwm` 默认 30（提升门，与回收
门 20 形成滞后带 [20,30)）。**`reclaim_cache_free_hwm == 0` 或 nr_cache == 0
（退化布局，已 ctr 硬拒，仅防御性判定）→ 提升整体禁用**。开关层级：`tier_enable`
总开关（默认 1 = 开箱启用；0 = 旧行为）×
`tier_promote_ghost`/`tier_promote_heat` 机制开关（默认 1，两级 AND）。

---

## 七·五、合并迁移管理器（统一提升与回收的决策层）

reclaim（SSD→SMR 逐冷）与 promote（SMR→SSD 提热）的**决策层**统一为
单一 migrate 实例（执行层仍各自保留 budget/锁/触发）。判定算术单一来源是共享头
`dm-rtier-migrate-dir.h`（内核 + tests/unit 同一份代码）。

- **方向单源**：净迁移方向只由 `rtier_migrate_direction(free_pct, reclaim_hwm,
  promote_hwm, gate_off)` 判定——`free < reclaim_hwm` 或 `gate_off(hwm==0)` → EVICT；
  `free >= promote_hwm` → PROMOTE；带内 → NONE。两个 hwm 先经 `rtier_migrate_hwm_norm()`
  钳 `>100 → 100`。快路径 `rtier_should_reclaim`（EVICT）与慢路径
  `rtier_promote_gate_open`（PROMOTE）都经它，**不得就地重写方向判定**。
- **带内 swap（净零）**：`[reclaim_hwm, promote_hwm)` 内的 NONE 不再是「拒绝」，而是
  **swap**——提热最热 SMR chunk + 逐冷最冷 SSD chunk，热集净零流动。reclaim 侧用
  `RTIER_RECLAIM_FORCE` 一次性标志旁路门逐冷一个；promote 侧用 `req->force` 旁路
  Step 0 门复评。缺任一侧旁路 = 只逐不提或只提不逐（净迁移非零、热集不流动）。
- **紧急模式**：`migrate_emergency_free_hwm`（默认 10，0 禁用）下 `free < 阈值` 时
  快路径 `throttle=100` 全速逐冷（不等 idle/busy），慢路径提升/swap 因方向恒 EVICT
  自然停摆。**紧急阈值严格低于回收地板**（`reclaim > 0 && emergency >= reclaim` 时
  禁用紧急态；`reclaim == 0` 门已关、恒走 EVICT 不钳制）。
- **per-chunk 冷却（构造性防抖）**：`migrate_dir[]`（IN/OUT）+ `migrate_last[]` 记录
  每 chunk 最近一次迁移方向+时间；反向迁移须过 `2×period` 冷却窗（`time_before` 防
  jiffies 回绕）。swap 选最热候选时跳过冷却窗内刚逐的 chunk（`cooldown_skip++`）。
- **swap 绝对热度否决**：swap 前用 `rtier_promote_peek_victim_heat()`
  （side-effect-free 的受害 peek）取 LRU 最冷受害 zone 的热度，`rtier_migrate_swap_worth
  (hot, victim)` **严格 `hot > victim`** 才放行——相等即否决（防「热度持平仍反复 swap」
  乒乓），否决计数进 `migrate->vetoed`。这是**尽力而为/欠否决**语义（peek 与决策间无
  锁窗口、受害可能已被并发搬走/重分配）；判定只取 peek 受害热度、不扫全数组。
- **cache 命中加热**：`rtier_promote_bio_observe()` 的 cache 命中分支做
  `rtier_heat_bump()`——读命中的热 chunk 才可能成为 batch 候选；SMR 常驻读/写加热规则
  不变（7.1）。**batch 冷却防抖**：batch 提升里 cooldown 期内同一 chunk 不得再次进入
  复制（`RTIER_MIGRATE_IN_COOLDOWN` 输出参数）。
- **reclaim 归 migrate 所有**：`struct rtier_migrate` 持有 `reclaim[2]`，target.c 经
  `rtier_dev_reclaim()`/`rtier_dev_reclaim_set()` 访问（不 include internal.h）。
- **观测**：status 尾 `migrate promoted/swapped/cooldown-skip/no-candidate/emergency`
  （append-only，`migrate` 段，`promoted` 复用 promote 的 `moved`）。

## 七·六、可调参数 per-target 化

19 个行为/调优参数从全局 `module_param` 改为 **per-target**（每 target 独立一份，存
`struct rtier_metadata.params`，覆盖 tiering/reclaim/discard/ckpt/lru 四个域）；9 个
debug 钩子（`tier_debug_copy_slice`/`tier_debug_bdev_dying`/
`tier_debug_reclaim_invalidate_fail`/`tier_debug_zone_readonly`/
`tier_debug_flush_primary_fail`/`tier_debug_trace_drop_last`/
`tier_debug_trace_key_delay_ms`/`migrate_debug_cooldown_secs`/
`migrate_debug_ghost_cooldown_secs`）**保持全局**。`module_param` 保留为「新 target 的默认值」。

- **ctr 冻结**：`rtier_<域>_params_ctr(zmd)` 在 ctr 时把模块参数默认拷贝进
  `zmd->params`（冻结）。运行期改 `/sys/module/dm_rtier/parameters/*` **只影响后续新建
  target**，不再到达已存在 target。
- **双配置通道**：
  - ctr table 可选参数 `0 <size> rtier <cache> <zoned> [<key>=<value> ...]`（构造期）；
  - `dmsetup message <dev> 0 param <name> <value>`（运行期，`rtier_param_set()` 19 路
    派发到 setter；非法名 `-ENODEV`、非法值 `-EINVAL`）。
- **reload 回退**：`dmsetup reload` 重跑 ctr、params 重新从全局默认拷贝 → message 改动
  **静默回退**。`STATUSTYPE_TABLE` 回显 ctr 时的 `key=value` 覆盖（`struct rtier_target.
  ctr_params[]`），使 `dmsetup table` → reload 能往返覆盖值；裸表（无覆盖）则回默认。
- **归一化在 setter 内**：hwm/period/batch/pressure 六参数在 setter 内走共享头
  `*_norm` 钳制后再 `WRITE_ONCE`——**存储值即生效值**，`param` 段报的是钳制后的值
  （如 `hwm=150` 存为 100、`period=0` 存为 1）。
- **观测三方**：status 尾 `param` 段报 **生效值**（19 个，恒发射，append-only）；
  `--status` 的 `PARAMETERS` 显示 25 项（19 per-target + 6 个全局 debug 钩子）；
  另 4 个模块参数（`zone_size_mb`/`tier_debug_flush_primary_fail` 和 2 个 trace
  测试钩子）不在该段；`--dump` 离线读 sysfs 报**默认值**（标注 `(defaults)`）。逐 token 见
  [`status-protocol.md`](status-protocol.md) §3.13。

## 七·七、SMR 流量 QoS 分层（块层 ioprio）

后台复制（reclaim/promote）与前台读在 SMR 上争带宽。复制引擎从
`dm_kcopyd` 迁到 `dm_io()` 直连，从而给复制 I/O 显式打 ioprio（kcopyd 硬编码
`IOPRIO_DEFAULT`、不透出 ioprio，见 [`qos-ioprio.md`](qos-ioprio.md)）。

- **ioprio 让路（相对优先级）**：`shared/dm-rtier-qos.h` 单点定义
  `enum rtier_qos_class` → ioprio 映射——reclaim/promote = `IOPRIO_CLASS_IDLE`（后台
  让路）、紧急回收 = `IOPRIO_CLASS_RT`（cache 告急抢占）、用户读 = 应用自设（clone
  保留，模块不改）。mq-deadline 按 RT→BE→IDLE 派发、`prio_aging_expire=10s` 防饿死。
- **throttle 限速（绝对带宽上限）**：绕开 kcopyd 后其内置速率记账消失，改在
  `struct rtier_copy_ctx` 内重建令牌桶（`rtier_copy_throttle_start/finish`，照抄 kcopyd
  `io_job_start/finish`），只做「绝对上限」（默认 90、紧急 100），不再按 idle/busy 动态
  调档——让路交给 ioprio。
- **复制引擎改造**：`rtier_copy_region()` 分块（512KiB 弹跳缓冲）读源→`DM_IO_VMA`
  →写目的，两步均 `dm_io()` 显式传 ioprio；硬 seq 的 `align_wp`/wp 推进/失败即停语义
  保留（整 run 成功才推进 wp）；软 seq 随机写、无顺序约束。reclaim 与 promote 各自
  独立 `dm_io_client` + 弹跳缓冲。
- **顺序约束收窄**：软 seq 随机写、ioprio 重排无害；只剩硬 seq 有顺序写约束——靠模块
  单飞串行 + `align_wp` 自保，同一硬 seq zone 不混 ioprio class（防 mq-deadline 2024
  「同 zone 不同优先级」bug）。
- **观测**：status 尾 `qos` 段（`param` 之后，恒发射）报三引擎的 class/throttle/在飞
  jobs；`--status`/`--json` 同步解析，逐 token 见
  [`status-protocol.md`](status-protocol.md) §3.14。

---

## 八、SMR 影子 zone

提升后的 chunk 在 SMR 上保留一份**影子副本**（影子表：每 chunk 一个 `__le32` zone
id），实现**零回写驱逐**：驱逐时只丢 SSD 副本、不回写，直接把 chunk 重映射到影子
zone（「提升 → 驱逐 → 提升」循环零 SMR 写）。

**语义分叉（混同即损坏）**：

- **写失效 = 整体失效**：SSD chunk 被**写** → 影子整体失效（清表项 + 整体清位图 +
  入队 reset；整 zone invalidate 在 map_lock 内联执行，一次 4K 写串行化全部 chunk
  映射直至若干位图块读完——P1 同批落盘禁止异步化，代价是刻意的）。
- **discard = 部分同步、不失效**：被 **discard** → 影子**不失效**，被删块的位图同步
  镜像到影子（漏掉镜像 = 驱逐切回后已删块复活 = 静默数据损坏）。

**核心硬规则**：

- **任何路径不得对影子 zone 调 `rtier_unmap_zone`**（锚点 chunk 的 map 条目属于
  cache 权威副本，调它 = 静默数据丢失；UNMAPPED 锚点则 free 二次入链）。
- **摘除先同步 invalidate 位图，reset 只做异步物理动作**：reset 工作每 zone 先
  flush 再 reset。
- **reset 工作批满（8）自续队**（延迟 HZ/10，单 arming 权威）；drain 按 ≤8 zone
  一批、批间释放 flush 锁。
- **影子计数不进 free 列表**：`dmsetup status` 的 sequential free 直接反映影子占用；
  只有 reset 完成才 +1。
- 挂载归一化的 reset kick 全部推迟到 orphan sweep 之后；`rtier_promote_shadow_take`
  入口先判 `promote->shadow == NULL`（锁之前）。

**阴影镜像在 recover 内就地转 host 序**后直读（`dmr_recover` 内不再二次
`__le32_to_cpu`）。细节见本文 §八（SMR 影子 zone）。

---

## 九、物理 discard 机器

`dm-rtier-discard.c`。流水线：`rtier_free_zone()` → staging → flush 门控 splice →
`discard_wq` worker 批量 `blkdev_issue_discard`。完整不变式：

1. **splice 只在 flush 锁区内成功路径**：`rtier_flush_metadata()` 的快路径（无脏块）
   与慢路径（写回后）都调 `rtier_discard_splice_staging()`，err 路径不得经过——flush
   失败时 staging 原样保留。
2. **set PENDING 先于让 worker 可见**：splice 的置位在 `discard_lock` 临界区内完成，
   refill 用 `test_and_set_bit` 先于挂链。反序 = 僵尸 zone（pending 置位但不在
   discard_list，alloc 永远跳过）。
3. **每 zone 收尾 `list_del_init(&zone->discard_link)` 先于 clear PENDING**：反序时
   clear 后 zone 可被 realloc+re-free，discard_link 被复用，worker 的 del 撕坏 staging。
4. **STOP 位四重检查**：worker 入口 / 每 zone 之间 / drain 条件 / refill 条件（另加
   splice 门控），缺一处 suspend 期间都有 discard 在飞或新入队。
5. **双 cap**：`discard_batch_count`（zone 个数，默认 64，0644）与
   `RTIER_DISCARD_BATCH_SECTORS`（4GiB 扇区）取小。常量/纯算术在共享头
   `dm-rtier-discard-cap.h`（`rtier_discard_cap_calc()`）。

其他关键点：alloc 跳过 pending 不等待；`discard_link` 双列表共用，STAGED ↔ PENDING
迁移在 map_lock 内；message 全盘扫描用 unmap 列表游标 + 预算必终止；
`NO_DISCARD` 用独立 `discard_flags` + bit 语义；discard_wq 用 `WQ_MEM_RECLAIM` 且在
shrinker 之前创建。详见本文 §九（物理 discard 机器）。

---

## 十、并发与锁模型

| 锁/同步原语 | 保护对象 | 锁序/备注 |
| --- | --- | --- |
| per-chunk 工作项（`dm_chunk_work`） | 同 chunk 的 bio 队列（`bio_list`）、`is_inline`、引用计数 | xarray + RCU + per-cw spinlock；**chunk 串行**；refcount 只 `inc_not_zero`；释放 = dec-to-0 → 放锁 → `xa_erase` → `kfree_rcu` |
| `map_lock`（mutex，`zmd->map_lock`） | 映射表条目、zone 的 map/free 列表、位图结构性变更 | 大量路径持有；bio 映射分配/回收、reclaim 迁移、discard 列表迁移都在其内 |
| `promote->lock`（spinlock） | ghost 表 + heat_cands + 全部 promote/shadow 计数器 | **锁序 map_lock → promote->lock，绝不反向**；只护短临界区 |
| `mblk_lock`（spinlock） | mblk 脏列表、mblk 状态位 | 短临界区 |
| `mblk_sem`（rw_semaphore） | 元数据内容（bio 路径持读锁、flush/ckpt 快照持写锁） | 读锁挡不住 reclaim 改 map（reclaim 只持 flush 锁 + map_lock） |
| flush 锁（`mblk_flush_lock`，mutex） | flush/ckpt/影子表快照互斥 | `rtier_flush_metadata()` 持写侧；reclaim/promote 提交段、影子表写、ckpt 快照都要持 |
| `discard_lock`（spinlock） | discard staging/discard_list 的原子记账与队列 swap | 锁序 map_lock → discard_lock，不允许反向 |
| 路径 B `chunk_readers`/`chunk_writers`（atomic_t 数组） | 读-写互斥（读无 cw） | `read_acquire` 双验序；`op_is_writer` 三态；「无 cw」不再等价于「无 bio 在飞」，须补 `R==0` 检查 |

**关键死锁/竞态规避**：

- **内联禁 submit+wait**：块层把 `current->bio_list` 包住 submit_bio，内联等待永不醒
  （`rtier_get_mblock_slow` 金丝雀兜底）。
- **UAF 规避**：xarray + RCU + `refcount_inc_not_zero`；mblk 用
  `rtier_get_mblock_fast` 的 RCU 读 + `refcount_inc_not_zero`。
- **双向协议**：无锁读「activate 后查 RECLAIM」与 `rtier_lock_zone_reclaim`
  「置位后复验 active」闭合两侧窗口；reclaim 放弃路径只许逐字 `clear_bit_unlock` +
  `wake_up_bit`（不得「规范化」成 `rtier_unlock_zone_reclaim`，那带 WARN 会风暴）。

---

## 十一、观测与调试

状态段逐 token 语法在 [`status-protocol.md`](status-protocol.md)；`--dump` 字段也在
[`status-protocol.md`](status-protocol.md)。此处只讲**设计原则**：

- **append-only 扩展**：`rtier_status()` 新 token 只追加在 discard 段之后的 debug
  扩展区末尾（前面字段位置不动），旧解析器止于旧 token、新解析器对缺失扩展做可选
  解析不失败。`--status` 解析不到新段只打警告。
- **getter 暴露私有状态**：私有状态经 getter 暴露（声明进 `dm-rtier.h`，实现落元数据
  层文件，`target.c` 不 include `internal.h`）——`rtier_mblk_status`、
  `rtier_reclaim_status`、`rtier_weight_sum_status`、`rtier_tier_status`、
  `rtier_tier_weight_status`、`rtier_promote_status`、`rtier_shadow_status`。
- **t23 交叉验证**：新字段要有独立真相源交叉验证或结构性断言（t23 模式）；
  纯格式化/分类逻辑放 `dmr_dumpfmt.c` 进 `tests/unit` 单测。

---

## 十二、与上游的差异

| 项 | 上游 `dm-zoned` | 本 fork `dm-rtier` |
| --- | --- | --- |
| 重命名 | 模块 `dm_zoned`、target `zoned`、前缀 `dmz_/DMZ_`、工具 `dmzadm`、魔数 `'DZBD'` | 模块 `dm_rtier`、target `rtier`、前缀 `rtier_/RTIER_`（内核）/`dmr_/DMR_`（用户态）、工具 `dmradm`、魔数 `'RTIR'` |
| 设备模型 | 单/多设备 | 固定两设备（SSD + 单 HM-SMR），`argc == 2` |
| 全局 zone id | 常规设备在前 | **SMR 在前 id 0 起、SSD 在后**（扩容 SSD 不移动 SMR id） |
| 恢复 | 无 | recovery checkpoint 镜像（RTCK + 双槽 ping-pong，SSD 损坏可从 SMR 重建元数据） |
| runt zone | 不支持 | 量化布局 + 两侧计数不对称 |
| 物理 discard | 无 | SSD 空闲空间 TRIM（staging→flush 门控→worker） |
| 观测 | 基础 status | debug 扩展段（mblocks/reclaim/weight-sum/tier/promote/shadow/bio-path/cw-work/pathb） |
| 分层 | 无 | cache 高水位门控 + 类内冷优先 + heat/ghost 提升 + SMR 影子 zone |
| 读热路径 | 读也建 cw | 路径 B 读无 cw（readers/writers 协议） |

**六处 bug 修复**（详见 `upstream-issue-*.md`）：① 写指针归一化（`dmr_zone_wp_block`，修堆越界）；② 写指针
偏移（多设备下不破坏 `ULLONG_MAX` 哨兵）；③ 未初始化内存（`dev->bdev` memset）；④
内核空指针解引用（`rtier_lookup_secondary_sb()` 失败置 `sb[1].dev=NULL`，调用者
`rtier_dev_err` 解引用 oops——**上游未修**，本分支改为
`rtier_dev_err(zmd->sb[1].dev ? : zmd->sb[0].dev, ...)` 回退）；⑤ zoned 设备读走
缓冲 I/O 不可靠（改 `O_DIRECT`）；⑥ `--check` 检出错误仍返回 0（改返回 -1）。
指向 [`../README.md`](../README.md) 与 `upstream-issue-check-segfault.md`、
`upstream-issue-dm-zoned-null-deref.md`。

---

## 13、代码地图

### 13.1 内核（`kernel/`，单个模块 `dm_rtier.ko`）

| 文件 | 职责 |
| --- | --- |
| `kernel/dm-rtier-target.c` | DM target 接口层：`rtier_ctr`/`dtr`/`map`/`status`/`message`/`ioctl`，bio 热路径（fast path、路径 B、chunk work） |
| `kernel/dm-rtier-zone.c` | zone 生命周期 + chunk mapping（`rtier_init_zone`/`emulate_zones`、`rtier_get_chunk_mapping[_lockless]`、`rtier_alloc_zone`/`free_zone`、LRU） |
| `kernel/dm-rtier-reclaim.c` | 回收层：后台 GC，把数据从缓存搬到顺序区；门判定、候选选择、ghost 推入点 |
| `kernel/dm-rtier-promote.c` | 分层提升 + SMR 影子：heat + ghost、提升 worker、影子生命周期（take/invalidate/reset/normalize/drain） |
| `kernel/dm-rtier-discard.c` | 物理 discard + `discard_batch_count` 参数（staging/splice/refill/worker/message） |
| `kernel/dm-rtier-flush.c` | 超级块写 I/O + 脏块落盘 + `rtier_flush_metadata` |
| `kernel/dm-rtier-metadata.c` | 元数据核心：accessors/锁 + ctr/dtr（组装根）、getter（status 观测） |
| `kernel/dm-rtier-mblock.c` | 元数据块缓存 + shrinker + `rtier_get_mblock_fast/slow`（金丝雀） |
| `kernel/dm-rtier-ckpt.c` | checkpoint 镜像 + ckpt 模块参数 |
| `kernel/dm-rtier-load.c` | 超级块检查/读取/恢复（含 `rtier_load_sb` 空指针回退修复） |
| `kernel/dm-rtier-bitmap.c` | 有效块位图操作 + zone 权重 + 位图钉住原语 |
| `kernel/dm-rtier.h` | 公共头：数据结构、zone 状态位、跨文件函数声明 |
| `kernel/dm-rtier-internal.h` | 元数据层私有头：磁盘格式、私有结构体、内部函数声明 |

### 13.2 共享纯 C 头（`shared/`，内核 + `tests/unit` 同一份代码）

| 头 | 职责 |
| --- | --- |
| `shared/dm-rtier-discard-cap.h` | discard 批量双 cap 与 `rtier_discard_cap_calc()` |
| `shared/dm-rtier-reclaim-hwm.h` | 回收门判定 `rtier_reclaim_gated()`/`rtier_reclaim_hwm_norm()` |
| `shared/dm-rtier-migrate-dir.h` | 合并迁移管理器：`rtier_migrate_direction()`/`rtier_migrate_emergency()`（方向单源） |
| `shared/dm-rtier-lru-throttle.h` | LRU 旋转节流 `rtier_lru_throttled()` |
| `shared/dm-rtier-tier-heat.h` | 热图算术/归一化/余量/arm-delay、top-K、请求队列操作 |
| `shared/dm-rtier-tier-ghost.h` | ghost 表纯函数、时间域、重试上限、墓碑/哨兵 |
| `shared/dm-rtier-tier-shadow.h` | 影子 zone 纯函数（生效态、压力回收、归一化四条件、表索引/块数公式） |
| `shared/dm-rtier-pathb.h` | 路径 B 读写者原语（read_acquire/release、op_is_writer） |

### 13.3 用户态（`tools/src/`，产物 `dmradm`）

| 文件 | 职责 |
| --- | --- |
| `dmradm.c` | 命令行入口（子命令分发、模块名 `dm-rtier`） |
| `dmr.h` | 用户态公共头（磁盘结构与内核端逐字节一致、`dmr_zone_wp_block`） |
| `dmr_internal.h` | check 侧导出给 repair/dump 的声明 |
| `dmr_dev.c` | 设备探测、zone 报告、块读写、`dmr_block_to_bdev`/`dmr_sector_to_bdev` |
| `dmr_lib.c` | 通用逻辑：CRC、标签、zone 复位、元数据定位（`dmr_locate_metadata`）、checkpoint 读写 |
| `dmr_format.c` | `--format` |
| `dmr_check.c` | `--check`（校验逻辑） |
| `dmr_repair.c` | `--repair` / `--relabel` |
| `dmr_recover.c` | `--recover-from-smr` / `--dump-ckpt` |
| `dmr_dump.c` | `--dump`（只读全量转储：超级块/checkpoint/映射/逐 zone/环境） |
| `dmr_dumpfmt.c` | `--dump` 的纯格式化函数（zone 角色分类、JSON 转义，可单测） |
| `dmr_status.c` | `--status`（在线 target 状态，解析 STATUSTYPE_INFO） |
| `dmr_devmapper.c` | `--start` / `--stop`（libdevmapper，target 名 `rtier`） |

---

## 十四、已知缺陷与文档化偏离

- **release-time mblk shrink 不做**（文档化偏离）：`rtier_release_mblock` 不在每次
  释放干净块时调用 `rtier_shrink_mblock_cache(zmd, 1)`。干净块留在缓存直到
  `rtier_alloc_mblock` 越过 max_nr_mblks 复用 LRU 头或 shrinker 在内存压力下回收。
  内存代价有界：缓存稳态 ≈ `max_nr_mblks`，每 target ≤ (max−min)×4KiB ≈ **+2MiB**。
- **恢复仅对校验和上层安全**：`--recover-from-smr` 重建的位图按「`[0, wp)` 全有效」
  安全过近似重建，ZFS 等靠 checksum 自愈；ext4/裸设备可能静默读到陈旧数据。
- **上游未修的空指针解引用本分支已修**：`rtier_load_sb()` 对 `sb[1].dev` 用
  `sb[1].dev ? : sb[0].dev` 回退（上游 `dmz_load_sb()` 至今未修，见
  `upstream-issue-dm-zoned-null-deref.md`）。
- **reserved 池会被影子侵蚀**（设计内权衡，评审裁决不修）：归一化 accept 可摘走
  reserved 列表上的 zone，影子持有期间不归还；只收缩兜底余量、不直接导致分配失败。
- 其它偏离与已知坑以代码实现为准。

---

## 附：快速定位索引

| 主题 | 本文 | 细节文档 |
| --- | --- | --- |
| 磁盘格式 | 四 | [`metadata-format.md`](metadata-format.md) |
| bio 热路径/fast path/无锁读 | 五 | [`pathb-protocol.md`](pathb-protocol.md) |
| 回收/门/冷优先 | 六 | |
| 提升 heat+ghost | 七 | |
| 影子 zone | 八 | |
| 物理 discard | 九 | |
| 观测/status/dump | 十一 | [`status-protocol.md`](status-protocol.md) |
| 术语 | 三 | [`usage.md`](usage.md) |
