# 磁盘格式与恢复语义

> 本文是「同一份磁盘格式的两份声明」的权威人话翻译：内核侧 `struct rtier_super` /
> `struct rtier_map`（`dm-rtier-internal.h`）与用户态侧 `struct dm_rtier_super` /
> `struct dm_rtier_map`（`tools/src/dmr.h`）必须逐字节一致且都
> `__attribute__((packed))`。所有事实以代码为准，两份声明已交叉核对。
> 本文只写稳定事实；用法见 `usage.md`，总体设计见 `design.md`，状态/转储
> 协议见 `status-protocol.md`。

---

## 一、总览与坐标系统

`dm-rtier` 固定为 **2 设备模型**：一个常规块设备（SSD，提供元数据 + 随机写
缓存）+ 一个 host-managed zoned 设备（SMR）。设备数组仍是「常规设备在前」
（`dev[0]` / `bdev[0]` = SSD，`dev[1]` / `bdev[1]` = SMR），但**全局地址空间
里 SMR 在前、SSD 在后**——这是理解本文所有偏移的关键。

```
全局 zone id / 全局块（SMR 在前、SSD 在后）
─────────────────────────────────────────────────────────────────────────────
 SMR（zoned，zone_offset = 0）                    SSD（regular，zone_offset = nr_zoned_zones）
 ┌──────────────────────────────────────┬──────────────────────────────────────┐
 │ zone 0   zone 1   ...   zone N-1      │ zone N   zone N+1   ...              │
 │ [tertiary SB] [seq data] ... [runt?]  │ [primary SB] [secondary SB] [cache...]│
 │  + ckpt slot A/B (ping-pong)          │   map/shadow/bitmap 紧随其后         │
 └──────────────────────────────────────┴──────────────────────────────────────┘
 块 0 ...  (nr_zoned_zones × zone_nr_blocks) - 1  块 nr_zoned_zones×zone_nr_blocks ...
        │ sb_block = nr_zoned_zones × zone_nr_blocks ↑（primary SB 的全局起始块）
        │
        └─ 只有 tertiary SB 在 SMR 块 0（device-local block 0）
```

两个坐标空间：

1. **本地块/扇区**：每个物理设备各自从 0 起算（`bdev_nr_zones`、
   `bdev_zone_sectors`、device-local block）。工具里用 `dmr_block_to_bdev()` /
   `dmr_sector_to_bdev()` 把全局地址换算回「设备 + 设备内偏移」。
2. **全局 zone id / 全局块**：跨两设备的单一地址空间。**zoned 设备在前
   （id 0 起）、常规设备在后**。内核 `rtier_fixup_devices()` 置
   `zoned_dev->zone_offset = 0`、`reg_dev->zone_offset = zoned_dev->nr_zones`；
   用户态 `dmradm.c` 置 `bdev[1].block_offset = 0`、`bdev[0].block_offset =
   nr_zoned_zones × zone_nr_blocks`。

必须牢记的几个结论：

- **边界是 SMR 的 zone 数**（`nr_zoned_zones = dev[1].nr_zones =
  bdev_nr_zones(SMR)`）。`nr_cache_zones` 只是「SSD 的仿真 zone 数」，**不是
  zone-id 边界**，不要拿它算 id。
- **primary 超级块不在全局块 0**：`sb_block = nr_zoned_zones ×
  zone_nr_blocks`（primary SB 落在 SSD 第一个 zone 的起始块）。**只有 tertiary
  超级块在 SMR 块 0**。写超级块走 `dmr_write_super(..., tertiary)` 的显式形参，
  不要从 `gen`/`offset` 推断（两者在 tertiary 与 primary/secondary 间无法区分）。
- 因为 SMR 在前，SMR 数据 zone 的全局 id 稳定在 `0..nr_zoned_zones-1`，扩容 SSD
  只在末尾追加、不移动 SMR 的 id，恢复逻辑因此无需 delta 平移。

