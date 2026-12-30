# dm-rtier 使用手册

`dm-rtier` 是一个面向「SSD + host-managed SMR」的**分层存储** device-mapper
目标（内核模块 `dm_rtier`、DM target 名 `rtier`），配套用户态工具 `dmradm`。
它采用固定的**两设备模型**——一个常规块设备（SSD，存放元数据 + 充当随机写缓存，
热数据常驻以获得低延迟）加一个 host-managed zoned 顺序设备（SMR，大容量顺序归档
层，冷数据经 reclaim 迁入）——向上层提供一个**可随机写的普通块设备**视图，从而让
没有原生 zoned 支持的文件系统与应用也能直接使用 SMR 硬盘。

> **先读再动手**：本手册第十一节「安全须知」列出了会导致内核 oops、数据丢失或
> 必须重启的危险操作，请务必先通读。format / recover 都是**数据破坏型**操作。

本手册面向使用与运维；总体设计概念见 [`design.md`](design.md)。

---

## 一、快速上手

最小使用流程只有三步：格式化 → 启动 target → 在 target 上放文件系统并使用。设备
顺序固定为「常规设备（SSD）在前、顺序设备（SMR）在后」：

```sh
# 0. 先读「十一、安全须知」。下面两条命令会清空/改写设备，务必核对设备路径！
# 1. 格式化：写两套元数据（--force 覆盖已识别的既有签名）
sudo dmradm format /dev/nvme0n1 /dev/sda

# 2. 启动 rtier target（DM 设备名用磁盘标签命名，默认 dmr-<serial>）
sudo dmradm start  /dev/nvme0n1 /dev/sda

# 3. 在暴露出的 target 上放文件系统并使用
sudo mkfs.ext4 /dev/mapper/dmr-<serial>
sudo mount /dev/mapper/dmr-<serial> /mnt
# ... 正常读写使用 ...
sudo umount /mnt

# 4. 停止 target
sudo dmradm stop  /dev/nvme0n1 /dev/sda
```

要点：

- **操作名默认用裸词**（`format` / `start` / `stop` / `status` / `check` / `repair` /
  `relabel` / `dump` / `dump-ckpt` / `recover-from-smr` / `help` / `version`）；
  `--` 前缀拼写（`format`、`start`、`status` 等）作为**兼容别名**同样接受，
  两者完全等价。本文档的命令一律用默认裸词拼写。
- `format` 必须传**同一组设备、同一顺序**（常规在前）；`start` / `stop` /
  `status` 可只给**其中一个设备**（自动按超级块里的目标 UUID 找到另一个，多个
  候选时报错并列出）。
- `start` 会先自动 `modprobe dm-rtier`，再创建 `rtier` target；`stop` 移除
  target 但**不卸载模块**（卸载见第三节）。
- 也可以不用 `dmradm start`，直接用 `dmsetup` 建 target（见第六节）。

---

## 二、环境要求

### 内核

- 运行内核必须开启 `CONFIG_BLK_DEV_ZONED=y`（或 `=m`），且内核头文件目录
  `/lib/modules/$(uname -r)/build` 存在。
- 顺序设备（SMR）上为避免写请求重排导致写 I/O 错误，应使用 `deadline` /
  `mq-deadline` I/O 调度器（zoned 设备的必要要求）：

  ```sh
  echo deadline > /sys/block/<disk>/queue/scheduler
  ```

### 构建依赖

- 内核模块：`make`、C 编译器（gcc）、对应内核头文件、`dkms`（用 DKMS 安装时）。
- 用户态工具 `dmradm`：`pkg-config`、`m4`、`autoconf`、`automake`、`libtool`，
  以及 libuuid / libblkid / libudev / device-mapper / kmod 的开发头与库。

### 测试环境（可选项）

- `zloop`：内核 zoned 回环设备，需要 `CONFIG_BLK_DEV_ZONED_LOOP`，用于在无真实
  SMR 硬盘时跑集成测试：

  ```sh
  modprobe zloop
  mkdir -p /var/local/zloop/0
  echo "add id=0,capacity_mb=2048,zone_size_mb=64,conv_zones=4" > /dev/zloop-control
  # 用完
  echo "remove id=0" > /dev/zloop-control
  ```

- `null_blk`：需要 `CONFIG_BLK_DEV_NULL_BLK` + configfs。**只有 `null_blk` 能造出
  runt zone**（zloop 会把容量向下取整）。测试中 `nullblk_create` helper 强制设备
  名带 `dmrt` 前缀。

### Secure Boot + DKMS 签名

Secure Boot 开启内核 lockdown 时，DKMS 签名的模块会被拒绝（日志
`Key was rejected by service`），直到把 DKMS 的 MOK 公钥登记进固件：

```sh
sudo mokutil --import /var/lib/dkms/mok.pub   # 设置一次性密码
sudo reboot                                   # 开机时进入 MokManager 完成登记
```

或者直接在固件里关闭 Secure Boot。

---

## 三、构建与安装

### 一键安装 / 卸载（推荐）

根目录 `install.sh` 串起内核模块与 dmradm 的编译安装（或更新）；无参数装两者，
子命令可选。等价转发入口是根 `Makefile` 的 `make install` / `make uninstall`：

```sh
./install.sh                  # 安装 / 更新 内核模块 + dmradm（默认）
./install.sh kernel           # 只装内核模块（DKMS）
./install.sh tools            # 只装 dmradm（autotools，装到 /usr/sbin）
./install.sh uninstall        # 卸载两者
./install.sh uninstall-kernel / uninstall-tools   # 只卸载其一
./install.sh -h               # 用法
```

内核侧复用 `scripts/dkms-install.sh`；工具侧走 `tools/` autotools。卸载内核前有
refcnt 检查（有 target 在跑即拒绝）。

### 内核模块：手动构建

```sh
make                        # 针对当前运行内核编译
make KVERSION=7.0.14-12-pve # 指定目标内核
make clean
```

产物为 `kernel/dm-rtier.ko`，可 `sudo insmod kernel/dm-rtier.ko` 直接加载。

### 内核模块：DKMS 完整流程

```sh
scripts/dkms-install.sh      # 或 ./install.sh kernel
```

脚本组装最小源目录（仅 `kernel/ + shared/ + dkms.conf`，干净版）并走
`dkms add/build/install` + `modprobe`（内部已先 `modprobe -r` + `dkms remove --all`
清旧构建产物）。`dkms.conf` 声明 `AUTOINSTALL="yes"`，内核升级时 DKMS 会自动重建模块。

#### DKMS 重编陷阱（重要）

`dkms install` 在已存在旧构建产物时会**跳过重编**、把旧模块直接装进去（本机实测
装上过前一天构建的模块）。**改过内核代码后**，必须全清再重装。`scripts/dkms-install.sh`
内部已先 `dkms remove --all`（全清含旧构建产物）再 `add/build/install`，直接重跑即可：

```sh
scripts/dkms-install.sh
```

装完用 `strings` 验证新符号确实已进模块，再跑测试：

