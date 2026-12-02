# 路径 B 协议正确性论证

> 实施前必读。本文件把路径 B 的读写者协议用「状态 → 操作 → 不变式 → 逐条证明」
> 的形式钉死。任何实现改动，若改变了某个线性化点或复验序，必须先在本文件找到对应的
> 证明，确认改动是否破坏了它。

## 1. 状态与记号

每个 chunk 有一对原子计数（`nr_chunks` 个，kvcalloc/kvfree）：

- `R[c]` = `chunk_readers[c]`：该 chunk 上**在飞的内联读**计数（≥ 0，单调变化）。
- `W[c]` = `chunk_writers[c]`：该 chunk 上**已入队/在处理的写**计数（≥ 0）。

cw（`dm_chunk_work`，只服务于写 / defer 的读 / 非 fast 操作）：

- `cw.refcount`：对象生命周期（P1 协议：`inc_not_zero` + `kfree_rcu`）。
- `cw.is_inline`：bool，**仅表示「有内联写在飞」**（读不建 cw、不置此位）。
- `cw.bio_list`：排队 bio 队列（FIFO）。
- `cw.lock`：spinlock，串行化 `bio_list` / `is_inline` / `refcount` 的递减。

关键区别：**「无 cw」不等价于「无 bio 在飞」**——读不建 cw，
所以 `R[c] > 0` 时可能没有 cw。

## 2. 操作定义与线性化点

### 2.1 read_acquire(c) —— 读获取

```
a: if (W[c] > 0) return false;        // 读 W
b: R[c]++;                            // 原子自增（线性化点：读在此「成为读者」）
c: if (W[c] > 0) { R[c]--; return false; }   // 复验 W，失败退回
   return true;
```

线性化点 = (b) 的原子自增，当且仅当 (a)(c) 都看到 `W==0`。

### 2.2 read_release(c) —— 读释放

```
R[c]--;                               // 原子自减
if (R[c] == 0) chunk_wake(c);         // 命中 0 = 最后一个读者（唯一唤醒点）
```

### 2.3 write 入口（提交者）

```
a: W[c]++;                            // 原子自增（线性化点：写自此「pending」，挡新读）
b: if (R[c] > 0) goto queue;          // 读 R
c: 无 cw 才建 cw（xa_cmpxchg，线性化点：谁建 cw 谁可能内联）
   if (建成功 && R[c] == 0) inline D2b;
   else queue;
```

### 2.4 queue（读或写排队，bio_list_add 之后）——**所有排队路径的统一操作**

读慢路径（read_acquire 失败）、写情形 B/C/D、非 fast op，**都走这一节**（不可各自
照抄现有慢路径的 `if (!is_inline)`，那会漏 readers 门）。

```
bio_list_add(bio);                    // 先入队（在 cw->lock 内）
// 双门 + 复验（关 lost-wakeup）：
if (!cw->is_inline && R[c] == 0)      // 复验 R：读可能在 add 前后排空
    queue_work(cw);
// 否则不 queue_work，由「最后读者的 chunk_wake」或「内联写的 finalize」唤醒
```

### 2.5 worker 处理写

```
pop(bio);
process(bio);                         // rtier_handle_bio
W[c]--;                               // 写完成，释放写者计数
```

### 2.6 chunk_wake(c) —— 最后读者唤醒

```
retry: cw = xa_load(shard(c));
if (!cw) return;
if (!refcount_inc_not_zero(&cw->refcount)) goto retry;   // 保活
lock;
if (!cw->is_inline && bio_list 非空) queue_work(cw);     // !is_inline 门（见 I4）
if (!put_chunk_work_locked(cw)) unlock;   // 锁内归还；命中 0 时函数内部已 unlock
```

## 3. 不变式与证明

### I1 读-读并发安全

**陈述**：同一 chunk 的多个内联读并发执行是安全的。

**证明**：读路径对 chunk 级状态只做 `R[c]` 原子增减；对 zone 级状态只做 `atomic_inc/
dec(refcount)`、只读位图（`block_valid`）、只读 dmap（`READ_ONCE`+复验）；映射查找
已无锁（§3.2）；atime/heat 是 benign race。无任何「读-读必须串行」
的写。∎