**runt zone 的量化布局**：全局地址空间按 zone 量化，每个设备占
`nr_zones × zone_nr_sectors`。若 SMR 容量不是 zone 整数倍，其末 zone 是一个
短于 zone 大小的 **runt**：它仍占一个全局 zone id 和 bitmap 槽，但永不分配，
在 SMR 真实末尾与 SSD 的 `block_offset` 之间留下一个洞，无人寻址。全局扇区游标
必须改用 `dev->global_sectors`（量化值），裸容量之和只是显示值。

---

## 二、超级块

磁盘元数据的核心是 4KB 块 0 里的超级块。`struct rtier_super`（内核）与
`struct dm_rtier_super`（用户态）字段**顺序完全一致**、逐字节对齐；唯一差异是
标签/UUID 字段的命名（内核 `rtier_label`/`rtier_uuid`，用户态 `dmr_label`/
`dmr_uuid`，偏移与长度相同）。

### 字段表（两份声明已交叉核对，偏移为字段**末尾**的累计字节偏移，
与内核 `struct rtier_super` 的字段注释一致；字段起点 = 上一行的值）

| 偏移 | 内核字段 | 用户态字段 | 类型 | 说明 |
| --- | --- | --- | --- | --- |
| 4 | `magic` | `magic` | `__le32` | 魔数 `RTIER_MAGIC`/`DMR_MAGIC` |
| 8 | `version` | `version` | `__le32` | 元数据版本 `RTIER_META_VER`/`DMR_META_VER` = 1 |
| 16 | `gen` | `gen` | `__le64` | generation 号，选较新副本 |
| 24 | `sb_block` | `sb_block` | `__le64` | 本超级块所在**全局块号** |
| 28 | `nr_meta_blocks` | `nr_meta_blocks` | `__le32` | 一套元数据总块数（含本 SB） |
| 32 | `nr_reserved_seq` | `nr_reserved_seq` | `__le32` | 预留给回收的顺序区数量（默认 16） |
| 36 | `nr_chunks` | `nr_chunks` | `__le32` | 映射表条目数（chunk 数） |
| 40 | `nr_map_blocks` | `nr_map_blocks` | `__le32` | chunk 映射表块数 |
| 44 | `nr_bitmap_blocks` | `nr_bitmap_blocks` | `__le32` | 有效块位图总块数 |
| 48 | `crc` | `crc` | `__le32` | 校验和（覆盖整 4KB 块，见下） |
| 80 | `rtier_label[32]` | `dmr_label[32]` | `u8[32]`/`__u8[32]` | DM-Rtier 标签 |
| 96 | `rtier_uuid[16]` | `dmr_uuid[16]` | `u8[16]`/`__u8[16]` | DM-Rtier UUID（target 身份） |
| 112 | `dev_uuid[16]` | `dev_uuid[16]` | `u8[16]`/`__u8[16]` | 设备 UUID |
| 116 | `features` | `features` | `__le32` | 特性位 `RTIER_FEAT_CKPT` |
| 120 | `headroom_zones` | `headroom_zones` | `__le32` | 格式化时预留容量余量（zone 数） |
| 124 | `nr_shadow_blocks` | `nr_shadow_blocks` | `__le32` | 影子表块数 |
| 128 | `zone_nr_blocks` | `zone_nr_blocks` | `__le32` | 每 zone 的 4KB 块数（格式化时的 zone 大小）。**legacy 格式为 0**（该偏移当时是 reserved padding）。超级块位置本身是它的函数，所以它不能用于定位超级块；zoned 容量层只把它与硬件几何交叉校验（0 = legacy，硬件回填，首次 flush 自愈），非分区容量层则只有它这一个来源（0 = 硬拒）。两侧校验的分流规则见 CONSTRAINTS「十三、」|
| 512 | `reserved[384]` | `reserved[384]` | `u8[384]`/`__u8[384]` | 补齐到整 512B 扇区 |

总大小 512 字节，内核 `static_assert(sizeof == 512)` 钉住
`features` 起点 112、`headroom_zones` 起点 116、`nr_shadow_blocks` 起点 120、
`zone_nr_blocks` 起点 124（**字段起点偏移**；上表列的是末尾偏移，两者相差
各自字段的长度）；
用户态 `test_units.c` 用 `offsetof` 断言同一组起点偏移。