```sh
modinfo -n dm-rtier
strings "$(modinfo -n dm-rtier)" | grep <新增符号名>
```

#### 卸载

```sh
./install.sh uninstall-kernel   # 或 make uninstall-kernel
# 等价于手动：
sudo modprobe -r dm-rtier
sudo dkms remove -m dm-rtier -v 1.0.0 --all
sudo rm -rf /usr/src/dm-rtier-1.0.0
```

> 只有没有任何 DM target 引用模块、且模块引用计数归零时 `modprobe -r` 才能成功；
> 若提示 busy，先 `stop` 掉所有 rtier target 再试。`install.sh` 会先查 refcnt，
> 非零直接拒绝、不会半卸载。

### 用户态工具 dmradm

```sh
./install.sh tools              # 一键：autogen/configure/make/make install
# 或手动：
cd tools
./autogen.sh
./configure
make            # 产物 tools/src/dmradm
sudo make install   # 默认装到 /usr/sbin
```

卸载：`./install.sh uninstall-tools`（已 configure 的树走 `make uninstall`，否则按
默认路径删）。构建依赖缺一不可（见第二节）。`./configure --help` 可改安装路径。

`make install`（与 `install.sh tools`）还会安装 **bash 补全**：`configure` 自动
检测 bash-completion 的 completionsdir（`pkg-config bash-completion`；没有则退回
`/etc/bash_completion.d`），把 `tools/completion/dmradm` 装成该目录下的
`dmradm`。补全覆盖：操作（裸词为默认、`--` 前缀兼容别名）、各操作的选项
（`format` 的 `--force/--label=/--seq=/--reserve=`、`start` 的 `--param=` 并给出
19 个 per-target 参数键、`status` 的 `-w/--json/--heat/--verbose` 等）与设备路径参数
（`/dev/…` 块设备与 `/dev/mapper/…`）。重新登录 shell 后生效；不想随包安装可用
`./configure --without-bash-completion-dir` 关闭，手动 `source
tools/completion/dmradm` 亦可。

---

## 四、dmradm 命令参考

命令统一形态：`dmradm <operation> <设备...> [options]`。**设备路径必须紧跟操作、
出现在任何选项之前**（`recover-from-smr /dev/<ssd> /dev/<smr> --dry-run`，而非
把 `--dry-run` 插在设备前面）。除 `dump-ckpt`（单设备，取顺序设备）外，其余操作
都要求**恰好两个设备**：常规设备（SSD）在前、host-managed zoned 设备（SMR）在后。

退出码统一：**0 = 成功，非 0 = 失败**（参数错误、设备类型不符、元数据损坏、操作
失败均返回非 0）。其中 `check` / `repair` 检测到元数据错误时返回 `-1`
（shell 中即退出码 255）。

### 操作清单

操作名用**裸词**（`--` 前缀为兼容别名，如 `format` ≡ `--format`）。语法列只写默认
裸词拼写。

| 操作 | 用途 | 语法 |
| --- | --- | --- |
| `help` / `-h` | 打印简短帮助 | `dmradm help` |
| `version` / `-v` | 打印版本号 | `dmradm version` |
| `format` | 写入两套元数据，**清空设备上原有数据** | `dmradm format <ssd> <smr> [opts]` |
| `check` | 校验元数据一致性，**不修复** | `dmradm check <ssd> <smr>` |
| `repair` | 在 `check` 基础上修复并同步两套副本 | `dmradm repair <ssd> <smr>` |
| `relabel` | 修改已格式化设备的标签（DM 设备名） | `dmradm relabel <ssd> <smr> --label=<str>` |
| `start` | 加载模块并创建 `rtier` target | `dmradm start <ssd> <smr>` 或 `dmradm start <任一设备>` |
| `stop` | 移除 `rtier` target | `dmradm stop <ssd> <smr>` 或 `dmradm stop <任一设备>` |
| `dump` | 只读、lenient 的全量元数据转储（不修复） | `dmradm dump <ssd> <smr> [opts]` |
| `status` | 打印运行中 target 的在线状态 | `dmradm status <ssd> <smr>` 或 `dmradm status <任一设备> [-w] [--json] [-H] [--verbose]` |
| `dump-ckpt` | 只读打印 SMR 上的恢复检查点摘要（**单设备**） | `dmradm dump-ckpt <smr>` |
| `recover-from-smr` | 从 SMR 检查点重建替换 SSD 的元数据 | `dmradm recover-from-smr <新ssd> <smr> [opts]` |

### 通用选项

| 选项 | 说明 | 适用 |
| --- | --- | --- |
| `--verbose` | 详细输出（`status` 下追加 `PARAMETERS` 分组） | 所有操作 |
| `--vverbose` | 非常详细输出 | 所有操作 |

### 各操作的关键选项

| 操作 | 选项 | 说明 |
| --- | --- | --- |
| `format` | `--seq=<num>` | 预留给回收的顺序区数量，最小 1，默认 16（每设备） |
| `format` | `--label=<str>` | 设置 DM 设备标签，最长 31 字符 |
| `format` | `--reserve=<pct>` | 从常规设备暴露容量中扣留的百分比（0–50，负值拒绝，默认 3），用于换更小的 SSD 时仍能恢复 |
| `format` | `--force` | 覆盖 `blkid` 已识别的既有文件系统签名 |
| `format` | `--zone-size=<MiB>` | **容量层为普通 HDD（非分区块设备）时**的 zone 大小，必须是 2 的幂，缺省 64 MiB。HDD 没有硬件 zone 几何，该值在格式化时写入元数据，之后的 `check`/`start`/`dump`/`status` 全部自动读回，无需再次给出 |
| `relabel` | `--label=<str>` | 新标签 |
| `dump` | `--dump-map` | 打印完整 chunk 映射表 + zone→chunk 反向表 |
| `dump` | `--dump-zones` | 打印完整 zone 表（默认只打非 free + 汇总） |
| `dump` | `--dump-bitmap=<id>` | 逐块打印某个 zone 的有效块位图 |
| `dump` | `--json` | 以 JSON 输出（字段名与人类输出同源） |
| `status` | `-w` | 追加底层设备实时写指针视图（best-effort，与并发写有竞态） |
| `status` | `--legacy` | 使用旧版纯文本布局，供依赖原文本的脚本过渡 |
| `status` | `--json` | 以 JSON 输出（字段和单位不随文本排版调整；`-w` 在 JSON 下忽略） |
| `status` | `-H` / `--heat` | 通过 debugfs 追加逐 chunk 热度表；不替代默认报告中的热度摘要 |
| `status` | `--verbose` | 追加 `PARAMETERS` 分组（25 个显示项：19 个 per-target + 6 个全局 debug 钩子）；默认不打印 |
| `recover-from-smr` | `--dry-run` | 只报告将要做什么，不写盘（**永远先跑它**） |
| `recover-from-smr` | `--force` | 确认覆盖替换设备 |
| `recover-from-smr` | `--allow-missing-tertiary` | tertiary 超级块损坏时仍继续（此时无法交叉核对 target 身份） |
| `recover-from-smr` | `--backup-tertiary=<file>` | 重建前把原始 tertiary 超级块备份到 `<file>` |

