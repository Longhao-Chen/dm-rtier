# dm-rtier 测试套件（test suite）

针对 `dm-rtier` 内核模块与 `dmradm` 用户态工具的测试。

## 目录结构

```
tests/
  run-tests.sh              suite runner
  tiers.conf                suite tier map: fast / slow / opt / par
  change-map.txt            changed source file -> suites to run (--changed)
  lib/common.sh             shared helpers: assertions, device management, cleanup
  lib/promotion.sh          shared fixtures for the t25-promotion-*.sh family:
                            parameter pins, the standard device pair, pollers
  lib/discard.sh            shared fixtures for the t22-discard-*.sh family
  unit/
    test_units.c            pure-logic unit tests (no root required)
    Makefile                standalone build, with an `asan` target
  integration/
    t01-module-basics.sh    module load/unload, target registration, magic in the .ko
    t02-format.sh           dmradm --format, labels, --relabel, argument handling
    t03-single-device-io.sh target lifecycle, data integrity, suspend/resume
    t04-multi-device.sh     cache device + zoned device layout
    t05-check-repair.sh     --check / --repair, including the full-zone regression
    t06-error-paths.sh      kernel constructor error paths and reference leaks
    t07-reclaim-discard.sh  reclaim, fstrim, the message interface
    t08-magic-isolation.sh  dm-rtier and dm-zoned reject each other's metadata
    t09-source-hygiene.sh   rename completeness, warning-free builds, packaging
    t10-sanitizers.sh       dmradm under AddressSanitizer/UBSan
    t11-recover-geometry.sh --reserve headroom, larger/smaller/too-small SSD, duplicate-dzone rejection
    t12-recover.sh          SMR mirror recovery; torn / both-damaged checkpoint slots
    t13-zfs-resilver.sh     ZFS mirror resilver after SSD loss and recovery
    t14-stale-ckpt.sh       stale-but-consistent checkpoint; ZFS repairs from the mirror
    t15-flush-perf.sh       flush-path performance baseline with the checkpoint mirror
    t16-second-recover.sh   second failure onto a differently sized SSD
    t17-rnd-zone-recovery.sh  recovery of chunks on SMR conventional zones
                             (now RTIER_SEQ_SOFT, in the sequential pool)
    t18-ckpt-geometry-splice.sh  whole-slot fallback + nr_zoned_zones mismatch rejection
    t19-zone-id-layout.sh   global zone-id layout: SMR first, bitmap skip, runt support
    t20-runt-zones.sh       runt never allocated, runt-map/checkpoint rejection, runt recovery
    t21-check-repair-guards.sh  check/repair guards: SB checks, sync layout, conflict detection
    t22-discard-core.sh     physical discard: staging, flush-bounded splice, the
                            "discard" scan message, live reload, idle suspend, flush gate
    t22-discard-scan.sh     discard: batching under the dual cap, scan termination,
                            alloc-vs-scan races, no-discard backend, SSD runt zone
    t22-discard-errors.sh   discard error paths: runtime capability loss, EIO
                            injection, SMR write-error repair, flush error splice-back,
                            dying device, error-path hygiene
    t23-debug-dump.sh       dmradm --dump / --status: cross-validation, lenient damage handling
    t24-tiering.sh          tiering: cache-free hwm gate, cold-first reclaim (incl. buffer zones)
    t25-promotion-ghost.sh   promotion: ghost immediate + gate, per-entry dedup,
                             -EINTR resume under the copy slice, cooldown
    t25-promotion-heat.sh    promotion: heat-map batch, write heat, in-band swap,
                             buffered (seq_data) chunk, heat survives migration,
                             backoff re-arm
    t25-promotion-resume.sh  promotion: suspend/dtr wiring, no-due resume round,
                             resident-target release (seq_data switch, redundant finish)
    t25-promotion-errors.sh  promotion: buffer-shape give-up, parameter clamping,
                             switch hierarchy, migrate_batch caps, promote-err
    t25-promotion-reclaim-ro.sh  promotion: reclaim-abort classification (bitmap
                             invalidation injection), read-only SMR rescue and
                             reads of a mapped read-only zone
    t26-shadow.sh           SMR shadow zones: observation baseline, zero-writeback eviction,
                            write invalidation, discard partial sync, crash round trips,
                            pressure reaping, switch drain, v2 checkpoint data recovery,
                            recovery normalization (reset shadows and colliding mirror
                            entries degrade, never abort)
    t27-hotpath.sh          bio hot path: deadlock regression (cold cache, both shadow
                            states), empty-seq-zone defer, activation unwind, fast/slow/
                            defer mixed correctness, serialized wp writes, cold bitmap
                            hand-over via eviction, 256 MiB range law + boundary probe,
                            shadow write invalidation (P2), discard shadow mirror (P4),
                            migration vs concurrent reads, suspend/resume storm
    t28-chunklock.sh        chunk work lifecycle under contention (single-chunk
                            writers + rapid create/remove) - the worker-finalize
                            unlock-pairing discriminator
    t29-rw.sh               path B (read without chunk work) write-read race + writer
                            starvation discriminator: written before the path-B wiring
                            (green on the cw-serialized baseline), mutation harness in
                            the header comment
    t30-emergency.sh        emergency mode (migrate_emergency_free_hwm): the deterministic
                            emergency-state reporting + module-parameter restore discipline
    t31-cooldown.sh         per-chunk migration cooldown: a just-demoted chunk is not
                            promoted back within the window (debug override stretches it)
    t32-params.sh           per-target parameters: ctr/message config channels,
                            rejections, reload fallback, per-target independence,
                            --status/--dump observability split
    t33-soft-seq.sh         SMR conventional zones in the sequential pool
                            (RTIER_SEQ_SOFT): classification, random write (no
                            buffer zone), promotion round-trip, discard invalidation
    t42-hdd-tier.sh         non-zoned (ordinary HDD) capacity tier: zone size recorded
                            at format and read back from local block 0, every zone in
                            the sequential pool, direct (unbuffered) writes, reclaim
                            round-trip and discard invalidation, promotion + shadow
                            with the HDD as the source, recover-from-smr from the HDD
                            checkpoint, single-device auto-pairing on a non-zoned pair,
                            geometry refusals (contradicting/absent/non-power-of-two
                            zone size) with the three-part discipline, status -w on the
                            HDD layout, the full --param quota with a non-default zone
                            size, repair, the set-1-only self-heal, and a super-block
                            surgery guard proving legacy metadata (zone_nr_blocks == 0)
                            still loads on a zoned layout
    t34-qos-ioprio.sh       QoS ioprio block-layer delivery: per-class ioprio on
                            the copy engine's bios (reclaim/promote/swap), throttling
    t35-autopair.sh         single-device auto-pairing: --start/--stop/--status
                            accept one device and locate the partner by UUID
    t36-heat-swap.sh        per-chunk heat observability (heat-hist /
                            heat-top / --heat) and the swap veto (swap_heat_margin)
    t37-io-accounting.sh    copy-engine SSD I/O accounting (migrate
                            ssd-read-sectors / ssd-write-sectors, byte units)
    t38-module-identity.sh  --status module identity self-check
                            (running vs installed srcversion; warns when a rebuild
                            was installed but the loaded image was not replaced)
    t39-op-aliases.sh       operation spelling - bare-word ops are the
                            documented default, "--" prefix is a compat alias;
                            both spellings behave identically
    t40-completion.sh       bash completion - drives the completion
                            function with simulated COMP_WORDS (operations,
                            per-op options, --param= keys, device slots)
    t41-meta-regime.sh      dual metadata set generation regime: the flush
                            path staggers the sets, the loader keeps the
                            permanent equal-generation tie branch (identical
                            sets load, a torn pair is refused with the reason)
    t43-runner-changed.sh   run-tests.sh --changed mapping: change-map globs
                            are not pathname-expanded when the runner starts
                            from the repo root, a changed suite selects
                            itself, and the previously unmapped headers
                            (kernel/dm-rtier.h, shared/dm-rtier-meta-gen.h)
                            reach the suites that guard them
    t44-durability.sh       capacity fsync, synchronous writes, failed-unmap
                             isolation, single-SB readback fault and second-page
                             bitmap preparation failure
    t45-tracepoint.sh       P0 tracepoint/session/decode/final_seq/migration
                             contract and provenance checks
```