> **重要**：磁盘超级块**不携带**按设备派生的几何字段（`nr_zones` /
> `nr_meta_zones` / `nr_data_zones` / `zone_offset` / `zone_nr_sectors` /
> `nr_rnd_zones` / `nr_rnd` / `nr_seq` / `nr_cache_zones`）。唯一例外是
> `zone_nr_blocks`（每 zone 的 4KB 块数）：它是格式化时**选定**的 zone 大小
> 本身，不是从设备推导出来的量，而且超级块的位置就是它的函数——所以它不能
> 用于定位超级块，只能用于交叉校验（zoned 侧）或作为唯一来源（非分区侧）。
> 这些量全部是**内存态**（`struct rtier_metadata` / `struct rtier_dev` /
> `struct dmr_dev`），在 format/load 时从真实设备几何
> （`bdev_nr_zones`、`bdev_zone_sectors`、容量）现算；唯一在盘上携带几何的
> 是 recovery 用的 checkpoint 超级块（见第五节），供换盘恢复时用。

### 魔数

| 位置 | 宏 | 值 |
| --- | --- | --- |
| `dm-rtier-internal.h` | `RTIER_MAGIC` | `'R','T','I','R'` = `0x52544952` |
| `tools/src/dmr.h` | `DMR_MAGIC` | 同上 |

小端落盘字节序为 `RITR`。刻意区别于 dm-zoned 的 `'DZBD'`（`0x445a4244`），使两者
互相拒绝对方元数据（详见第六节）。两处定义必须同步，`t01`/`t09` 检查一致性。

### 校验和（CRC）

- 字段 `crc` 覆盖**整个 4KB 块**，seed = `gen`：先把 `sb->crc` 清零，再
  `crc32_le(gen, sb, 4096)`。内核 `rtier_write_sb()` / 工具 `dmr_write_super()`
  同法。
- 用户态 `dmr_crc32()` 与内核 `crc32_le()` 是同一 CRC-32（IEEE）多项式。

### packed 与双声明同步纪律

两份结构都 `__attribute__((packed))`；`struct rtier_map` / `struct dm_rtier_map`
同样 packed。改任何字段必须**两处同步**（含字段名映射 `rtier_*` ↔ `dmr_*`），
并保持偏移不变、跑 `tests/unit/test_units.c` 的布局断言 + `t05`（读写往返）+
`t01`/`t09`（魔数/公式一致性）。同步清单见第九节。

---

## 三、元数据区布局

所有元数据都存放在**常规区**（SSD 的仿真 cache zone，从第一个 cache zone 开始）。
一套元数据在 4KB 块上的布局（内核与工具一致）：

```
偏移（相对该套的 sb_block）     内容
─────────────────────────────────────────────
 0                             超级块（1 块，只用 512B，占满 4KB）
 1 .. nr_map_blocks            chunk 映射表（nr_map_blocks 块）
 其后 nr_shadow_blocks          影子表（nr_shadow_blocks 块）
 其后 nr_bitmap_blocks          有效块位图（nr_bitmap_blocks 块）
```

工具在 `dmr_locate_metadata()` 里显式导出这套偏移：

- `map_block    = sb_block + 1`
- `shadow_block = map_block + nr_map_blocks`
- `bitmap_block = shadow_block + nr_shadow_blocks`
- `nr_meta_blocks = 1 + nr_map_blocks + nr_shadow_blocks + nr_bitmap_blocks`
- `nr_meta_zones = DIV_ROUND_UP(nr_meta_blocks, zone_nr_blocks)`

**两套完整副本**（primary / secondary）：

- primary 套在 `sb_block`（SSD 第一个 cache zone 的起始块）。
- secondary 套在 `sb_block + nr_meta_zones × zone_nr_blocks`——**不在设备开头**：
  64 MiB zone 时 block 16384（`nr_meta_zones == 1` 时）。所以擦元数据只清设备开头
  不够，次级超级块会幸存并被当作用来恢复的副本（`t05` 有正确的擦除方式可参考）。
- generation 号决定哪套更新；一套损坏时 `rtier_recover_mblocks()` 从另一套逐块
  恢复（重建套 gen = 存活套 gen − 1）。