### I2 写-读互斥（核心）

**陈述**：一个写处理某 chunk 的全程，没有读（内联或排队）并发处理该 chunk。

**证明**：分写者的两条路。

- **写内联**：写内联的前提是 `W[c]++` 之后 `R[c] == 0`（操作 2.3(b)）。由于 `W[c] > 0`
  使后续任何 `read_acquire` 在 (a)/(c) 失败（§2.1），**W>0 期间 R 只能递减、不能递增**。
  故写内联起点 R==0，且内联全程 R==0（无读可加入）。∎

- **写排队**：写 bio 在 `bio_list` 里。worker 处理它只有三种被唤醒路径，且都保证
  唤醒时 R==0（见 I4）。唤醒后到处理之间，`W>0` 挡住新读，R 保持 0。故 worker 处理
  写时 R==0。∎

**关键前提**（写侧 inline 判定必须查 R、排队侧 queue_work 必须查 R）：若写内联不查 R
（回退「无 cw 即内联」），则「R>0 且无 cw」时写内联与在飞读并发——I2 破坏（变异
矩阵「写路径漏 readers 检查」恰红此）。若排队侧 queue_work 不查 R（只判 `!is_inline`），
则写者在 R>0 时提前唤醒 worker——I2 破坏（变异「漏双门/漏复验」恰红）。

### I3 写-写互斥

**陈述**：同一 chunk 至多一个写在处理。

**证明**：写-写互斥**仍由 cw 的 per-chunk 串行保证**（与现状相同，不受 `W` 计数影响）。
两个并发写都 `W[c]++`，但只有 `xa_cmpxchg` 建出 cw 的那个可能内联（操作 2.3(c) 的
线性化点），另一个看到 cw 已存在即排队；排队写由 worker 按 FIFO 串行处理。故任意时刻
至多一个写在处理。∎

### I4 无提前唤醒

**陈述**：worker 处理写时，R[c]==0。

**证明**：worker 处理写只有三种唤醒路径，逐一：

1. **排队者自唤醒**（§2.4 双门 `!is_inline && R==0` 通过）→ 唤醒时 R==0。
2. **最后读者 chunk_wake**（§2.2 命中 R==0 触发）→ `readers==0` 由触发条件保证，但
   **`is_inline` 不受 R 约束**：最后读者释放之后、chunk_wake 执行之前，新写可
   `xa_cmpxchg` 建出 `is_inline=true` 的 cw 并开始内联。故 chunk_wake 必须显式判
   `!is_inline`：命中 `is_inline==true` 时不唤醒（内联写的 finalize handover 兜底），
   命中 `is_inline==false` 时 `readers==0`（触发条件）保证无内联读，二者合起来 =
   无内联读写，唤醒安全。
3. **内联写的 finalize handover** → 内联写全程 W>0 挡新读、且内联起点 R==0（I2），
   finalize 时 R==0。

三种路径唤醒后，到 worker 实际处理之间，`W>0` 挡住新读 → R 保持 0。故处理时 R==0。∎

### I5 无丢失唤醒（含复验的必要性）

**陈述**：任何入队的 bio 最终必被 worker 处理。

**证明**：入队 bio 的唤醒来源 = 排队者自唤醒（双门）+ 最后读者 chunk_wake + 内联写
finalize。危险窗口是「排队者的 `bio_list_add` 与 `复验 R` 之间，读者排空、最后读者的
chunk_wake 先跑而 `xa_load` 找不到 cw（cw 尚未建出/发布）」。

时序枚举（以写者排队为例，读者数 3→0）：

| 最后读者 chunk_wake 相对排队者的位置 | 结果 |
| --- | --- |
| 在 `xa_cmpxchg` 之前 | xa_load 无 cw → 返回；排队者随后建 cw+add+复验 R==0 → **自唤醒** |
| 在 `xa_cmpxchg` 与 `bio_list_add` 之间 | xa_load 有 cw、bio_list 空 → 不唤醒；排队者 add 后复验 R==0 → **自唤醒** |
| 在 `bio_list_add` 之后 | bio_list 非空 → chunk_wake 的 queue_work → **唤醒** |