两个套件族（family）由「一个过长文件」拆成多个套件 + 一个共享 lib（
`lib/promotion.sh` / `lib/discard.sh`，见上面的目录结构）；套件名保持 `tNN-`
前缀，所以 `./run-tests.sh t22` / `t25` 与 `--quick` 的前缀匹配仍然一次选中整族。

| 族 / 新位置 | 原文件里的小节 | 覆盖 |
| --- | --- | --- |
| `t25-promotion-ghost.sh` §1–§4 | t25-promotion.sh §1–§4 | ghost 即时提升 + 门、按 entry 生命周期去重、copy slice 下的 -EINTR 续传、cooldown |
| `t25-promotion-heat.sh` §1–§6 | §5、§7–§11（原 §6 已删） | backoff 自续队、heat 批量、写加热、in-band swap、buffered（seq_data）、heat 存活 |
| `t25-promotion-resume.sh` §1–§4 | §12–§15 | suspend/dtr、no-due 恢复轮、驻留 target 释放（seq_data 切换 / 冗余 finish） |
| `t25-promotion-errors.sh` §1–§5 | §16–§20 | buffer-shape give-up、参数钳制、开关层级、migrate_batch 上限、promote-err |
| `t25-promotion-reclaim-ro.sh` §1–§5 | §21–§25 | reclaim abort 分类（失效失败注入）、只读 SMR 救援、只读区读回 |
| `t22-discard-core.sh` §1–§4 | Section 1 + 三个未编号块 | 基本行为、live reload、idle suspend quiesce、flush-gated discard |
| `t22-discard-scan.sh` §1–§3 | Section 2–4 | 限批/扫描终止/alloc-vs-scan、no-discard 后端、SSD runt zone |
| `t22-discard-errors.sh` §1–§5 | Section 5–8 + hygiene 尾巴 | 运行时能力丢失、discard 失败注入、SMR 写错误恢复、flush 错误路径 + dying、引用计数归零 |