**双集 generation 语义（交错 regime，`shared/dm-rtier-meta-gen.h`）**：flush 先把
脏块全套写入 log 套、用 log SB 提交（log gen = primary gen + 1），再原地改写
primary 套（primary gen = 原值 + 2，成功后才推进内存 `sb_gen`）。因此**干净 flush
后双集 SB gen 恒差 1、奇偶固定、永不相等**（`primary == log + 1`），且任一崩溃点
下**高 gen 套恒为完整提交批**——log 块写中段撕裂时 log SB 未翻、仍是低 gen 套，
永不入选；log SB 翻后 log 是完整新批、入选正确。等 gen 只在 legacy 态出现（旧内核
flush、新格式化、离线 repair 拷贝），装载对该态**永久保留 tie 分支**：双集逐块一致
才装载，不一致（崩溃撕裂其中一套）**拒绝装载**（`dm-rtier-load.c` 的
`rtier_meta_sets_identical()`，绝不猜测）。

**tertiary 超级块**：在两设备布局下，SMR 的 zone 0（device-local block 0，必须
是常规区）再写一个 tertiary SB，用于识别「这个 SMR 属于哪个 target」。它只承载
身份 + 特性位（`rtier_uuid`/`label`/`dev_uuid`/`features`/`nr_map_blocks`/
`nr_shadow_blocks`），其几何字段在「恢复到不同大小 SSD」后即陈旧，内核
`rtier_check_sb()` 与工具 `dmr_check_sb()` 都对 tertiary 跳过位置与几何校验。

元数据块大小恒为 4KB（`RTIER_BLOCK_SIZE` / `DMR_BLOCK_SIZE` = 4096）。

---

## 四、chunk 映射表与有效位图

### chunk

逻辑设备按 zone 容量切分成 `nr_chunks` 个 **chunk**：一个 chunk =
`zone_nr_blocks` 个连续 4K 逻辑块，逻辑上对应一个 zone 的容量。映射表是
chunk id 索引的定长数组。

### 映射表条目

`struct rtier_map` / `struct dm_rtier_map`（两份声明一致，各 8 字节、packed）：

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `dzone_id` | `__le32` | 该 chunk 落盘的数据 zone 的**全局 zone id**；`RTIER_MAP_UNMAPPED` = 未映射 |
| `bzone_id` | `__le32` | 顺序区 chunk 的可选写缓冲 zone（恒为随机可写 zone）；`RTIER_MAP_UNMAPPED` = 无 |

- 每 4KB 块存 `RTIER_MAP_ENTRIES = 4096 / 8 = 512` 个条目。
- `nr_map_blocks = DIV_ROUND_UP(nr_chunks, 512)`（挂载时 `rtier_check_sb()` 与
  工具 `dmr_check_sb()` 都精确校验此公式）。
- 哨兵 `RTIER_MAP_UNMAPPED` / `DMR_MAP_UNMAPPED` = `UINT_MAX` = `0xFFFFFFFF`。

### 有效位图

逐 zone 记录「每块有效/无效」：每 zone 一个位图区，每 4K 块 1 bit，字节内小端
位序（`bit 0` = byte 0 的 LSB，与内核位图共享盘上格式）。

- `zone_nr_bitmap_blocks = max(1, zone_nr_blocks >> 15)`：64 MiB zone
  （16384 块）为 1 块。
- `nr_bitmap_blocks = nr_zones × zone_nr_bitmap_blocks`（**含**元数据 zone 与
  只读/离线/不可用 zone，逐一建位图以简化寻址）。
- 跳过条件：SMR 的 zone 0（tertiary SB 所在）**无数据位图**，`--check`/`--dump`
  对该 zone 跳过位图比较。

### 位图与 chunk 映射的关系

- 顺序区（seq）写是顺序追加，写指针（wp）之前全有效；对已映射顺序区 chunk 的
  **非对齐/覆盖写**不直接写进顺序区，而是把对应块在源 zone 位图里标**无效**，
  数据落到该 chunk 的 `bzone_id`（随机可写写缓冲）。因此位图是「顺序区里哪些块
  还是最新有效数据」的权威记录，映射表则负责「chunk → zone」的归属。
