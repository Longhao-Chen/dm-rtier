# dm-rtier 用户态工具（dmradm / dmrt-trace）

`dmradm` 是 `dm-rtier` device-mapper 目标（target，`rtier`）的用户态工具，用于
格式化、检查、修复后端设备，启动/停用 target，以及转储/查看元数据与在线状态。
`dm-rtier` 在 host-managed zoned 设备（SMR）上向上层提供随机写访问，`dmradm`
负责准备其磁盘元数据。

它操作**恰好两个设备**：一个常规块设备（SSD，存放元数据与缓存）+ 一个
host-managed zoned 设备（SMR）。`dump-ckpt` 只取 zoned 设备。

> 版本号 `1.0.0` 是 `dm-rtier-tools` 自己的版本，fork 自
> dm-zoned-tools 2.2.2；各源文件头保留上游作者与版权。

## 许可证

GPL-3.0-or-later（部分构建文件为 CC0-1.0），详见 `LICENSES/`。

## 依赖

编译前需安装：

* pkg-config (pkgconf)、m4、autoconf、automake、libtool
* libuuid、libblkid、libudev（systemd）、device-mapper、kmod 库及其开发头文件

## 编译与安装

```sh
cd tools
sh ./autogen.sh
./configure
make
sudo make install          # 默认安装到 /usr/sbin（./configure --help 可查看选项）
```

产物：`tools/src/dmradm`、`tools/src/dmrt-trace`（`--disable-trace` 时不含后者）。

> 从仓库根目录一键安装/卸载见 [`../install.sh`](../install.sh)
> （`./install.sh tools` / `./install.sh uninstall-tools`）或根 `Makefile` 的
> `make install-tools` / `make uninstall-tools`。

## 用法

### 前置：deadline 调度器

顺序设备（SMR）需使用 `deadline` / `mq-deadline` 调度器，避免写请求重排序导致
写 I/O 错误：

```sh
echo deadline > /sys/block/<disk>/queue/scheduler
```

或用 udev 规则强制：

```
ACTION=="add|change", KERNEL=="sd*[!0-9]", ATTRS{queue/zoned}=="host-managed", \
        ATTR{queue/scheduler}="deadline"
```

### 格式化 / 启动 / 停止

```sh
dmradm format /dev/<ssd> /dev/<smr>   # 格式化（清空设备数据）
dmradm start  /dev/<ssd> /dev/<smr>   # 创建 rtier target（命名 dmr-<serial>）
dmradm start  /dev/<ssd>              # 只给一个设备：自动找另一个（按目标 UUID）
# 带 per-target 参数覆盖（可重复）：
dmradm start  /dev/<ssd> /dev/<smr> \
	--param=reclaim_cache_free_hwm=0 --param=tier_enable=0
dmradm stop   /dev/<ssd>              # stop / status 也只给一个设备即可
```

操作名一律用**裸词**（默认方案）；`--` 前缀拼写（`--format`、`--start`、`--status`
等）作为**兼容别名**同样接受，两者完全等价。`status` 每次做模块身份自证（见下）。

`make install` / `install.sh tools` 同时安装 **bash 补全**
（`completion/dmradm` → bash-completion 的 completionsdir，重新登录 shell 生效）：
补全操作（裸词默认 + `--` 别名）、各操作选项与设备路径；`start --param=` 会补
19 个 per-target 参数键。

19 个行为/调优参数是 **per-target**：`start --param=<key>=<value>` 在 ctr 时覆盖，
运行期 `dmsetup message <dm> 0 param <key> <value>` 再改（易失，reload/重启回默认）；
9 个 debug 钩子（7 个既有 + 2 个 trace 测试钩子）保持全局（sysfs）。`status --verbose` 报 per-target **生效值**、
`dump` 报 sysfs **默认值**（标注 `(defaults)`）。

### 容量层为普通 HDD（非分区块设备）

```sh
# zone 大小只在 format 时给一次（2 的幂，缺省 64 MiB）
dmradm format /dev/nvme0n1 /dev/sda --zone-size=64
dmradm start  /dev/nvme0n1 /dev/sda          # 之后无需再给
dmradm status /dev/nvme0n1 /dev/sda          # geometry ... src sb secondary regular
```

HDD 没有分区抽象，也没有硬件 zone 几何，因此：

- 实际 zone 大小取自**二级设备本地块 0 的超级块**（primary 与 tertiary 两份副本
  都在本地块 0，所以这个读不需要任何几何）；`--zone-size` **必须在 format 时给出**（缺省 64 MiB）：format 是破坏性操作，
  不读取盘上原有的任何内容；记录值只在**非 format** 操作里自动读回；
- `--status`（人类与 `--json` 同源）打印内核**生效**的几何与来源（`geometry` 段的
  `src`），`--dump` 打印**落盘**的 `zone_nr_blocks`：两者是独立的真相源，不一致即说明
  元数据与运行时几何漂移；
- `--dump-ckpt` 只给容量层一台即可工作（SSD 丢失场景），几何由 checkpoint 超级块
  自带；
- 设备顺序不能反：二级设备上出现 **primary** 超级块时会被直接指出，而不是绕到
  「没有 zone 几何」这种症状性报错。

### 其他命令