拆分只搬运，不改断言：拆后的实跑总量与拆分前的单文件逐项相等（`t25` 单文件
**167/167**、拆后五份合计 **175/175** = 167 + 4 份重复的收尾不变式；
`t22` 断言调用 113 项前后相同，两族合跑 **228/228**；此后阶段五十二
为 fail-closed 分支在 `t22-discard-errors.sh` §4 追加 5 条判别器，该套件 42 → 47）。

### 按改动只跑一段（拆分的主要目的）

每个子套件都是独立进程：自己建场、自己钉参（EXIT trap 恢复）、自己汇总，
可以单独跑，互不依赖。改代码后按「碰了什么」选套件，不必再等整族：

```sh
sudo ./integration/t25-promotion-ghost.sh   # 直接执行单个文件
./run-tests.sh t25-promotion-heat           # 走 runner（带超时/汇总/计时）
./run-tests.sh heat                         # 子串过滤，等价
./run-tests.sh t25                          # 整族（前缀匹配）
./run-tests.sh t22 t25                      # 两族一起
```

给了过滤器就只跑匹配的集成套件（单元测试需过滤器匹配 `unit` 才跑）。

| 改动落在 | 只跑 | 本机实测 |
| --- | --- | --- |
| ghost 提交/入口门/entry 去重 | `t25-promotion-ghost.sh` | 34s |
| copy slice / -EINTR 续传 / cooldown | `t25-promotion-ghost.sh` | 34s |
| heat 老化扫描 / 写加热 / swap / seq_data | `t25-promotion-heat.sh` | 133s |
| suspend-dtr / 续队 / 驻留 target 释放 | `t25-promotion-resume.sh` | 33s |
| 参数钳制 / 开关层级 / migrate_batch / promote-err | `t25-promotion-errors.sh` | 160s |
| reclaim abort 分类 / 只读救援与只读读回 | `t25-promotion-reclaim-ro.sh` | 39s |
| discard 常规路径（staging/splice/扫描 message/挂起） | `t22-discard-core.sh` | 84s |
| discard 限批 / 扫描终止 / null_blk / runt | `t22-discard-scan.sh` | 33s |
| discard 错误注入 / flush splice-back / dying | `t22-discard-errors.sh` | 204s |