- `RTIER_MAP_UNMAPPED` 哨兵同时用于「chunk 未映射」与「无 bzone」。影子表条目
  哨兵 `RTIER_SHADOW_UNMAPPED` 也等于 `UINT_MAX`，保证 0xFF 初始化的影子表不会
  被误读成「zone 0 有影子」。

---

## 五、恢复检查点（checkpoint 镜像）

SMR 的 zone 0 在 tertiary SB 之后，再存一份 chunk 映射表镜像（**只镜像映射表与
影子表，不镜像位图**），用于 SSD 死亡后重建元数据。双槽 ping-pong 保证原子更新。

### 魔数与版本

| 位置 | 宏 | 值 |
| --- | --- | --- |
| `dm-rtier-internal.h` | `RTIER_CKPT_MAGIC` | `'R','T','C','K'` = `0x5254434b` |
| `tools/src/dmr.h` | `DMR_CKPT_MAGIC` | 同上 |

小端落盘字节序为 `KCTR`，刻意区别于 `RTIER_MAGIC`，使 checkpoint 永不被误认为
元数据超级块。`RTIER_CKPT_VER` / `DMR_CKPT_VER` 与特性位 `RTIER_FEAT_CKPT` /
`DMR_FEAT_CKPT` 同为两处定义；`struct rtier_ckpt_super` /
`struct dm_rtier_ckpt_super` 逐字节一致 + packed（大小 512B）。

checkpoint 超级块字段（两份声明一致，偏移为累计字节偏移）：

| 偏移 | 字段 | 类型 | 说明 |
| --- | --- | --- | --- |
| 4 | `magic` | `__le32` | `RTIER_CKPT_MAGIC` |
| 8 | `version` | `__le32` | `RTIER_CKPT_VER` = 1 |
| 16 | `gen` | `__le64` | 槽的 generation，选最新槽 |
| 20 | `crc` | `__le32` | 覆盖整 4KB 块，seed = gen |
| 24 | `nr_chunks` | `__le32` | chunk 数 |
| 28 | `nr_map_blocks` | `__le32` | 映射表镜像块数 |
| 32 | `nr_bitmap_blocks` | `__le32` | 仅信息性（恢复时按新几何重算，从不拷贝） |
| 36 | `nr_reserved_seq` | `__le32` | 预留顺序区数 |
| 40 | `nr_meta_blocks` | `__le32` | 仅信息性（同上重算） |
| 44 | `nr_cache_zones` | `__le32` | SSD 仿真 zone 数（**非** zone-id 边界） |
| 48 | `zone_nr_blocks` | `__le32` | 每 zone 4K 块数 |
| 52 | `nr_zoned_zones` | `__le32` | SMR zone 数 = 全局 zone-id 边界 |
| 68 | `rtier_uuid[16]` | `u8[16]` | target 身份（必须保留） |
| 100 | `label[32]` | `u8[32]` | 设备名（必须保留） |
| 104 | `nr_shadow_blocks` | `__le32` | 影子表镜像块数 |
| 504 | `reserved[400]` | `u8[400]` | 补齐，使 timestamp 8 字节对齐到偏移 504 |
| 512 | `timestamp` | `__le64` | 墙钟时间（秒，epoch） |

### 槽布局

```
SMR zone 0（device-local 4KB 块）：
  block 0                                     tertiary SB
  block 1                                     slot A checkpoint SB
  block 2 .. 1 + nr_map_blocks                slot A map 镜像
  其后 nr_shadow_blocks                        slot A 影子表镜像
  其后 nr_crc_blocks                           slot A per-block CRC 数组
  其后 slot B，同形状                          （ping-pong）
```

- `slot_blocks = 1 + nr_map_blocks + nr_shadow_blocks + nr_crc_blocks`
- `nr_crc_blocks = DIV_ROUND_UP((nr_map_blocks + nr_shadow_blocks) × 4, 4096)`
- 整体上界：`1 + 2 × slot_blocks <= zone_nr_blocks`（64 MiB zone 约放行 8182
  镜像块）。CRC 数组移出 4KB checkpoint 超块，旧的 896-map-block 上限随之
  解除，唯一上界是 tertiary zone 容量。

