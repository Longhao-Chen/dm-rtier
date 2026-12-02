# dm-rtier 基准测试套件

面向 bio 热路径（内联 fast path）的测量基础设施。这些脚本**不是** `run-tests.sh` 的一部分：在共享宿主上，性能数字只有在由同一脚本运行的前后对比中才有意义，绝不能作为绝对断言（正确性测试套件不得因宿主噪声而不稳定）。

## 真实设备模型（2026-08 校准）

生产布局是 **SSD 缓存（NVMe）+ SMR HDD**；基准测试用 null_blk（内存支持，不涉及宿主磁盘）来模拟两者。校准来源：

| 参数 | 值 | 来源 |
| --- | --- | --- |
| NVMe 读延迟 | 174μs | 在生产 SSD 上实测：4K randread d64 nj1 = 364k IOPS @ clat 174μs（`64/174μs = 367k` ✓） |
| NVMe 写延迟 | ~255μs | 实测：4K randwrite d64 nj1 = 248k IOPS @ clat 255μs |
| NVMe 吞吐上限 | 1.77M IOPS | 实测：4K randread 32j d64 = 1769k @ 1155μs（in-flight 2048/1.77M = 1157μs ✓） |
| SMR 随机访问 | 10ms | 生产 HDD 上的寻道 |
| SMR 顺序写 | 300MiB/s | ≈ 每次 4K IO 13μs |

模拟机制：null_blk 的 `irqmode=2`（TIMER）通过 hrtimer 对每次 IO 应用 `completion_nsec`。缓存设备以 `completion_nsec=174000` 运行；SMR 设备以 `10_000_000`（寻道模型）或 `13_000`（顺序模型）运行。

### 保真度限制（如实记录，不隐藏）

- **延迟是忠实的，并行度不是。** null_blk TIMER 模式的 hrtimer 完成路径在约 77k IOPS 处串行化（每次完成都有一个 hardirq hrtimer），因此延迟画像再现了每次 IO 的延迟（d1：模拟 195μs 对比真实 174μs），但**不是**真实 NVMe 的并行度（365k @ d64、1.77M @ 32j）。在模拟受完成路径约束的深度（d64+）下，rtier/bare 比值被低估；在受延迟约束的深度（d1）下则是忠实的。CPU 上限问题必须在 `--instant` 模式下提出（零延迟、约 1.1M 设备上限、高于 rtier CPU 路径）。
- **completion_nsec 按 jiffies 取整且只能在离线时写入**：应用它需要一次电源循环，而 null_blk 的电源循环会**擦除**设备数据（null_del_dev 会释放内存树）。因此基准测试绝不会在活动 target 下切换延迟——每个阶段在创建时就以固定的延迟构建自己的一对设备。（曾尝试在线切换它的调试会话产生了擦除症状：已迁移的 zone 读取为全零填充，这永远不会重新预热位图块，因此每次内联读都被延迟——这是模拟器的伪影，而不是 rtier 的 bug。）
- **真实 HDD 的寻道完成大致是串行的**：以 iodepth 1 运行 SMR 读阶段，以获得诚实的 ~100 IOPS 形态。
- **rtier 的调试打印不可见**：在没有 `CONFIG_DM_DEBUG`（生产内核）的情况下，`DMDEBUG` 编译为空；基准测试诊断必须使用 status 字符串，而不是 dmesg。

## 文件

| 文件 | 用途 |
| --- | --- |
| `run-bench.sh` | null_blk 模拟设备对 + fio 画像 + bio-path 计数器采样；`--hdd` 增加 SMR 阶段，`--instant` 是零延迟的 CPU 上限模式，`--quick` 跳过多任务形态，`--perf` 增加一次 perf record/report 过程 |
| `hotpath.bt` | bpftrace：rtier_map 耗时 + queue→worker 调度跳转直方图 |
| `locks.bt` | bpftrace：map_lock 持有时间 + 预检 pin 开销直方图 |
| `d1hop.bt` | bpftrace：d1 bio endio→下一次 map 的间隔（D1 消除的调度跳转） |
| `latency-scan.sh` | 在裸栈上进行 dm-delay completion_nsec 扫描（底层延迟放大曲线） |

## 阶段

1. **裸缓存校准**：仅模拟 NVMe，作为 rtier/bare 比值的参照。
2. **rtier 缓存常驻**：format + start，填充工作集（停留在缓存上，hwm 20 门控回收（reclaim）），randread/randwrite d1/d64/nj8。核心数字是相对裸设备的 d1 clat 增量——在真实设备延迟下内联快速路径是不可见的。
3. **SMR 常驻随机读**（`--hdd`）：设备对自创建起就以 10ms 的 SMR 构建；工作集被迁移到其上（迁移写由寻道模型定步，每个 64MiB zone 约 10s——等待循环基于空闲 zone 计数，而不是 settle 启发式，后者会在 zone 完成之间提前返回）；随后读取呈现诚实的 ~100 IOPS HDD 形态。
4. **迁移带宽**（`--hdd`）：用 13μs/4K 的 SMR（300MiB/s 顺序模型）构建新设备对；迁移 512M 的墙钟时间展示了回收（reclaim）流水线面对该设备所能交付的成果。

## 实测基线（2026-08，本宿主）

| 阶段 | 结果 | 备注 |
| --- | --- | --- |
| bare d1 | 4.8k IOPS @ 197μs | 模拟 ≈ 真实 174μs + 定时器开销 |
| bare d64 | 77.5k @ 820μs | 模拟完成上限（真实：364k） |
| rtier cache d1 read | 4.7k @ 193μs | **相对设备 +0μs**——内联快速路径在真实延迟下不可见 |
| rtier cache d64 read | 56.6k @ 1116μs | 裸设备的 73%；模拟受完成路径约束，参见保真度限制 |
| rtier cache d64 write | 56.5k @ 1118μs | 裸设备的 83-92% |
| SMR-resident read d1 | 99 IOPS @ 10.1ms | 恰好是真实 HDD 的随机形态 |
| migration bandwidth | 67MiB/s | 面对一个 300MiB/s 能力的设备：回收流水线受 kcopyd 并行度/定步约束，而非设备约束 |

D1 热路径的结构性验收信号仍然是 `bio-path` status 段：在一次以读为主的热运行中，defer/fast 比值必须收敛到零，且 `fast` 必须承载几乎所有读取。

## 重新测量流程

在改动前后运行相同的脚本并进行对比（仅相对数字）：

```sh
sudo ./run-bench.sh            # nvme profile
sudo ./run-bench.sh --hdd      # + SMR phases
sudo ./run-bench.sh --instant  # CPU-ceiling questions
sudo bpftrace hotpath.bt       # in parallel with a d1 randread
sudo bpftrace locks.bt         # in parallel with a d16 randread
sudo bpftrace d1hop.bt         # in parallel with a d1 randread
sudo ./latency-scan.sh         # backing latency curve
```

基准测试只会接触它自行创建的设备（null_blk 名称带有 dmrt 前缀，DM target 为 dmrtbench），并在退出时拆除一切；它钉住的模块参数（回收门）由公共的 EXIT trap 恢复。