### 操作示例

```sh
# 格式化（给 label、预留 8 个回收顺序区、扣留 5% SSD 容量、强制覆盖签名）
sudo dmradm format /dev/nvme0n1 /dev/sda --label=mytier --seq=8 --reserve=5 --force

# 校验（只查不修；有错时退出码非 0）
sudo dmradm check /dev/nvme0n1 /dev/sda

# 修复
sudo dmradm repair /dev/nvme0n1 /dev/sda

# 改标签
sudo dmradm relabel /dev/nvme0n1 /dev/sda --label=newname

# 启动 / 停止
sudo dmradm start /dev/nvme0n1 /dev/sda
sudo dmradm stop  /dev/nvme0n1 /dev/sda

# 只读转储（JSON 给脚本用）
sudo dmradm dump /dev/nvme0n1 /dev/sda
sudo dmradm dump /dev/nvme0n1 /dev/sda --json

# 在线状态（-w 追加写指针视图；-H 追加热度快照；--verbose 追加参数表；
# --json 给脚本用）
sudo dmradm status /dev/nvme0n1 /dev/sda
sudo dmradm status /dev/nvme0n1 /dev/sda -w
sudo dmradm status /dev/nvme0n1 /dev/sda -H
sudo dmradm status /dev/nvme0n1 /dev/sda --verbose
sudo dmradm status /dev/nvme0n1 /dev/sda --json
```

---

## 五、dump 与 status 输出解读

### `dump`：只读、lenient、不修复的离线转储

`dump <ssd> <smr>` 把磁盘上的全部元数据**只读**地打印出来，关键性质：

- **lenient（宽松）**：损坏的元数据标注 `INVALID` 后**仍继续输出**，退出码 0；
  只有「这对设备上完全没有 rtier 元数据」才失败。
- **从不写盘、从不修复**：两份元数据（primary/secondary）不一致只**报告**，不修复。
- 对在线 target 的底层设备 dump 会**跳过 busy 检查**（只读），并打印 **torn-read
  撕裂读警告**（dump 与在线写入并发，读到的可能是一致性不完整的快照）。

`dump` 的输出分七节（§1 几何 / §2 超级块（含 tertiary）/ §3 恢复检查点槽 /
§4 chunk 映射表 / §5 逐 zone 表 / §6 派生统计 / §7 设备与模块环境，§7 含一条
`tier params` 行列出分层提升相关模块参数）。`--json` 输出同一份数据、字段名与人类
输出同源；`--dump-bitmap=<id>` 的逐块位图细节在 JSON 中也不会被静默丢弃。

### `status`：解析内核 status 字符串

`status <ssd> <smr>` 读 DM 的 `STATUSTYPE_INFO`，默认生成**分组文本报告**，不是
摘要：可用的计数与诊断都保留，零值也不折叠。开头是 target、设备号、运行状态与版本
等概况，随后按 `CAPACITY`、`TIERING`、`PERSISTENCE`、
`I/O COUNTERS (cumulative)`、`DIAGNOSTICS` 分组。25 个显示项（19 个 per-target +
6 个全局 debug 钩子）的 `PARAMETERS` 分组默认不打印，加 `--verbose` 追加。累计
计数不是实时速率；空闲 zone 数与分层决策使用的 `free` 百分比口径不同。

旧模块没有扩展段时只**打警告、不失败**；新段按「尾部 append-only」原则做**可选解析**。
依赖旧版纯文本格式时使用 `status --legacy`；新脚本推荐 `status --json`，其字段与单位
不变，可选段缺失时仍省略键。`-w` 追加 best-effort 写指针视图（JSON 下忽略）。
`shadow_obs.loss_rate` 是 `(writes+discards)/(reads+writes+discards)` 的工具派生值，
JSON 分母为 0 时仍取 0。

`status` 每次还会做**模块身份自证**（只打 stderr、不影响退出码、`--json` 的
stdout 不受污染）：比较运行中模块镜像的 srcversion
（`/sys/module/dm_rtier/srcversion`）与当前 `modprobe` 会加载的已安装模块的
srcversion（`modinfo -F srcversion dm_rtier`），不一致时打警告并提示
`modprobe -r dm_rtier && modprobe dm_rtier`。原因是 DKMS 安装只替换磁盘上的
`.ko`，**不会替换已加载的模块镜像**——重编内核代码后若忘了重载，内核会静默继续
跑旧代码（status 字符串却显示新计数），`swap_heat_margin` 缺失、swap 候选过滤
不生效等"旧行为"就是这么来的。任一侧不可读（sysfs 属性缺失、modinfo 不存在、
模块未安装）时静默跳过，不打扰正常使用。

### 示意输出

下面两段是**结构示意**（用注释标注各段含义，非逐字节精确；`…` 代表省略的数值）：

```text
$ dmradm dump /dev/nvme0n1 /dev/sda
§1 Geometry          # 两设备 zone 数 / 每 zone 块数 / 全局地址空间 / runt 洞
§2 Super blocks      # primary + secondary + tertiary 超级块（magic/gen/label/uuid）
§3 Checkpoint        # SMR zone 0 的恢复检查点两个 ping-pong 槽（RTCK、gen、CRC）
§4 Mapping table     # chunk → 数据 zone 映射（--dump-map 才逐条展开）
§5 Zones             # 逐 zone 一行（--dump-zones 才展开全部，默认只打非 free + 汇总）
§6 Statistics        # 按角色（cache/seq/bzone/meta 等）的 zone 数 / 容量 / 有效字节
§7 Environment       # 模块参数（含 tier params 一行）
```

```text
$ dmradm status /dev/nvme0n1 /dev/sda
dmr-data  …

CAPACITY
  SSD cache       nvme0n1 …                     # 空闲/总量、几何
  SMR capacity    sda …
TIERING
  …                                             # 回收、提升、交换、影子
PERSISTENCE
  Checkpoint      …                             # 代号、年龄、SSD discard、元数据缓存
I/O COUNTERS (cumulative)
  …                                             # 命中率、target I/O 和迁移 SSD I/O
DIAGNOSTICS
  …                                             # 热路径、chunk work、热度摘要、QoS

$ dmradm status /dev/nvme0n1 /dev/sda --verbose   # 末尾追加：
PARAMETERS (effective for this target)
  …                                             # target 生效参数、模块全局调试开关
```

> `--verbose` 只追加 `PARAMETERS` 分组（默认报告不含它）；`--json` 的
> `module_params` 字段始终输出，不受该选项影响。

> 人类输出的字节值按 1024 进制自动换算；
> `--json` 一律保持字节整数（`weight_bytes`/`read_bytes`/`cache_weight` 等）。
> 逐 token 的字段语义与解析规则见 [`status-protocol.md`](status-protocol.md)（本文件只做导读，不
> 复述每个字段）。