### 双槽 ping-pong 与自一致性校验

- 每次写**非活跃槽**，写序 = 已提交的映射镜像 → CRC 数组 → `flush` → checkpoint SB
  → `flush`。新槽未确认持久化之前，不覆盖旧有效槽；镜像或 SB 撕裂由 CRC 检出。
- 槽持久化后才推进 `ckpt_slot`/`ckpt_gen`/`ckpt_done_seq`/`ckpt_last_write`。
- **槽自一致性校验必须同时卡两个公式**（`recover_read_slot()` 与降级 slot-A 路径
  都验，漏 = 堆越界）：
  - `nr_map_blocks == DIV_ROUND_UP(nr_chunks, 512)`
  - `nr_shadow_blocks == DIV_ROUND_UP(nr_chunks, 1024)`
  且 `nr_map_blocks`/`nr_shadow_blocks` 须与槽地址推导所用值一致。
- 盘上读到的 `nr_map_blocks`/`nr_shadow_blocks` 在分配缓冲/推地址**之前**必须过
  `dmr_ckpt_map_blocks_valid()`（工具）/ zone 容量检查（内核）。

### CRC 数组

- per-block CRC：每镜像块一个 `u32`，seed = 0（`crc32_le(0, block, 4096)`），
  **数组写 LE**（工具 `dmr_write_ckpt_slot()` 用 `__cpu_to_le32`，内核同法）。
- 内核 CRC 数组**逐页分配**（`ckpt_crc_pages[]`），每页 1024 条 u32，一切访问
  必须逐页寻址 `pages[i >> 10][i & 1023]`——镜像块 >1024 时线性索引会静默写穿
  相邻页。用户态是单块 malloc，不受此限。

### 刷新信号与参数

- 映射表变更使 `ckpt_map_seq++`（在 `rtier_set_chunk_mapping()`），影子表磁盘写
  的唯一漏斗 `rtier_shadow_set_disk()` 里也 `ckpt_map_seq++`——绕过它写影子表
  mblk，镜像就会长期保留 live 侧已摘除的陈旧条目。
- `ckpt_disable`（默认 0=开）/ `ckpt_interval_ms`（默认 60000ms，0=不节流）两个
  0644 模块参数影响镜像；`dmsetup message <dev> 0 ckpt` 同步强制写。
- checkpoint 写入失败只降级（关闭镜像 + 告警），不影响主元数据提交。

### 影子表镜像语义

镜像含影子表。恢复时对每个 chunk 先跑「镜像世界的挂载归一化」：
影子 zone 被镜像 map 引用（`refs[]` 命中 = 陈旧/撕裂条目）或已 EMPTY（reset 已发生，
数据物理消失）→ 该 chunk 降级为 `dropped_ssd` + `shadow_rejected`，**不得中止整个
恢复**。归一化通过则直接把 chunk 重映射到影子 zone（影子身份随恢复解除，新影子表
全空）。

---

## 六、版本与兼容

### 魔数隔离

`RTIER_MAGIC`/`DMR_MAGIC`（`'RTIR'`）刻意区别于 dm-zoned 的 `'DZBD'`
（`0x445a4244`）：dm-rtier 与 dm-zoned 的元数据**互不兼容、互相拒绝**（挂载时
魔数不符 → 干净报错）。要切换需 `--format` 重格式化（**清数据**）。除魔数外磁盘
布局与上游完全相同，但魔数隔离是刻意设计，不得改回。

### 元数据版本演进

`RTIER_META_VER` / `DMR_META_VER` = 1（fork 从 1.0.0 重新起算、首个发布格式，
与 dm-zoned 的 2.0.0 无关），不做旧版本兼容。

版本不符 = 干净拒绝挂载（`rtier_check_sb()` / `dmr_check_sb()` 直接返回错误），
**不做旧版本兼容**。