上面时长是本机单次实测（2048 MiB zloop + 512 MiB / 2 GiB cache）；最快的
`t25-promotion-resume.sh` 十几秒，最慢的两份是错误注入型（要等 heartbeat/
串扰窗口），改共享内核路径时仍然按整族跑。

## 运行

```sh
cd tests

./run-tests.sh              # everything (fast + slow + opt)
./run-tests.sh --unit       # unit tests only, no root needed
./run-tests.sh --quick      # the fast tier + unit
./run-tests.sh --changed    # fast tier + the suites the git diff maps to
./run-tests.sh t05 t06      # only the matching suites (overrides the tiers)
./run-tests.sh --list       # suites with tier and last wall time
```

单个测试套件也可以直接运行：

```sh
sudo ./integration/t05-check-repair.sh
```

仅当没有任何失败时退出状态才为 0。被跳过的测试不会导致本次运行失败。

### 分层与按改动选套件

默认门槛按「改动面」而不是「全部」来选，层归属只在 `tests/tiers.conf` 里维护：

| 命令 | 跑什么 | 用途 |
| --- | --- | --- |
| `./run-tests.sh --quick` | `tiers.conf` 的 `fast` 层 + unit | 改完代码的第一道闸 |
| `./run-tests.sh --changed` | `fast` 层 + `change-map.txt` 映射出的套件 | 日常主力：按 `git diff` 只跑相关面 |
| `./run-tests.sh t22 t25` | 显式指定（**优先级最高**，不受分层影响） | 改到某族时 |
| `./run-tests.sh --tier slow` | 只跑某一层 | 调试 |
| `./run-tests.sh` | 全部（fast + slow + opt） | 发版前；改元数据、位图、写指针、错误路径时 |

- `opt` 是环境相关或测量型套件（`t13`/`t14` 需要 ZFS、`t15` 是性能基线、
  `t34` 需要 ftrace），**默认全量里仍会跑**，只是不进 `--quick`。
- `change-map.txt` 是「源码文件 → 该文件实现的不变量由谁守护」的一跳映射；
  没匹配到的改动会打印警告，提示补映射。映射不到任何套件时回落到 `fast` 层。
- 每次运行会把每套件的墙钟耗时追加到 `tests/.suite-times`（不入库），
  `./run-tests.sh --list` 会显示上次耗时。**`tiers.conf` 的成员要按这份数据
  重新推导**，不要凭感觉改。
- `--jobs N` 只并发运行 `tiers.conf` 里 `par` 层的套件，其余仍然串行；
  `par` 层当前只有 `t40`，所以 `--jobs` 对其它套件不改变行为（见下）。

#### 并行执行的前置条件（未满足前不要启用）

四个阻塞点，缺一个就会产生假红/假绿：

1. `common.sh` 的 `dmesg_mark()` 用 `dmesg -C` **清空全局日志环**，并发时会把
   别的套件的 `assert_no_kernel_oops` 弄瞎；
2. 大多数套件硬编码 `zloop_create 0`，并发必然撞设备；
3. 9 个 debug 钩子与部分 prologue 钉参是**全局**模块参数，并发时互相污染；
4. `$SCRATCH_DIR` 与 `.loops.$$/.zloops.$$` 跟踪文件按 PID 命名，并发需要每
   worker 独立目录。

在这些被解决之前，只有「不建设备、不碰模块参数、不读 dmesg」的套件（当前只有
`t40`）可以被标进 `par`。

## 依赖要求

| 依赖项 | 用于 |
| --- | --- |
| root | 除单元测试（unit test）外的全部测试 |
| `CONFIG_BLK_DEV_ZONED_LOOP` (`zloop`) | 全部集成测试（integration test）套件 |
| `dm-rtier` 已构建或已 DKMS 安装 | 目标（target）测试 |
| `dmradm` 已构建（`cd tools && ./autogen.sh && ./configure && make`） | 工具测试 |
| `mkfs.ext4`、`e2fsck`、`fstrim`、`blkzone`、`losetup`、`dmsetup` | I/O 与回收（reclaim）测试；`blkzone` 缺失时 `t05` 的「满顺序区回归」整段 SKIP（该段的前置无法验证，见下）|
| 带 ASan/UBSan 的 gcc | `t10` |
| `dmzadm` (`dm-zoned-tools`) | `t08` 中的一项可选交叉验证 |
| `python3` | checkpoint 槽位修改（`t08`/`t11`/`t18`/`t23`） |
| `jq` | `t23` 中 `--dump --json` 的 JSON 交叉验证（缺失时 SKIP） |
| `null_blk` (`CONFIG_BLK_DEV_NULL_BLK` + configfs) | `t19`/`t20`/`t23` 中的 runt zone 支持（zloop 无法创建 runt zone） |
| `zpool`、`zfs` | ZFS 镜像 / resilver（`t13`/`t14`） |