默认报告保留内核状态中的热度摘要（`heat-hist` 直方图、`heat-top` 和 `vetoed` 等可用
字段；`heat-hist` 是 64 个幂律桶（m=0.3），人类输出按 8 行 × 8 列显示，行标为热度范围）。`-H` / `--heat` 另从 `/sys/kernel/debug/dm-rtier/<dm名>/heat` 读取并追加
完整的逐 chunk 热度表，也可与 `--json` 一起使用。debugfs 未挂载或 `heat` 不可读时，
只发警告并保留正常状态报告，不视为失败。

---

## 六、dmsetup 直接操作

不经过 `dmradm start`，也可以直接用 `dmsetup` 驱动 `rtier` target。

- **目标名**：`rtier`。
- **table 语法**：`0 <sectors> rtier /dev/<regular> /dev/<smr>
  [<key>=<value> ...]`——第一个参数是常规设备（SSD），第二个是 host-managed zoned
  设备（SMR），其后可跟**可选 per-target 参数覆盖**（`key=value`，见第七节参数名）。
  注意：target 长度由构造函数按 chunk 数自行计算并**覆写**表中给定的长度值，可用
  容量小于裸容量之和（元数据开销），所以 `<sectors>` 只作占位，以 `dmsetup status`
  报告的实际长度为准。

```sh
sectors=$(blockdev --getsz /dev/nvme0n1)
echo "0 $sectors rtier /dev/nvme0n1 /dev/sda reclaim_cache_free_hwm=0" \
	| dmsetup create rtier-0

dmsetup status rtier-0                            # 状态字符串（param 段在末尾）
dmsetup message rtier-0 0 reclaim                 # 触发一次回收（reclaim）
dmsetup message rtier-0 0 discard                 # 全盘首次 TRIM 扫描（opt-in）
dmsetup message rtier-0 0 ckpt                    # 同步强制写一次恢复检查点
dmsetup message rtier-0 0 param tier_enable 0     # 运行期改 per-target 参数

dmsetup remove rtier-0                            # 停 target
```

- **`reclaim`**：触发后台回收（把缓存数据搬迁到顺序区，含软件顺序区）。
- **`discard`**：对空闲 SSD 空间做一次全盘 TRIM 扫描（opt-in）。
- **`ckpt`**：同步强制把 chunk 映射镜像写进 SMR 检查点槽。
- **`param <name> <value>`**：运行期改**当前 target** 的参数（19 个行为/调优参数；
  9 个 debug 钩子不提供 message，仍走 sysfs）。改动**易失**：`dmsetup reload`（重新
  跑 ctr）或重启后回到 table 里的覆盖值（或模块参数默认值）。

**标签命名规则**：`dmradm format` 未给 `--label` 时，默认标签为 `dmr-<serial>`，
其中 `<serial>` 是元数据设备（第一个设备，即 SSD）的序列号；取不到序列号时回退为
`dmr-<bdevname>`（`bdevname` 为该设备名）。若标签已被占用，会警告并改回
`dmr-<bdevname>`。`start` 用磁盘标签命名 DM 设备，并设置 **`dmr-` 前缀**的 DM
UUID。

---

## 七、模块参数参考

所有模块参数都位于 `/sys/module/dm_rtier/parameters/`，权限 `0644`（可运行时写）
**除 `zone_size_mb` 是 `0444`（只读）**。
**这些 sysfs 值是「新 target 的默认值」**：ctr 时拷贝进每个 target 自己的参数副本，
运行期改 sysfs 只影响**后续新建**的 target，不再影响已存在的 target。
19 个行为/调优参数是 **per-target**（table `key=value` 覆盖默认、`param` message 运行
期改，`status --verbose` 的 `PARAMETERS` 分组报**生效值**、`dump` 报**默认值**）；
9 个 debug 钩子（7 个既有行为钩子 + 2 个 trace 测试钩子）保持**全局**。
下表为**全部 29 个**参数（已与各 `.c` 文件的 `module_param`/`MODULE_PARM_DESC` 及
默认值初始化逐一核对：1 个只读几何默认 `zone_size_mb`、19 个 per-target 行为/调优参数、
以及 9 个标 🐞 的全局 debug 钩子）：

