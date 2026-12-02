# SMR 流量 QoS 分层：块层 ioprio 调研

后台复制（reclaim / promote）与前台读在 HM-SMR 上争带宽，解决手段是
**块层 ioprio 分层**。本文记录落地前的调研结论：为什么绕开 kcopyd、ioprio 在
块层怎么流动、以及顺序写约束怎么随「软 seq 随机写」化而收窄。

## 一、动机：kcopyd 硬编码 `IOPRIO_DEFAULT`

复制引擎原本走 `dm_kcopyd_copy()`。但 kcopyd 的公开 API 不透出 ioprio
（`include/linux/dm-kcopyd.h` 的 `dm_kcopyd_copy()` 无 ioprio 形参），内部
`run_io_job()` 对读/写统一 `dm_io(..., IOPRIO_DEFAULT)`（= `IOPRIO_CLASS_NONE`）。
后果：后台复制与前台读在 mq-deadline 眼里**同权**（NONE→BE），无法让路。

## 二、ioprio 在块层怎么流动（证据分级）

| 断言 | 等级 | 出处 |
| --- | --- | --- |
| `req_get_ioprio()` 读 `req->bio->bi_ioprio` | **本地 header 证实** | `include/linux/blk-mq.h:240` |
| `dm_io()` 带 `unsigned short ioprio` 形参 | **本地 header 证实** | `include/linux/dm-io.h:82-84` |
| `dm_kcopyd_copy()` 无 ioprio 形参 | **本地 header 证实** | `include/linux/dm-kcopyd.h:67` |
| `bio_alloc_clone` → `__bio_clone` 复制 `bi_ioprio` | 上游源码佐证 | `block/bio.c:859` |
| `dm_io.c` 把 ioprio 写进 `bio->bi_ioprio` | 上游源码佐证 | `dm-io.c:309,339` |
| `dm-kcopyd.c` 硬编码 `dm_io(..., IOPRIO_DEFAULT)` | 上游源码佐证 | `dm-kcopyd.c:581,583` |
| mq-deadline 三级队列 RT/BE/IDLE、`prio_aging_expire=10s` | 上游源码佐证 | `block/mq-deadline.c` |

本机 `dm_mod` 是 builtin（无 `.ko`）、`vmlinuz` 是压缩内核，反汇编兜底不可行；但
「`dm_io()` 带 ioprio 形参」这一**方案地基**已由本地 header 证实。三条 `.c` 细节
靠上游 torvalds 树佐证（非本机 Proxmox 7.0.14 变体），其中两条经 `extract-vmlinux`
+ `objdump` 在本机二进制坐实：

1. `dm_io` 反汇编见 `movzwl %r8w,%r9d`（x86-64 第 5 形参 ioprio 低 16 位）→ 透传
   `dispatch_io`；
2. kcopyd 调 `dm_io` 的两处 `call` 前均有 `xor %r8d,%r8d`（ioprio=0）。

## 三、方案对比（裁决）

| 方案 | 内容 | 结论 |
| --- | --- | --- |
| A 用户侧 ionice | 只管得到用户流量，管不到 kcopyd 复制 | 否决 |
| **B 绕开 kcopyd 用 `dm_io()` 直连 + 显式 ioprio** | 本模块可控、不碰内核 | **选用** |
| C 改内核 kcopyd 透出 ioprio | 改动点清晰但 = fork 内核 | 否决 |

方案 B 的代价：丢 kcopyd 的 throttle / `DM_KCOPYD_WRITE_SEQ` / page pool / 512KB
子 job 拆分，须在模块内重建「简化 throttle」（令牌桶）+ 自建弹跳缓冲。

## 四、顺序写约束（「软 seq 随机写」化后收窄）

「软 seq 随机写」化后，SMR 常规区可随机写、归 seq 池（无软件 wp），因此：

| 目标 zone | 写顺序约束 | mq-deadline zone lock | ioprio 重排风险 |
| --- | --- | --- | --- |
| 硬 seq（`RTIER_SEQ`） | **有**（align_wp + 单飞 + 失败即停） | **有** | 有（2024 混优先级 bug） |
| 软 seq（`RTIER_SEQ_SOFT`） | **无**（随机写） | 无 | **无** |

软 seq 随机写，ioprio 重排无害；顺序写约束收窄到只剩硬 seq。硬 seq 靠模块单飞串行 +
`align_wp` 自保（`DM_KCOPYD_WRITE_SEQ` 是 kcopyd 内部 flag、非块层 hint），同一硬 seq
zone 不混 ioprio class（防 mq-deadline 2024「同 zone 不同优先级」bug）。

## 五、落地形态

- `shared/dm-rtier-qos.h`：`enum rtier_qos_class` + `rtier_qos_ioprio()` +
  `rtier_throttle_limited()`（kcopyd 速率判定的纯算术）。
- `struct rtier_copy_ctx`：`dm_io_client` + 512KiB 弹跳缓冲 + `qos_class` + 令牌桶
  字段；`rtier_copy_region()` 分块读→写两步显式传 ioprio。
- 四类映射：reclaim/promote=IDLE、紧急=RT、用户=应用自设（clone 保留）。
- 观测：status 尾 `qos` 段（§3.14）。