任何缺失项都会导致受影响的测试以 `SKIP` 状态报告并附上原因，而不会导致失败。
**例外**：前置条件**无法验证**时的硬断言。`t05` 的满顺序区回归只有设备真的
出现 full zone 才有意义，所以该段在 `blkzone` 缺失时整段 SKIP，而在
`blkzone` 可用但 full zone 数为 0 时**硬失败**（前置静默消失 = 回归空转）。

另有两条**文档卫生**断言（`t09`）：`CONSTRAINTS.md`/`AGENTS.md`/
`ARCHITECTURE.md` 的章节标题集合不得比 `git HEAD` 少（一次事故曾把
`CONSTRAINTS.md` 七章内容整段替换掉），代码围栏数必须为偶数。有意删章节时
需要同步更新这条断言。

## 安全性

测试套件从不写入真实块设备。它只会接触：

- 它自行创建和销毁的 zoned 回环设备（`/dev/zloopN`），
- 它自行创建的 `null_blk` 设备，其名称必须带有 `dmrt` 前缀（`nullblk_create()` 会拒绝其他任何设备），
- 由 `$SCRATCH_DIR`（默认 `/tmp/dm-rtier-tests`）下的文件支持的 loop 设备，
- 名称以 `dmrt` 或 `dmr-` 开头的 device-mapper 设备。

`dm_remove_safe()` 会拒绝删除任何与这些前缀不匹配的 device-mapper 设备，且每个套件都安装了 `EXIT` trap，用于卸载、删除和分离它所创建的一切，包括在失败的情况下。

注意，集成测试套件会多次重新格式化它们的临时 zoned 设备，因此不要把 `zloop` 指向任何你在意的东西。

## 这些测试在守护什么

在构建本项目期间发现并修复了三个 bug，每个 bug 都有专门的回归测试。这也是部分检查看起来不同寻常的原因。

**`--check` / `--repair` 中的堆缓冲区溢出**（上游 `dm-zoned-tools`；参见 `../docs/upstream-issue-check-segfault.md`）。对于没有有效写指针（wp）的 zone（包括满 zone），内核会上报 `wp == ULLONG_MAX`。以 `wp - start` 计算已写块数会发生溢出，并在 4096 字节的位图上产生约 4.29e9 的循环上界，导致 `--check` 以 SIGSEGV 崩溃。

- `unit/test_units.c` 针对每一种 zone 状态与写指针（wp）组合验证 `dmr_zone_wp_block()`，并断言结果始终落在该 zone 之内。
- `t05` 填满顺序区（sequential zone）使满 zone 真实存在，验证前置条件，然后运行 `--check` 和 `--repair`。
- `t10` 在 AddressSanitizer（ASan）下运行同样的命令，它会直接报告溢出，而不是依赖段错误（segfault）。

**`dmradm` 中的未初始化内存。** `dev->bdev` 是通过 `malloc()` 分配的，而 `block_offset` 只在多设备 target 时才被赋值，因此单设备运行会读取未初始化内存。普通构建恰好拿到清零的堆页面，这就是为什么在 ASan 污染该分配之前它一直不可见。

- `t10` 在 ASan 下对单设备和多设备布局都执行 format、check 和 repair。

**内核空指针解引用**（上游 `dm-zoned` 中至今仍存在；参见 `../docs/upstream-issue-dm-zoned-null-deref.md`）。`rtier_lookup_secondary_sb()` 在失败时会清空 `sb[1].dev`，随后调用者又解引用它以构造错误消息。由于这发生在 target 构造函数内部，它还泄漏了模块引用，导致模块永久无法卸载。