| 参数（类型） | 默认值 | 含义 | 调参注意 |
| --- | --- | --- | --- |
| `zone_size_mb` (uint, 0444) | 64 | 容量层为**非分区设备**且元数据里没有记录 zone 大小时的缺省值（MiB，必须 2 的幂）。正常路径用不到：`dmradm format` 把实际值写进元数据并回传给内核，此参数只在裸 `dmsetup table` 且盘上无可用超级块时兜底 | 只读；改了会让「无元数据的裸表」用不同几何，判据请以 `status` 的 `geometry ... src` 为准 |
| `ckpt_disable` (bool) | 0（=开启） | 关闭恢复检查点镜像（0=开，1=关） | 关闭即失去 SSD 故障恢复能力，仅调试/性能对比时用，用完恢复 0；**table 覆盖单向**：仅「默认 0→覆盖 1 禁用」有效，反向（默认 1→覆盖 0 重开）因 ckpt_init 提前 return 而失效 |
| `ckpt_interval_ms` (uint) | 60000 | 两次检查点之间的最小间隔 ms（0=不限流） | 调大降低写放大，但拉大恢复点窗口 |
| `discard_batch_count` (uint) | 64 | 单批物理 discard 的 zone 数上限 | 另有 **4GiB 扇区双 cap**（`RTIER_DISCARD_BATCH_SECTORS`，见 `dm-rtier-discard-cap.h`），两者取小；可运行时改小观测限批，用完恢复 64 |
| `tier_enable` (uint) | 1（=开） | SMR→SSD 提升**总开关** | 0 = 所有提升路径禁用（等于旧行为）；ghost/heat/shadow 都需它=1 |
| `tier_promote_ghost` (uint) | 1 | ghost 立即提升（冷读后立即提回 SSD） | 需 `tier_enable=1` |
| `tier_promote_heat` (uint) | 1 | 热图批量提升 | 需 `tier_enable=1` |
| `tier_heat_age_period` (uint) | 400 | 热老化/提升扫描周期（秒） | 钳制 [1, 86400]；周期变更只影响下一次 arming |
| `migrate_batch` (uint) | 8 | 每次扫描入队上限（快回收 + 慢提升/交换共用） | 钳制 [1, 16] |
| `migrate_emergency_free_hwm` (uint) | 10 | 紧急空闲阈值：free < 此值时慢路径（提升/swap）停、快路径全速逐冷 | 0 禁用紧急模式；须严格低于回收地板 |
| `tier_promote_free_hwm` (uint) | 30 | 仅当 cache 空闲百分比 ≥ 此值才提升 | >100 钳到 100 |
| `tier_promote_heat_min` (uint) | 16 | 批量提升候选的最小热度 | 候选判定用**折半前**热度；有效阈值 0..65535，无钳制，≥65536 等价于关闭 batch 提升。默认 16 等价于旧版「折半后 ≥8」 |
| `swap_heat_margin` (uint) | 0 | 带内 swap 的绝对热差门槛：仅当 `hot − victim > margin` 才交换 | 钳制 [0, 65535]；0 = 原「严格 hot > victim」，65535 ≈ 关闭 swap；相等或不达门槛即否决（计数进 migrate 的 `vetoed`） |
| `tier_shadow` (uint) | 1 | 提升的 chunk 保留 SMR 冗余副本（零回写驱逐） | 需 `tier_enable=1`；关掉会异步排空已持有影子 |
| `tier_shadow_pressure` (uint) | 10 | unmap 顺序区百分比低于此值即回收最老影子 | 0 禁用压力回收，>100 钳到 100 |
| `reclaim_cache_free_hwm` (uint) | 20 | cache 空闲百分比 ≥ 此值即停止回收；**值越低缓存留得越满** | **0 是「关闭门」哨兵，不是「阈值 0%」**（=恒回收，无条件回收、SSD 最空）；见下方指南 |
| `reclaim_heartbeat` (uint) | 10 | 回收 work 无可回收/门关闭时的重入队周期（秒） | 钳制 [1, 3600]；0 会 delay-0 热旋（已钳制为 1） |
| `tier_debug_copy_slice` (uint) 🐞 | 0 | **仅调试**：提升复制每调用至多复制这么多块后 `-EINTR`，0 不限 | 全局；生产环境**禁止置位**；用完必须恢复 0 |
| `tier_debug_bdev_dying` (uint) 🐞 | 0 | **仅调试**：下次 `rtier_check_bdev()` 强制置设备 dying | 全局；生产环境**禁止置位**；只用 `set_module_param` 设置/恢复 |
| `tier_debug_reclaim_invalidate_fail` (uint) 🐞 | 0 | **仅调试**：让 `rtier_reclaim_rnd_data()` 的源 bitmap 失效失败。`1` = 合成 `-EBUSY`；`N` = 注入 `-errno N`（如 5 = -EIO） | 全局；生产环境**禁止置位**；只用 `set_module_param` 设置、用完恢复 0 |
| `tier_debug_zone_readonly` (uint) 🐞 | `0xffffffff`（=关） | **仅调试**：值 = 全局 zone id，init/re-report 时把该 zone 强制成 `BLK_ZONE_COND_READONLY` | 全局；生产环境**禁止置位**；arm 走 `set_module_param`、disarm 用裸 `echo 0xffffffff >`（二次 `set_module_param` 会把记录值覆盖成已 armed 的 id） |
| `tier_debug_flush_primary_fail` (uint) 🐞 | 0 | **仅调试**：下一次 metadata flush 强制 primary SB 写失败（t22 fail-closed 判别） | 全局；生产环境**禁止置位**；只用 `set_module_param` 设置、用完恢复 0 |
| `tier_debug_trace_drop_last` (uint) 🐞 | 0 | **仅调试**：仅 `RTIER_TRACE=y` 存在；让下一条 trace 事件编号但不写 ring（t45 尾部丢失判别） | 全局；生产环境**禁止置位**；用完自动清零或恢复 0 |
| `tier_debug_trace_key_delay_ms` (uint) 🐞 | 0 | **仅调试**：仅 `RTIER_TRACE=y` 存在；`stop` 发布 `stopping` 后、撤销 static key 前延迟 ms（t45 旧 stop/新会话 key 竞态判别） | 全局；生产环境**禁止置位**；用完恢复 0 |
| `migrate_debug_cooldown_secs` (uint) 🐞 | 0 | **仅调试**：覆盖迁移冷却窗为 N 秒（0 = 2×扫描周期） | 全局；生产环境**禁止置位**；测试用完恢复 0 |
| `migrate_debug_ghost_cooldown_secs` (uint) 🐞 | 0 | **仅调试**：覆盖 ghost 冷却窗为 N 秒（0 = 编译期默认 10s） | 全局；生产环境**禁止置位**；测试用完恢复 0 |
| `lru_throttle_hz` (uint) | HZ（=1 秒） | LRU 旋转节流窗口（jiffies），0 关闭 | 0 = 每个 bio 都旋转 |
| `flush_period` (uint) | 10 | 元数据周期 flush 周期（秒） | 钳制 [1, 3600]；越大元数据写放大越小、崩溃丢最近写越多 |
| `copy_throttle` (uint) | 90 | copy 引擎绝对带宽上限（%） | 钳制 [1, 100]；100 不限速（=紧急态）；reclaim 每 pass、promote 每请求读，运行期改立即生效 |

### 分层调参指南

- **`reclaim_cache_free_hwm=0` 是「关闭门」的哨兵值，不是「阈值 0%」**：门判定
  `gated = hwm && (free >= hwm)` 里 `hwm &&` 短路，0 恒为「不挡回收」，于是无条件回收
  （恒回收：复制 ioprio IDLE 让路，不抢占前台；比旧「idle 回收」更激进，
  SSD 最空、利用率最低）。**要「少回收、提高 SSD 利用率」应取低正值（如 20–30），
  而不是 0**。
- **`=100` 只是「≈恒回收」**——`p_unmap==100`（cache 全空、无可迁数据）时门仍不
  判 EVICT，但此时无数据可迁，故几乎等于恒回收。
- **swap 带宽度必须 ≥ cache 粒度**：带内 swap 发生在 `[reclaim_cache_free_hwm,
  tier_promote_free_hwm)`（默认 `[20,30)`，宽 10 点）。若带宽窄于单个 cache zone
  的百分比粒度（`100/nr_cache_zones`），则没有可达的 free 值、swap 分支不可达。
  默认 30 下，`nr_cache_zones ≤ 6`（粒度 ≥ 16.7%）的小 cache 上 swap 不可达；
  需 ≥ 7 个 cache zone（如 640M 循环设备 = 8 个数据 zone）才有 free 值落进带内。
  生产设备 cache zone 数通常远大于此，不受影响。
- **`tier_enable` 是总开关**：`tier_promote_ghost` / `tier_promote_heat` /
  `tier_shadow` 三者都必须有 `tier_enable=1` 才生效。**默认 1（开箱即用）**；置 0
  才回到「所有提升路径禁用」的旧行为。
- **`tier_heat_age_period` 短周期要提前钉**：周期变更只影响下一次 arming，测试/实验
  要短周期时，应在**首次 `start` 之前**钉好参数，或对 target 做 suspend/resume
  重入队。
- **运行时改参必须保证失败也能恢复**：要么走 `set_module_param`
  （`tests/lib/common.sh`，记录旧值并在 EXIT trap 里无条件恢复），要么自己先存旧值、
  在脚本自己的 EXIT trap 里无条件恢复。**禁止裸 `echo >`**——中途失败退出会把改小的
  值泄漏给后续套件和宿主。

> 生产环境如何把参数**持久化**（`/etc/modprobe.d` / sysfs / systemd）以及开机自动
> 挂载，见第十二节。

---

## 八、SSD 故障与 checkpoint 恢复