checkpoint 格式版本 `RTIER_CKPT_VER` / `DMR_CKPT_VER` = 1；槽布局为
per-block CRC 数组移出 4KB checkpoint 超块、独立成块，解除 896-map-block 上限。

### 跨版本兼容原则

用户态对「未来新字段」保持 lenient：`--dump` 只读、不修复，解析不到新段只打警告
不失败；`--check`/`--repair` 对几何字段按实际代码校验。工具绝不擅自升版本或改写
它不理解的字段。

---

## 七、runt zone

工具接受 zoned 设备容量**非 zone 整数倍**：末 zone 短于 zone 大小即 runt。检测
只能靠长度（`dmr_zone_is_runt()`：`len != zone_nr_sectors`），不能靠 condition
（null_blk 报 EMPTY、真实 HM-SMR 报 OFFLINE，不可靠）。

- runt **占一个全局 zone id 和 bitmap 槽**，但**永不分配**；全局地址空间按
  `nr_zones × zone_nr_sectors` 量化，runt 在 SMR 真实末尾与 SSD `block_offset`
  之间留洞，无人寻址。
- **两侧计数不对称（不要「顺手统一」）**：
  - **SMR runt 不计 usable**：内核 `rtier_init_zone()`（`dm-rtier-zone.c`）判
    `len != zone_nr_sectors` 即标 `RTIER_OFFLINE` 并**提前 `return`**，
    `nr_useable_zones` 不递增；工具 `dmr_locate_metadata()` 对 SMR runt
    `continue`。
  - **SSD runt 仍计 usable**：内核 `rtier_emulate_zones()` 先
    `nr_cache_zones++`/`nr_useable_zones++`，**再**标 `RTIER_OFFLINE`；工具走
    `dmr_zone_is_cache()` 分支。只是**不可分配**。
  - 「被计入 usable 计数」≠「可分配」；凡是写「SSD runt 不计 usable」的说法都是
    错的（`dmr_recover_min_ssd_zones()` 末尾的 `+1` 正是为「SSD runt 被计数但不可
    分配」留的余量）。
- zloop 造不出 runt（容量向下取整）；null_blk 可以（`t19`/`t20` 用它测支持路径）。

---

## 八、恢复语义（SSD 替换）

`dmradm --recover-from-smr <新SSD> <SMR>` 从 SMR 的 checkpoint 镜像重建新 SSD 上的
primary/secondary 元数据。工作过程：

1. 读 tertiary SB（SMR device-local block 0），取特性位与 `nr_map_blocks`/
   `nr_shadow_blocks`；tertiary 无效时 `--allow-missing-tertiary` 走降级 slot-A
   路径（两侧都先过槽自一致性公式）。
2. 校验 SMR 几何（`zone_nr_blocks`、`nr_zones` 与 checkpoint 记录一致）。
3. 身份从 checkpoint 保留（`rtier_uuid`/`label`）；新 SSD 生成新 `dev_uuid`。
4. `recover_rebuild()`：镜像 map 就地转 host 序后直读。SMR 侧 chunk（`dzone_id <
   nr_zoned_zones`）原样保留；SSD 侧 chunk（`dzone_id >= nr_zoned_zones`）降级
   dropped，有有效影子条目则重映射到影子 zone。
5. 按 `[0, wp)` 全有效重建位图（安全过近似）；写两套元数据 + 按需重建 tertiary SB。

语义要点：

- **best effort**：**只对带校验和的上层（ZFS 等）安全**；ext4 / 裸设备可能静默读到
  陈旧/零数据。恢复后必须 `zpool scrub` + `fstrim` 修复。
- 已迁到 SMR 的数据可读回；**最新写仍在 SSD 缓存、尚未迁到 SMR 的 chunk 会读作
  零/stale**（`dropped_ssd`）。
- **`--check` 的孤儿/陈旧判据必须先于挂载**：内核 orphan sweep 在挂载时会自动
  reset 未引用孤儿，「先挂载再 `--check`」会丢掉「unmapped sequential zone not
  empty」信号。检查孤儿/陈旧残骸的流程必须是 recover 后、挂载前直接 check
  （`t14` 流程即此顺序），中途不得 `--start`。
