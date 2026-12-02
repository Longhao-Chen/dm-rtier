# dm-rtier

<p align="center">
  <img src="docs/logo/dm-rtier-logo.svg" width="120" alt="dm-rtier">
</p>

`dm-rtier` 是一个面向「SSD + 大容量盘」的分层存储 device-mapper 目标
（模块名 `dm_rtier`、目标名 `rtier`），配套用户态工具 `dmradm`。它以 SSD 作为
低延迟随机写缓存、以第二台设备作为大容量归档层，向上层呈现一个可随机写的
块设备。

第二台设备（容量层）可以是两种：

- **host-managed SMR**（首选，顺序区密度最高）——几何从硬件读取；
- **普通块设备（HDD）**——没有分区抽象，整盘按选定 zone 大小模拟进顺序池
  （随机写、无硬件写指针、无 `ZONE_RESET`），格式化时给一次
  `--zone-size=<MiB>`（2 的幂，缺省 64 MiB），之后每个操作都从元数据读回。

分层存储是它的核心：热数据留在 SSD 缓存，冷数据由回收（reclaim）迁往 SMR，热点
再经 heat + ghost 提升（promotion）迁回 SSD；被提升的 chunk 在 SMR 侧保留影子
副本（shadow zone），驱逐时零回写即可腾出缓存空间。配合读热路径无锁化（路径 B）
与按 chunk 并行的内联 fast path，兼顾随机写性能、容量成本与缓存命中率。

## 依赖

- 目标内核头文件（`/lib/modules/$(uname -r)/build`）
- 运行内核 `CONFIG_BLK_DEV_ZONED=y`
- `dkms`、`make`、C 编译器

## 支持的内核

实测可正常编译运行：

- PVE `7.0.14-11/12-pve`（开发/验证内核）
- Ubuntu 24.04 noble `hwe-7.0`（如 `7.0.0-30`）
- mainline/stable `6.18.y`（如 `6.18.48`）及 `7.0`–`7.2.3`（实测上界）

PVE `7.0.14-30-pve` 已验证可编译，尚未验证加载和运行。构建会根据目标内核头文件
自动选择 `dm_io()` 的五参数或六参数接口。

更旧的内核（主线 <7.0、Ubuntu <hwe-7.0 等）缺少所需 API，编译即失败。

## 安装

**一键安装（推荐，内核模块 + dmradm 一起）**

```sh
./install.sh                 # 编译并安装（或更新）内核模块 + 用户态 dmradm
```

也可分开：

```sh
./install.sh kernel          # 只装内核模块
./install.sh tools           # 只装 dmradm
./install.sh uninstall       # 卸载两者
./install.sh uninstall-kernel / uninstall-tools   # 只卸载其一
```

等价于 `make install` / `make uninstall`（根 Makefile 转发到 `install.sh`）。

**内核模块单独（DKMS）**

```sh
scripts/dkms-install.sh   # 组装最小源目录 kernel/+shared/+dkms.conf 并 add/build/install
```

卸载：`sudo modprobe -r dm-rtier && sudo dkms remove -m dm-rtier -v 1.0.0 --all`

> 改内核代码后重装，直接重跑 `./install.sh kernel`（或 `scripts/dkms-install.sh`）——
> 内部先 `modprobe -r` + `dkms remove --all` 全清，避免装进旧模块。

**手工编译（不用 DKMS）**

```sh
make                          # 针对当前内核
make KVERSION=7.0.14-12-pve   # 或指定内核
sudo insmod kernel/dm-rtier.ko
```

## 安装用户态工具 dmradm

```sh
./install.sh tools            # 一键（等价于下面四步 + make install）
# 或手动：
cd tools && ./autogen.sh && ./configure && make && sudo make install
# 产物：tools/src/dmradm，安装到 /usr/sbin/dmradm
```

## 快速使用

```sh
dmradm format /dev/<ssd> /dev/<smr>   # 格式化（清空设备数据）
dmradm format /dev/<ssd> /dev/<hdd> --zone-size=64   # 容量层为普通 HDD
dmradm start  /dev/<ssd> /dev/<smr>   # 创建 rtier target（命名 dmr-<serial>）
dmradm stop   /dev/<ssd> /dev/<smr>
```

操作名用裸词（默认方案）；`--` 前缀拼写（`--format` / `--start` / ...）为兼容别名，
两者等价。`install.sh tools` / `make install` 还会装 **bash 补全**（重新登录 shell
生效：补全操作、选项与设备路径）。

也可用 `dmsetup` 直操（目标名 `rtier`）：

```sh
sectors=$(blockdev --getsz /dev/<ssd>)
echo "0 $sectors rtier /dev/<ssd> /dev/<smr>" | dmsetup create rtier-0
dmsetup status rtier-0
dmsetup message rtier-0 0 reclaim
```

## 常用命令

| 命令 | 作用 |
| --- | --- |
| `dmradm format` | 格式化（写入两套元数据，清空数据） |
| `dmradm start` / `stop` | 激活 / 停用 rtier target |
| `dmradm check` / `repair` | 校验 / 修复元数据 |
| `dmradm dump` / `status` | 离线转储 / 在线状态（`--json`、`-w`） |
| `dmradm recover-from-smr` | 从 SMR checkpoint 重建替换 SSD 的元数据 |

完整命令参考、模块参数表、SSD 恢复演练与排查见 [`docs/usage.md`](docs/usage.md)。

## 测试

```sh
cd tests
./run-tests.sh --unit    # 单元测试，无需 root
sudo ./run-tests.sh      # 全量（需 zloop：CONFIG_BLK_DEV_ZONED_LOOP）
```

## 安全须知

- **绝对不要**用内核自带 `zoned` target 挂载 dm-rtier 元数据——会 oops 内核，见
  [`docs/upstream-issue-dm-zoned-null-deref.md`](docs/upstream-issue-dm-zoned-null-deref.md)。
- `format` / `recover-from-smr` 是破坏性操作，操作前确认设备路径。
- 从 SMR 镜像恢复是 best effort，**只对校验和上层（ZFS 等）安全**。
- Secure Boot + DKMS 需先注册 MOK 密钥：`sudo mokutil --import /var/lib/dkms/mok.pub`。

## 文档

| 文档 | 内容 |
| --- | --- |
| [`docs/usage.md`](docs/usage.md) | 使用手册：命令 / 参数 / 恢复 / 排查 |
| [`docs/design.md`](docs/design.md) | 总体设计 |
| [`docs/metadata-format.md`](docs/metadata-format.md) | 磁盘格式与恢复语义 |
| [`docs/status-protocol.md`](docs/status-protocol.md) | 状态观测协议 |
| [`docs/tracepoint.md`](docs/tracepoint.md) | tracepoint 与 dmrt-trace 采集器 |
| [`tools/README.md`](tools/README.md) / [`tools/man/dmradm.8`](tools/man/dmradm.8) | 工具自身文档 |
| [`tests/README.md`](tests/README.md) | 测试套件 |