当 SMR 第 0 zone 是常规区时，`format` 会把 chunk 映射表镜像进 SMR 的 tertiary
元数据 zone（恢复检查点，独立魔数 `RTCK`）。SSD 损坏并更换后，可从该镜像重建 SSD
元数据，使已搬迁到 SMR 的数据重新可读。完整演练：

```sh
# 0. 只读摘要：先看 SMR 上有没有检查点、代/年龄/槽状态
sudo dmradm dump-ckpt /dev/sda

# 1. 预演（--dry-run 只报告不写盘，永远先跑）
sudo dmradm recover-from-smr /dev/nvme1n1 /dev/sda --dry-run

# 2. 真正重建（--force 确认覆盖替换 SSD）
sudo dmradm recover-from-smr /dev/nvme1n1 /dev/sda --force

# 可选：tertiary 超级块损坏时放宽身份交叉核对；重建前备份原始 tertiary
sudo dmradm recover-from-smr /dev/nvme1n1 /dev/sda --allow-missing-tertiary \
            --backup-tertiary=/tmp/tertiary.bak --force

# 3. 启动 target
sudo dmradm start /dev/nvme1n1 /dev/sda

# 4. 上层自愈：跑 scrub（+ autotrim=on 时再 fstrim）修复幻影块
sudo zpool scrub <pool>
sudo fstrim /mnt
```

> 检查孤儿/陈旧残骸的流程必须是 **recover 之后、挂载之前**直接 `check`，不要
> 中途 `start`（内核 orphan sweep 会在挂载时自动 reset 未引用孤儿，冲掉
> `check` 能看到的信号）。

### 语义限制（必须读）

- 恢复是 **best effort**，且**只对带校验和的上层（ZFS 等）安全**。**不得**把它当
  作对普通文件系统（ext4 / 裸设备等）安全——后者可能静默读到陈旧/幻影数据。
- 已搬迁到 SMR 的数据**可读回**；最新写仍留在 SSD 缓存的 chunk 读作**零或陈旧**
  数据（恢复位图按「`[0, wp)` 全有效」安全过近似重建）。
- 恢复后必须跑 `zpool scrub`（autotrim=on 时再加 `fstrim`）以修复幻影块并回收空间。
- `--reserve=<pct>` 的用途正在于此：扣留一部分 SSD 暴露容量，使换上的更小 SSD 仍能
  容纳恢复出的布局。

> 恢复的逐字段语义与 checkpoint 磁盘格式详见 [`metadata-format.md`](metadata-format.md)。

---

## 九、测试

测试套件在 `tests/`，入口 `run-tests.sh`：

```sh
cd tests
./run-tests.sh              # 全量 fast+slow+opt（需要 root + zloop）
./run-tests.sh --unit       # 单元测试，不需要 root
sudo ./run-tests.sh --quick # fast 层 + unit
sudo ./run-tests.sh --changed  # fast 层 + git diff 映射出的套件
sudo ./run-tests.sh --tier slow # 只跑某一层
sudo ./run-tests.sh t05 t06 # 只跑指定套件（优先级最高）
./run-tests.sh --list       # 列出套件、层归属与上次耗时
```

退出码 0 表示没有失败（SKIP 不算失败）。集成套件需要 `CONFIG_BLK_DEV_ZONED_LOOP`
（zloop），runt 相关套件（t19/t20/t23）需要 `null_blk`，ZFS 相关套件（t13/t14）
需要 `zpool`/`zfs`。

**安全边界**：套件只写自建设备——自建的 `/dev/zloopN`、名字以 `dmrt` 开头的
`null_blk` 设备、`$SCRATCH_DIR`（默认 `/tmp/dm-rtier-tests`）下的 loop 文件、名字以
`dmrt` 或 `dmr-` 开头的 DM 设备。`dm_remove_safe()` 会拒绝删除其他前缀的 DM 设备。
详见 [`../tests/README.md`](../tests/README.md)。

---

## 九·五、tracepoint 采集

`RTIER_TRACE=y`（默认）会构建 `dmrt-trace`。采集器按实例会话独占 perf
tracepoint，输出归一化 `events.bin` 和 `meta.json`。

先列出当前实例；`instance=` 后的目录名就是 `--instance-id`：

```sh
sudo sh -c 'for d in /sys/kernel/debug/dm-rtier/instances/*; do
    [ -d "$d" ] || continue
    echo "instance=$(basename "$d") label=$(cat "$d/label") dev=$(cat "$d/dev") active=$(cat "$d/active")"
done'
```

```sh
sudo dmrt-trace collect --instance-id 7 \
    --out /var/log/dmrt/run-$(date +%s)-$$ --mode sample:16 --duration 60
dmrt-trace decode /var/log/dmrt/run-<timestamp>-<pid>/events.bin > events.csv
```

- `--out` 必须是新的或空目录；collector 先加独占锁再检查旧档，已有
  `events.bin`/`meta.json` 或并发使用会拒绝启动，不会覆盖。
- `--target <label>` 只适用于唯一 active label；同 label 多 active 会报歧义。
  `instance-id` 是 `/sys/kernel/debug/dm-rtier/instances/` 的目录名，不是 DM
  设备号；可靠入口是 `--instance-id`。
- 采集中 suspend、删除 target 或 lease 过期时，collector 仍会 drain 并写部分档；
  只有核验 `drained`/session/generation 后才采信 `final_seq`，否则 `meta.json`
  标记 `final_verified=false`/`tail_unverified=true`。
- `RTIER_TRACE=n` 的内核没有实例目录，采集器应报错而不是空成功。
- `meta.json` 带 `format_hash`、`srcversion` 和 `allow_version_mismatch`；
  `--allow-version-mismatch` 只放宽来源信息，不绕过文件 schema 校验。

完整协议、文件 schema 和 perf/ring 校验见 [`tracepoint.md`](tracepoint.md)。

---

## 十、常见问题排查

### 魔数不匹配（设备被 `zoned` 目标或 `dmzadm` 拒绝，反之亦然）

dm-rtier 的超级块魔数 `RTIER_MAGIC` / `DMR_MAGIC` = `'R','T','I','R'`
（`0x52544952`），与 dm-zoned 的 `'D','Z','B','D'`（`0x445a4244`）刻意不同。因此
`dmradm` 格式化的设备会被内核 `zoned` 目标与 `dmzadm` 拒绝，反之亦然。要用 rtier
必须重新 `dmradm format`——**这会清空设备上的全部数据**（见第十一节）。

### `mkfs.ext4` 无法直接写裸 host-managed zoned 设备

裸顺序设备只能从写指针顺序追加、不能随机写，`mkfs.ext4` 直接打在上面会 I/O error。
要先建 `rtier` target，再在暴露出的 target 设备上建文件系统。

### 擦元数据只清设备开头不够

次级超级块不在设备开头，而在下一个元数据 zone（64MiB zone 时为块 16384）。只清
开头会残留次级超级块，导致设备仍被识别为 rtier 元数据。正确擦除方式参考
`tests/integration/t05-check-repair.sh`。

### 模块引用计数泄漏 / D 状态进程