三者覆盖全部交错，故至少一次 queue_work 触发。**复验 R（在 bio_list_add 之后）是 I5
的必要条件**；删掉它 = 时序 1/2 丢唤醒 = 写 bio 永久滞留（变异「写者排队仍 queue_work
（漏复验）」或「read_release 漏 chunk_wake」恰红）。∎

### I6 内存安全（cw 的 UAF）

**陈述**：cw 绝不在被引用期间释放。

**证明**：与 P1 chunk work 同一协议。cw 只在 `refcount` 归零时 `xa_erase + kfree_rcu`
（`put_chunk_work_locked`，锁内 dec-to-0 → 放锁 → erase → RCU free）。任何触碰 cw 的
路径必须持 refcount 或处于 RCU 读段：

- `xa_load` 的返回指针受 RCU 保护（`kfree_rcu` 延迟到宽限期后）。
- `chunk_wake`：`xa_load` 后 `refcount_inc_not_zero`（失败 retry）→ 持引用后才 `spin_lock`。
- worker / defer / 内联写：各自持创建引用或队列引用。

**注意**：`chunk_wake` 的引用归还必须在锁内走 `put_chunk_work_locked`（dec-to-0 → 放锁
→ erase → free），**不得锁外 dec**——否则 dec-to-0 在锁外执行，违反 P1 不变式 2（UAF）。
∎

### I7 无 submit+wait 内联

**陈述**：内联路径（读/写）绝不在 `submit_bio` 后等待。

**证明**：mblk 缓存 RCU 化后，内联读的位图 pins 仍是纯命中（`inc_not_zero` 失败即
defer，绝不 `rtier_get_mblock_slow` 等待）；`rtier_get_mblock_slow` 的
`WARN_ON_ONCE(current->bio_list)` 金丝雀保留。路径 B 不引入任何新的 submit+wait。∎

### I8 写者进展（无活锁/饿死）

**陈述**：写者最终被处理，且等待有界。

**证明**：`W[c]++` 后 `read_acquire` 恒失败 → 无新读加入，`R[c]` 只减不增（有限个在飞读
单调递减）。最后一个读者命中 0 必 chunk_wake（或排队者复验自唤醒，I5）。故写者等待 =
「在飞读排空」这一有限时长，无活锁、无饿死。∎

## 4. 线性化点与复验序汇总

| 操作 | 线性化点 | 必须复验 |
| --- | --- | --- |
| read_acquire | `R[c]++`（(b)，当 (a)(c) 都见 W==0） | 复验 W（(c)） |
| write pending | `W[c]++`（(a)） | — |
| write 内联 vs 排队 | `xa_cmpxchg`（建 cw 成功者）+ `R[c]==0` | —（W>0 后 R 稳定） |
| queue 自唤醒 | `bio_list_add` 之后读 `R[c]` | **复验 R**（关 lost-wakeup） |
| last-reader 唤醒 | `R[c]--` 命中 0 | 显式判 `!is_inline`（**门，非复验**；is_inline 不受 R 约束，命中 true 时不唤醒，交内联写 finalize 兜底） |
| worker 处理写完成 | `W[c]--` | — |

## 5. 仍须注意的边界（实现时对照）

1. `R`/`W` 是 32 位有符号；单 chunk 并发远小于 2^31，但 inc 前应 `WARN_ON` 超上限（不钳制）。
2. `rtier_chunk_op_is_writer(op)` 必须覆盖 `WRITE/DISCARD/WRITE_ZEROES` 三态，且入口 inc
   与出口 dec 用同一判定（否则 discard 漏减 = 读永久停摆）。
3. 写 defer 时 `W` 不释放（worker 处理完才 dec）；worker 绝不重取。
4. 读 defer 的 last-reader 唤醒由「现场建 cw 后 §4.5 step3 的 queue_work」承担，不做单独
   chunk_wake（与 DONE 分支区分）；且读 defer 现场建 cw 时 `refcount_set(1)` 的创建引用
   **即首个 bio 的 per-bio 引用**，add 后不再 `get_chunk_work`（否则泄漏一个 cw）。
5. `rtier_handle_bio_fastpath` 的 `cw` 参数可 NULL：defer 出口判 NULL 走现场建 cw。