| 命令 | 作用 |
| --- | --- |
| `dmradm check` / `repair` | 校验 / 修复元数据 |
| `dmradm relabel` | 修改标签 |
| `dmradm dump` | 只读转储元数据（`--json`、`--dump-map` / `--dump-zones` / `--dump-bitmap=<id>`） |
| `dmradm status` | 分组在线报告（`--legacy` 保留旧文本布局，`--json` 输出 JSON，`-w` / `-H` 追加写指针 / 逐 chunk 热度表，`--verbose` 追加参数表） |
| `dmradm dump-ckpt` | 只读打印 SMR 恢复 checkpoint 摘要（单设备） |
| `dmradm recover-from-smr` | 从 SMR checkpoint 重建替换 SSD 的元数据（`--dry-run` 预览） |

映射到运行时只读（`BLK_ZONE_COND_READONLY`）区的 chunk：`check` 只打印
Warning，`repair` 不会 unmap（数据仍可读）；如需在物理降级盘上重建，用
`recover`，它会丢弃离线/只读/runt 的物理故障 chunk。

等 gen 的双集**逐块不一致**（崩溃撕裂其中一套）时：`check` 照常诊断并提示
「torn」，**不再建议默认 `repair`**；`repair` 默认拒绝猜测（否则可能用被撕裂的
一套覆盖完好副本），需显式 `--force-set=0|1` 指定保留哪一套，且选项放在设备实参
之后：`dmradm repair <cache> <zoned> --force-set=0`。只有两份超级块均有效且代号
相同才接受该选项；仅剩一份有效副本时用普通 `repair`。刷新恢复镜像时先提交非活动
槽，再更新旧槽；任一步失败立即停止并返回错误。

`status` 默认按容量、分层、持久化、累计 I/O 与诊断分组；可用的细节和零值仍然
显示。25 个模块参数的 `PARAMETERS` 分组默认不打印，`--verbose` 追加。依赖旧文本
的脚本可先使用 `--legacy`，新脚本请用 `--json`（`module_params` 始终输出）。
文本字节值按 1024 进制自动换算，`--json` 的字段和单位不变（字节保持整数）。
`-w` / `-H` 仍按需展开逐 zone 写指针或逐 chunk 热度，`-w` 在 JSON 下忽略。

`status` 每次做**模块身份自证**（stderr、不影响退出码、`--json` stdout 不受
污染）：运行中镜像 srcversion（`/sys/module/dm_rtier/srcversion`）≠ 已安装模块
（`modinfo -F srcversion dm_rtier`）时打警告并提示重载——DKMS 安装只换磁盘
`.ko`、不换已加载镜像，重编后忘重载会静默跑旧代码（见 `docs/usage.md` 的
`status` 一节）。任一侧不可读则静默跳过。

完整命令参考、选项与模块参数见 [`../docs/usage.md`](../docs/usage.md) 与
[`man/dmradm.8`](man/dmradm.8)；`dump` / `status` 的逐字段语义见
[`../docs/status-protocol.md`](../docs/status-protocol.md)。

## tracepoint 采集器（dmrt-trace）

`dmrt-trace` 采集 `dm_rtier` 的 dispatch/promote/reclaim 原始 tracepoint，
写成归一化小端文件，并可解码为 CSV。它默认按 `sample:16` 采样，本阶段（P0 采集基础设施）不接受
`agg`；`RTIER_TRACE=n` 时 `--disable-trace` 不构建它。

```sh
dmrt-trace collect --instance-id N --out /var/log/dmrt/run-$(date +%s)-$$ \
    --mode sample:16 --duration 60
dmrt-trace decode /var/log/dmrt/run-<timestamp>-<pid>/events.bin > events.csv
```

CSV 的 `type`/`op`/`status`/`action`/`origin`/`reason` 以符号名输出
（`dispatch`/`WRITE`/`MAP_PUBLISHED` 等，未知值打印 `UNKNOWN`）；
promote/reclaim 的 `status` 是（负）errno，常见值打印成 `-EIO` 这类名字。

`--target <label>` 只适用于唯一 active label；同 label 多 active 会报歧义，
可靠入口是 `--instance-id`（内核 debugfs `dev` 仍是底层缓存设备号）。
`instance-id` 是 `/sys/kernel/debug/dm-rtier/instances/` 的目录名，列出方式：

```sh
sudo sh -c 'for d in /sys/kernel/debug/dm-rtier/instances/*; do
    [ -d "$d" ] || continue
    echo "instance=$(basename "$d") label=$(cat "$d/label") dev=$(cat "$d/dev") active=$(cat "$d/active")"
done'
```
`--out` 必须是新/空目录，先加独占锁再检查旧 `events.bin`/`meta.json`；
collector 不会覆盖旧档，也不会并发混写同一目录。`meta.json` 带
`format_hash`（raw format 来源指纹）、`srcversion` 与
`allow_version_mismatch`；后者只允许来源信息不一致，不绕过文件 schema 校验。
采集需要可写 debugfs `instances/<id>/trace` 和 perf 权限；失败时非零退出。
逐字段契约见 [`../docs/tracepoint.md`](../docs/tracepoint.md)。

## 文档

- [`../docs/usage.md`](../docs/usage.md) —— 使用手册（命令 / 参数 / 恢复 / 排查）
- [`../docs/status-protocol.md`](../docs/status-protocol.md) —— 状态观测协议
- [`../docs/tracepoint.md`](../docs/tracepoint.md) —— tracepoint 与采集器
- [`../docs/design.md`](../docs/design.md) —— 总体设计
- [`../docs/metadata-format.md`](../docs/metadata-format.md) —— 磁盘格式与恢复语义
- [`../README.md`](../README.md) —— 项目总览与内核模块安装