内核错误路径 oops（例如 NULL 解引用发生在 target 构造函数里）会泄漏模块引用，
模块永久无法卸载、留下不可杀的 D 状态进程。识别特征：`modprobe -r dm-rtier` 报
busy、`/proc/modules` 里 dm_rtier 引用计数异常、有卡在 D 态的进程且 SIGKILL 无效。
此类情况**只能重启**（本机是 Proxmox 宿主机，重启前先征求用户同意）。

### Secure Boot 拒绝 DKMS 模块

日志出现 `Key was rejected by service`，说明 DKMS MOK 公钥未登记，按第二节的 MOK
注册流程处理（或关闭 Secure Boot）。

### DKMS 装了旧模块

症状：改了内核代码、跑测试仍是旧行为。原因：`dkms install` 在存在旧构建产物时跳过
重编。按第三节「DKMS 重编陷阱」全清重装，并用 `strings` 验证新符号。

---

## 十一、安全须知

### 危险操作黑名单（绝对不要做）

- **绝对不要用内核自带的 `zoned` target 去挂载 rtier 元数据**（或空盘、异种元数据）：

  ```sh
  # 禁止！会 oops 内核并需要重启
  echo "0 $sz zoned /dev/<rtier-formatted-dev>" | dmsetup create x
  ```

  上游 `dm-zoned` 的空指针解引用**至今未修**，会 oops 内核、泄漏 `dm_zoned` 模块
  引用、留下不可杀的 D 状态进程，**必须重启**。`tests/integration/t08-magic-isolation.sh`
  已把这条测试标记为 SKIP 并注明原因，不要「顺手启用」。详见
  `docs/upstream-issue-dm-zoned-null-deref.md`。


### format / recover 前再三确认

- `format` 会**清空设备上全部数据**；`recover-from-smr` 会**覆盖替换 SSD**。
  两者都是数据破坏型操作。
- 设备路径在 `/dev/` 下会因重插/重启而漂移，务必用 `lsblk -o NAME,SERIAL,MODEL,SIZE`
  等交叉确认后再操作。
- 恢复只对校验和上层安全，普通文件系统不要依赖它兜底（见第八节）。

---

## 十二、开机自启与持久化配置

### 开机自动挂载

`dmradm start` 创建的 rtier target 是**瞬态**的：它只存在于本次运行期，重启后消失，
必须重新创建。要开机自动挂载，就要在开机时先重建 target、再挂载其上的文件系统。
仓库**不内置** udev/systemd 规则，需要自己配；下面是标准做法。

**第一步：确定稳定的设备路径。** `/dev/nvme0n1`、`/dev/sda` 这类路径会随磁盘插入
顺序/控制器枚举而漂移，脚本里应改用 `/dev/disk/by-id/`（或 `by-path/`）下的稳定
符号链接：

```sh
ls -l /dev/disk/by-id/    # 记下 SSD 与 SMR 各自的 wwn-* / nvme-* / ata-* 链接
```

DM 设备名本身是稳定的：`format` 写入的标签（默认 `dmr-<SSD 序列号>`，或显式
`--label`）决定 `/dev/mapper/<标签>`，与设备枚举顺序无关。

**第二步：写一个 systemd oneshot 单元**，在本地文件系统挂载之前把 target 建出来，
并在 `ExecStop` 里反向拆除。推荐「service 管 target、fstab 管挂载」的拆分：

```ini
# /etc/systemd/system/dmr-mytier.service
[Unit]
Description=dm-rtier target mytier
After=local-fs-pre.target
Before=local-fs.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/sbin/dmradm start /dev/disk/by-id/<SSD-ID> /dev/disk/by-id/<SMR-ID>
ExecStop=/usr/sbin/dmradm stop  /dev/disk/by-id/<SSD-ID> /dev/disk/by-id/<SMR-ID>

[Install]
WantedBy=multi-user.target
```

```sh
sudo systemctl enable dmr-mytier.service
```

**第三步：在 fstab 里用文件系统 UUID 挂载**，并用 `x-systemd.requires=` 让挂载依赖
上面的 service：

```sh
sudo mkfs.ext4 /dev/mapper/mytier      # 首次：在 target 上建文件系统
blkid /dev/mapper/mytier               # 记下 UUID
```

```fstab
# /etc/fstab
UUID=<文件系统UUID>  /mnt/tier  ext4  defaults,x-systemd.requires=dmr-mytier.service,noatime  0  2
```

要点：

- `x-systemd.requires=dmr-mytier.service` 保证 systemd 先跑 `dmradm start` 建出
  `/dev/mapper/mytier`（udev 已同步出设备节点），再挂载；关机时按相反顺序先卸载、
  再 `stop`。
- `start` 内部会先自动 `modprobe dm-rtier`，无需另写模块加载单元。
- 不想用 fstab 时，也可把 `mount`/`umount` 直接放进单元的 `ExecStart`/`ExecStop`
  （例如 `ExecStart=/bin/sh -c 'dmradm start ... && mount /dev/mapper/mytier /mnt/tier'`）。
  拆到 fstab 的好处是 systemd 会正确处理挂载点依赖与卸载顺序。
- 调试：`systemctl status dmr-mytier.service`、`journalctl -u dmr-mytier.service`；
  确认 target 是否已建用 `dmsetup ls`。
- 非 systemd 环境：等价做法是在 `/etc/rc.local`（或发行版对应 init 脚本）里执行同一条
  `dmradm start ... && mount ...`，并在关机脚本里 `umount ... && dmradm stop ...`。

### 参数设置（全部可设参数）

可设置的参数分三类，各有不同的设置时机与方法：

1. **内核模块参数**（29 个：28 个 0644 可写 + `zone_size_mb` 0444 只读）——
   运行时改，或开机加载时改，见下文。
2. **格式化期参数**（`--seq` / `--label` / `--reserve` / `--force`）——只在
   `format` 时写入元数据，之后**不能运行时改**；要改必须重新 `format`（见
   第四节）。
3. **运行时动作消息**（`reclaim` / `discard` / `ckpt`）——经 `dmsetup message`
   触发，是命令而非参数（见第六节）。

#### 内核模块参数：三种通用设置方法

29 个参数都是 `module_param(...)`：28 个权限 0644（**运行时可直接写 sysfs**），
`zone_size_mb` 是 0444（只读，只能开机加载时定）；加载时可用 modprobe.d 预置。方法对每个参数都一样，只差「值类型」（bool 写 0/1 或
Y/N，uint 写整数）与「生效时机」（见下一小节）。以 `reclaim_cache_free_hwm`（uint）
与 `ckpt_disable`（bool）为例：

1. **模块加载时永久生效**——写 `/etc/modprobe.d/`（`dmradm start` 自动加载模块时
   同样读到，本机实测 `options dm-rtier reclaim_cache_free_hwm=42` 加载后即为 42）：

   ```sh
   # /etc/modprobe.d/dm-rtier.conf —— 可写多行，一次覆盖多个参数
   options dm-rtier reclaim_cache_free_hwm=80
   options dm-rtier ckpt_disable=0
   ```

   ```sh
   sudo modprobe -r dm-rtier && sudo modprobe dm-rtier   # 让新值生效（先停掉所有 target）
   cat /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm   # 验证 = 80
   ```