- `t06` 用空白设备、异种元数据（metadata）、随机垃圾数据和畸形表来驱动构造函数。每次之后它都断言三件事：干净报错、无内核故障（`assert_no_kernel_oops` 会在内核日志中 grep `BUG:`/`Oops`/`NULL pointer`/调用栈），以及模块引用计数回到零。它最后以卸载模块收尾——如果任何引用泄漏，卸载就会失败。

### 有一项测试被刻意跳过

`t08` **不会**用内核自带的 `zoned` target 去加载 dm-rtier 元数据。那条路径会触发上面未修复的上游空指针解引用，导致内核 oops 并泄漏模块引用，需要重启才能恢复。该套件会将其报告为 `SKIP` 并附上这一解释，改为针对已修复的 `dm-rtier` 模块验证等价行为。

## 验证这些测试确实能够失败

一个无法失败的回归测试毫无价值。写指针（wp）修复是通过在 tools 的一份临时副本中重新引入该 bug 来验证的：

```sh
cp -r tools /tmp/buggy && cd /tmp/buggy
# restore the unsafe computation
sed -i '515s/.*/\twp_block = dmr_sect2blk(zone->wp - zone->start);/' src/dmr_check.c
./autogen.sh && ./configure -q \
	CFLAGS="-O1 -g -fsanitize=address" LDFLAGS="-fsanitize=address" && make
./src/dmradm --check /dev/zloopN   # on a device with full zones
```

这会精确地产生 `t10` 所查找的内容：

```
ERROR: AddressSanitizer: heap-buffer-overflow ...
SUMMARY: AddressSanitizer: heap-buffer-overflow src/dmr.h in dmr_test_bit
```

为全局 zone id 布局添加的守护（guard）以同样的方式验证，因为它们所覆盖的三种失败都是静默的（不会报错，数据只是最终落到了错误的位置）。下面的每个变异（mutation）都应用到一个已构建的代码树上，且所指出的断言确实失败了：

| 变异（mutation） | 捕获方 |
| --- | --- |
| `dmr_check.c` 中 relabel 通过主路径写入 tertiary 超级块（super block）（`tertiary` 标志翻转为 `false`） | `t02` "relabel keeps a non-zero primary generation" / "... feature flags clear" / "check passes after relabel" |
| `dmr_check_bitmaps()` 中的位图跳过基于常规设备（SSD）而非顺序设备（SMR）来判定 | `t19` "check ignores the tertiary zone bitmap" / "check names the offending zone" |
| `dmr_check_print_format()` 再次就地递减 `dev->nr_cache_zones` | `t19` "check is clean in verbose mode" |
| 内核 `rtier_reclaim_copy()` 源侧 end_block 仍读 `rtier_is_any_seq`（seq_soft 源 wp=0 → copy 0 块丢数据） | `t33` "the promoted chunk survives byte for byte" |
| 内核 `target.c:569` discard 失效漏掉 `rtier_is_seq_soft`（discard no-op 数据复活） | `t33` "the discarded chunk reads back zeros" |

## 添加测试

集成测试套件是纯 bash 脚本。引入 helper 库、安装清理 trap，并使用断言以便统计结果：

```bash
#!/bin/bash
set -u
source "$(dirname "$(readlink -f "$0")")/../lib/common.sh"
trap common_cleanup EXIT

suite_banner "my feature"

is_root       || { skip "my tests" "requires root"; print_summary; exit 0; }
have_zloop    || { skip "my tests" "zloop unavailable"; print_summary; exit 0; }

ZDEV=$(zloop_create 0 1024 64 4)

assert_true  "something works"  some-command
assert_eq    "value is right"   "expected" "$(get_value)"
assert_false "bad input fails"  some-command --nonsense

print_summary "my feature"
```

tracepoint 套件（t45）要求可写的 debugfs（`mount -o remount,rw /sys/kernel/debug`）
与 perf 权限；只读 debugfs 会显式 SKIP，不会自行 remount 宿主。

可用的 helper：`zloop_create`、`loop_create`、`nullblk_create`、`dm_create_rtier`、`mkfs_mount`、`io_roundtrip`、`sb_magic_ascii`、`sb_label`、`sb_gen`/`sb_features`/`sb_sb_block`/`sb_field`、`module_refcnt`、`dmesg_mark` 与 `assert_no_kernel_oops`。断言绝不会中止套件，因此单个失败不会掩盖其余结果。