- **恢复布局下界**：SSD 必须容纳完整 `nr_chunks` 地址空间 + 两套元数据；当 SMR
  吸收全部数据时下界 = **2 × meta zones**（元数据套恒在 SSD），**不得地板到 1**，
  也**不得扣除影子数**（被救 chunk 占 SMR 区与其他 chunk 同账）。
- `rescued[]` 按 **per-chunk** 判定（拿 sid 范围当「被救」会双计/错计）；`refs[]`
  预标镜像 map 的 dzone 与 bzone，陈旧 sid 不得抢他 chunk 的缓冲数据。
- 镜像影子表在 `dmr_recover()` 里**就地转 host 序后直读**，rebuild/dump 统计
  **不得再 `__le32_to_cpu`**（双重转换：LE 等价、BE 错乱）。

---

## 九、双声明同步清单

同一份磁盘格式的两份声明，改一处必须改另一处 + 跑 `tests/unit` + `t01`/`t05`/
`t09`（必要时 `t08` 魔数隔离）。

| 内核侧 | 用户态侧 | 同步内容 |
| --- | --- | --- |
| `struct rtier_super`（`dm-rtier-internal.h`） | `struct dm_rtier_super`（`tools/src/dmr.h`） | 字段顺序/类型/偏移逐字节一致，packed |
| `struct rtier_map` | `struct dm_rtier_map` | 同上（8 字节） |
| `struct rtier_ckpt_super` | `struct dm_rtier_ckpt_super` | 同上（512 字节） |
| `RTIER_MAGIC` | `DMR_MAGIC` | `'RTIR'` = `0x52544952` |
| `RTIER_CKPT_MAGIC` | `DMR_CKPT_MAGIC` | `'RTCK'` = `0x5254434b` |
| `RTIER_META_VER` | `DMR_META_VER` | = 1 |
| `RTIER_CKPT_VER` | `DMR_CKPT_VER` | = 1 |
| `RTIER_FEAT_CKPT` | `DMR_FEAT_CKPT` | `(1 << 0)` |
| `RTIER_MAP_UNMAPPED` | `DMR_MAP_UNMAPPED` | `UINT_MAX` |
| `RTIER_MAP_ENTRIES`（4096/8） | `DMR_MAP_ENTRIES` | = 512 |
| `RTIER_SHADOW_ENTRIES`（4096/4，`dm-rtier-tier-shadow.h`） | `DMR_SHADOW_ENTRIES` | = 1024 |
| `rtier_shadow_nr_blocks()` | `DIV_ROUND_UP(nr_chunks, DMR_SHADOW_ENTRIES)` | `ceil(nr_chunks/1024)` |
| `rtier_ckpt_nr_crc_blocks()` | `dmr_ckpt_nr_crc_blocks()` | `ceil((nm+ns)*4/4096)` |
| `RTIER_BLOCK_SIZE`（`dm-rtier.h`） | `DMR_BLOCK_SIZE` | = 4096，恒 4KB |

几何/位图常量两侧同源：

| 量 | 内核 | 用户态 |
| --- | --- | --- |
| zone 数（SMR） | `bdev_nr_zones()`（含 runt） | `DIV_ROUND_UP(capacity, zone_nr_sectors)`（含 runt） |
| SSD zone 数 | `DIV_ROUND_UP_SECTOR_T(capacity, zone_nr_sectors)` | `dmradm.c` 向上取整（末尾允 runt） |
| `zone_nr_bitmap_blocks` | `max(1, zone_nr_blocks >> 15)` | 同 |
| `sb_block` | `zone->id << zone_nr_blocks_shift` | `dmr_sect2blk(dmr_zone_sector(sb_zone))` |

纪律：改字段 → 两处同步 + 更新 `tests/unit/test_units.c` 布局断言 + 跑 `t01`
（魔数/公式文本比对）与 `t09`（源卫生/零警告）。写指针一律走
`dmr_zone_wp_block()`（无有效 wp 的 zone 内核上报 `wp = ULLONG_MAX`：满、只读、
离线、常规 `NOT_WP` 都如此，直接 `wp - start` 会溢出）。