2. **运行时临时生效（重启失效）**——直接写 sysfs（参数权限 0644）：

   ```sh
   echo 80 | sudo tee /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm   # uint
   echo 0  | sudo tee /sys/module/dm_rtier/parameters/ckpt_disable             # bool
   ```

3. **运行时且开机持久**——在开机单元的 `ExecStartPost` 里写 sysfs（比 modprobe.d
   灵活：不要求先卸载模块）：

   ```ini
   # 接在 dmr-mytier.service 的 [Service] 段，可写多行
   ExecStartPost=/bin/sh -c 'echo 80 > /sys/module/dm_rtier/parameters/reclaim_cache_free_hwm'
   ExecStartPost=/bin/sh -c 'echo 0  > /sys/module/dm_rtier/parameters/ckpt_disable'
   ```

> 说明：「禁止裸 `echo >`」的纪律针对的是**测试脚本**——中途
> 失败会把改小的值泄漏给后续套件和宿主，必须用 `set_module_param` 记录并恢复。这里
> 讨论的是**生产环境的开机持久化配置**：写入的值就是你要长期保持的稳态，不存在
> 「恢复」问题，三种方式都安全。反过来，生产环境**不要**置位 6 个仅调试参数
> （`tier_debug_copy_slice` / `tier_debug_bdev_dying` /
> `tier_debug_reclaim_invalidate_fail` / `tier_debug_zone_readonly` /
> `migrate_debug_cooldown_secs` / `migrate_debug_ghost_cooldown_secs`）。

#### 全部 29 个模块参数：生效时机与设置注意

下表按「生效时机 + 设置注意」列出全部参数；各参数的**类型 / 默认值 / 含义**见
第七节参数表（不在此重复）。「立即」= 参数是模块全局量，sysfs 写入后下一次使用即
读到新值；只有标注「下次 arming」的是例外。

| 参数 | 生效时机 | 设置注意 |
| --- | --- | --- |
| `ckpt_disable` | 立即 | bool（sysfs 显示 Y/N，写 0/1/Y/N 均可） |
| `ckpt_interval_ms` | 立即 | uint；0 = 不限流（每次 ckpt 都写） |
| `discard_batch_count` | 立即 | uint；另有 4GiB 扇区双 cap（取小） |
| `reclaim_cache_free_hwm` | 立即 | uint；0 = 旧行为，>100 钳 100 |
| `lru_throttle_hz` | 立即 | uint；0 = 关闭节流 |
| `tier_enable` | 立即 | uint 0/1，默认 1；转 0 会先排空提升队列才彻底关 |
| `tier_promote_ghost` | 立即 | uint 0/1；需 `tier_enable=1` |
| `tier_promote_heat` | 立即 | uint 0/1；需 `tier_enable=1` |
| `tier_heat_age_period` | **下次 arming** | uint；钳 [1,86400]；要短周期须在首次 `start` 前钉参，或 suspend/resume 重入队 |
| `migrate_batch` | 立即 | uint；钳 [1,16] |
| `migrate_emergency_free_hwm` | 立即 | uint；0 = 禁用紧急模式 |
| `tier_promote_free_hwm` | 立即 | uint；>100 钳 100 |
| `tier_promote_heat_min` | 立即 | uint；判定用折半前热度，有效 0..65535；无钳制，≥65536 等价于关闭 batch 提升 |
| `tier_shadow` | 立即 | uint 0/1；转 0 会异步排空已持有影子 |
| `tier_shadow_pressure` | 立即 | uint；0 禁用压力回收，>100 钳 100 |
| `reclaim_heartbeat` | **下次 arming** | uint；钳 [1,3600]；0 会 delay-0 热旋（已钳为 1） |
| `flush_period` | 立即（下一次 flush 周期生效） | uint；钳 [1,3600] |
| `copy_throttle` | 立即 | uint；钳 [1,100]；100 不限速（=紧急态） |
| `swap_heat_margin` | 立即 | uint；钳 [0,65535]；0 = 严格 `hot > victim`，65535 ≈ 关闭 swap |
| `zone_size_mb` | **仅加载时（0444 只读）** | uint；只影响「无元数据的裸表」兜底几何 |
| `tier_debug_copy_slice` | 立即 | **仅调试，生产禁止置位** |
| `tier_debug_bdev_dying` | 立即 | **仅调试，生产禁止置位** |
| `tier_debug_reclaim_invalidate_fail` | 立即 | **仅调试，生产禁止置位** |
| `tier_debug_zone_readonly` | 立即 | **仅调试，生产禁止置位** |
| `tier_debug_flush_primary_fail` | 立即 | **仅调试，生产禁止置位** |
| `tier_debug_trace_drop_last` | 立即（仅 `RTIER_TRACE=y` 模块存在） | **仅调试，生产禁止置位** |
| `tier_debug_trace_key_delay_ms` | 立即（仅 `RTIER_TRACE=y` 模块存在） | **仅调试，生产禁止置位** |
| `migrate_debug_cooldown_secs` | 立即 | **仅调试，生产禁止置位** |
| `migrate_debug_ghost_cooldown_secs` | 立即 | **仅调试，生产禁止置位** |

#### 「SSD 空闲参数」调参直觉（reclaim_cache_free_hwm）

「SSD 空闲参数」指 `reclaim_cache_free_hwm`：**当 cache（SSD）空闲百分比 ≥ 该值时，
即使 reclaim 处于空闲也停止回收**，让热数据常驻 SSD。**方向记牢：值越大，回收越勤、
SSD 越空（利用率越低）；值越小（低正值），回收越懒、SSD 越满（利用率越高）。**默认
20；**0 是「关闭门」的哨兵值**（不是「阈值 0%」），完全回到旧行为（空闲时总是回收、
SSD 最空）；>100 会被钳到 100。

| 值 | 效果 | 适用场景 |
| --- | --- | --- |
| 0 | **关闭门**（哨兵）：idle 总是回收，SSD 保持最空（利用率最低），热数据也被搬到 SMR | 容量吃紧、以顺序写为主 |
| 20（默认） | 空闲 ≥20% 即停回收，SSD 大部分装满（利用率最高）；写突发余量小 | 通用默认、读多写少 |
| 30–60 | 空闲 ≥30~60% 即停回收，SSD 中等装填 | 折中 |
| 80–100 | 空闲 ≥80~100% 才停回收：回收更勤、SSD 更空（几乎全空），写余量最大 | 写密集、需要大量空闲 cache |

> 其余与「SSD 空闲」相关的分层参数见第七节参数表：`tier_promote_free_hwm`（cache
> 空闲 ≥ 此值才允许 SMR→SSD 提升，默认 30）、`tier_shadow_pressure`（unmap 顺序区
> 百分比低于此值回收最老影子，默认 10）。它们都是 `tier_enable=1` 下的提升侧参数。
