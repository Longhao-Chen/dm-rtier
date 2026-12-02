# dmzadm --check/--repair 在含满顺序区的设备上以 SIGSEGV 崩溃

## 概述

在任何包含至少一个**已映射、已写满的顺序区（sequential zone）**的 dm-zoned
设备上，`dmzadm --check` 与 `dmzadm --repair` 都会稳定地以 SIGSEGV（堆缓冲区
溢出）崩溃。崩溃发生在 `dmz_test_bit()` 中，它由
`dmz_check_mapped_zone_bitmap()` 调用。

根本原因是 `dmz_check_mapped_zone_bitmap()` 用 `zone->wp - zone->start` 计算该
zone 的写指针（wp）偏移，但对于没有有效写指针位置的 zone（包括**已写满**的
zone），内核上报 `wp == ULLONG_MAX`。该减法于是产生一个巨大的值，在截断为
`unsigned int` 后被用作循环边界，去索引一个远小得多的位图缓冲区。

由于只要向设备写入，其顺序区就会变满，这实质上影响任何真正使用过的设备。它
并不针对特定的后端（backend）：在 `zloop` 上即可复现，且同样的 `ULLONG_MAX`
约定在 `block/blk-zoned.c` 中以通用方式实现。

受影响版本：`dm-zoned-tools` v2.2.2（当前 master）。

## 复现方法

使用内核自带的 zoned 回环设备（`CONFIG_BLK_DEV_ZONED_LOOP=m`），因此无需真实
SMR 硬件：

```sh
# 1. Create a 2 GiB host-managed zoned device: 32 zones of 64 MiB, 4 conventional
modprobe zloop
mkdir -p /var/local/zloop/0
echo "add id=0,capacity_mb=2048,zone_size_mb=64,conv_zones=4" > /dev/zloop-control

# 2. Format and start the dm-zoned target
dmzadm --format /dev/zloop0 --force
dmzadm --start  /dev/zloop0
label=$(dmsetup ls | awk '/dmz/{print $1}')

# 3. Write enough data to fill some sequential zones
mkfs.ext4 -q -F /dev/mapper/$label
mount /dev/mapper/$label /mnt
dd if=/dev/urandom of=/mnt/f bs=1M count=250 status=none
sync
umount /mnt
dmzadm --stop /dev/zloop0

# Confirm that full zones now exist ("zcond:14(fu)")
blkzone report /dev/zloop0 | grep -c 'zcond:14(fu)'   # -> 5

# 4. Check the device: crashes
dmzadm --check /dev/zloop0
```

输出：

```
/dev/zloop0: 4194304 512-byte sectors (2 GiB)
  Host-managed device
  32 zones, offset 0
  32 zones of 131072 512-byte sectors (64 MiB)
  16384 4KB data blocks per zone
Locating metadata...
  Primary metadata set at block 0 (zone 0)
    Checking super block... OK (version 2, generation 25)
  Secondary metadata set at block 16384 (zone 1)
    Checking super block... OK (version 2, generation 25)
Checking primary metadata set
  Checking data chunk mapping...
    No error: 11 mapped chunks (0 buffered) checked
  Checking zone bitmaps...
Segmentation fault (core dumped)
```

退出状态为 139。

## 分析

回溯（以 `-O0 -g3` 构建）：

```
Program received signal SIGSEGV, Segmentation fault.
0x0000555555559cb9 in dmz_test_bit (bitmap=0x555555568460 "", bit=1006848) at src/dmz.h:299
299		return bitmap[bit >> 3] & (1 << (bit & 0x7));
#0  dmz_test_bit (bitmap=0x555555568460 "", bit=1006848) at src/dmz.h:299
#1  dmz_check_mapped_zone_bitmap (dev=..., mset=..., chunk=26, zone=..., bzone_id=4294967295) at dmz_check.c:516
#2  dmz_check_bitmaps (dev=..., mset=...) at dmz_check.c:663
#3  dmz_check_meta (dev=..., mset=...) at dmz_check.c:713
#4  dmz_check (dev=...) at dmz_check.c:1173
#5  main (argc=3, argv=...) at dmzadm.c:391
```

出错的那个 zone，来自 frame 1：

```
zone->start = 0xe0000
zone->wp    = 0xffffffffffffffff     <-- no valid write pointer
zone->cond  = 14                     (BLK_ZONE_COND_FULL)
zone->type  = 2                      (BLK_ZONE_TYPE_SEQWRITE_REQ)

dev->zone_nr_blocks        = 16384
dev->zone_nr_bitmap_blocks = 1       -> bitmap buffer is 1 * 4096 bytes
```

`dmz_check.c:514` 处执行：

```c
wp_block = dmz_sect2blk(zone->wp - zone->start);
```

其计算结果为：

| 表达式 | 值 |
| --- | --- |
| `zone->wp - zone->start` | `0xfffffffffff1ffff` |
| `dmz_sect2blk(...)`，即 `>> 3` | `2305843009213579263` |
| 截断为 `unsigned int wp_block` | `4294852607` |
| 期望值（zone 已写满） | `16384` |

随后的循环便以这个错误值作为边界：

```c
for (b = 0; b < wp_block; b++) {
        if (dmz_test_bit(dbuf, b))     /* dbuf is only 4096 bytes */
                dzone_weight++;
}
```

`dbuf` 来自 `dmz_read_zone_bitmap()`，它分配
`calloc(dev->zone_nr_bitmap_blocks, DMZ_BLOCK_SIZE)` = 4096 字节，因此
`dbuf[b >> 3]` 会越界访问分配区末尾，最终触达一个未映射页。

用 AddressSanitizer 构建会将其直接识别为堆缓冲区溢出，而非普通的 SIGSEGV：

```
==55272==ERROR: AddressSanitizer: heap-buffer-overflow on address 0x52100002e100
SUMMARY: AddressSanitizer: heap-buffer-overflow src/dmz.h:299 in dmz_test_bit
```

### 为什么 `wp` 是 `ULLONG_MAX`

这是内核对没有有意义写指针的 zone 的既定约定，而非某个驱动的特殊行为。来自
`block/blk-zoned.c`（`blk_zone_wplug_report_zone` 路径）：

```c
if (zone->cond == BLK_ZONE_COND_FULL)
        zone->wp = ULLONG_MAX;
```

同一文件也为常规区（conventional zone，`BLK_ZONE_COND_NOT_WP`）、只读和离线
zone 设置 `wp = ULLONG_MAX`。`zloop` 在 `zloop_mark_full()` 中同样如此：

```c
zone->cond = BLK_ZONE_COND_FULL;
zone->wp = ULLONG_MAX;
```

因此，任何计算 `wp - start` 的代码路径都必须先确认该 zone 确实拥有有效写指针。

注意，`dmz_dev.c` 在为多设备 target 的常规设备（缓存）合成 zone 信息时已经依赖
这一约定：

```c
blkz->wp = (__u64)-1;
blkz->type = BLK_ZONE_TYPE_UNKNOWN;
blkz->cond = BLK_ZONE_COND_NOT_WP;
```

## 建议修复

按 zone 状态归一化写指针，而不是盲目相减，并将结果钳制到 zone 大小。例如，在
`dmz.h` 中增加一个 helper：

```c
/*
 * Number of written blocks in a zone, that is, the zone write pointer
 * position relative to the start of the zone, in blocks.
 *
 * The write pointer of a zone is only meaningful for sequential write
 * required zones that are neither full, read-only nor offline: for all
 * other zones the kernel reports an invalid write pointer position
 * (ULLONG_MAX), so "wp - start" must never be used directly. A full zone
 * is entirely written, hence its write pointer is at the end of the zone.
 */
static inline unsigned int dmz_zone_wp_block(struct dmz_dev *dev,
					     struct blk_zone *zone)
{
	unsigned int wp_block;

	if (dmz_zone_cond(zone) == BLK_ZONE_COND_FULL)
		return dev->zone_nr_blocks;

	if (dmz_zone_wp_sector(zone) == (__u64)-1 ||
	    dmz_zone_wp_sector(zone) < dmz_zone_sector(zone))
		return 0;

	wp_block = dmz_sect2blk(dmz_zone_wp_sector(zone) -
				dmz_zone_sector(zone));

	return wp_block > dev->zone_nr_blocks ?
		dev->zone_nr_blocks : wp_block;
}
```

然后在 `dmz_check.c` 中当前进行相减的两处使用它：

* `dmz_check_mapped_zone_bitmap()`（`wp_block = dmz_sect2blk(zone->wp - zone->start);`）
* `dmz_check_unmapped_zone_bitmap()`，它在其「unmapped sequential zone not
  empty」消息中打印 `dmz_sect2blk(zone->wp - zone->start)`，并以
  `zone->wp != zone->start` 作为该消息的门控条件——对满 zone，打印出的值是垃圾
  值。用归一化值与 0 比较，既能修正该消息，也能保持空判断正确。

注意，修复 `wp_block` 同样修复了 `dmz_check_mapped_zone_bitmap()` 中更靠下的
缓冲 zone（buffer zone）循环，因为它们以同一变量为边界。

## 第二个相关问题：多设备 target 的 `wp` 偏移

`dmz_dev.c` 中的 `dmz_get_dev_zones()` 会把 zone 位置平移到 target 的地址空间，
用于次要设备：

```c
blkz->start += sector_offset;
blkz->wp += sector_offset;
```

对于上报 `wp == ULLONG_MAX` 的 zone，这会破坏该哨兵值（发生回绕），于是「没有
有效写指针」的信息被静默丢失，之后任何 `wp` 的使用者都会看到一个任意值。建议
修复：

```c
blkz->start += sector_offset;
if (blkz->wp != (__u64)-1)
        blkz->wp += sector_offset;
```

## 调试中发现的第三个不相关问题：未初始化的 `dev->bdev`

在 AddressSanitizer 下验证该修复时，同一命令在产生任何输出之前出现了第二次
崩溃：

```
==52714==ERROR: AddressSanitizer: SEGV on unknown address 0x000000000018
    #0 dmz_get_dev_zones src/dmz_dev.c:392
    #1 main src/dmzadm.c:366
```

在 `dmzadm.c` 中，`dev` 本身在分配后被清零，但每个设备的数组没有被清零：

```c
dev->bdev = malloc(sizeof(struct dmz_block_dev) * dev->nr_bdev);
```

`bdev->block_offset` 只在 `dev->nr_bdev > 1` 分支中赋值，因此对单设备 target，
它保留 `malloc()` 返回的任意值。在普通构建中，新堆页恰好为零，所以通常不可见；
在 ASan 下内存被 `0xbe` 填充，`dmz_sector_to_bdev()` 因而找不到匹配设备并返回
`NULL`：

```
(gdb) p dev->nr_bdev
$1 = 1
(gdb) p dev->bdev[0].block_offset
$3 = 13744632839234567870      # 0xbebebebebebebebe
(gdb) p bdev
$4 = (struct dmz_block_dev *) 0x0
```

随后 `dmz_get_dev_zones()` 在 `dmz_dev.c:392`（`bdev->type`）解引用那个 `NULL`。
建议的两处修复：

```c
dev->bdev = malloc(sizeof(struct dmz_block_dev) * dev->nr_bdev);
if (!dev->bdev) {
        fprintf(stderr, "Cannot allocate device memory\n");
        return 1;
}
memset(dev->bdev, 0, sizeof(struct dmz_block_dev) * dev->nr_bdev);
```

再在 `dmz_get_dev_zones()` 中对 `dmz_sector_to_bdev()` 的结果加一个 `NULL` 检查，
因为该函数被文档说明可能返回 `NULL`。（`dmz_lib.c` 中的其他调用方也未检查就解
引用它。）

## 验证

应用上述全部修复后，在同一个 2 GiB / 32-zone、含 5 个满顺序区的 `zloop` 设备
上：

```
$ dmzadm --check /dev/zloop0
...
Checking primary metadata set
  Checking data chunk mapping...
    No error: 11 mapped chunks (1 buffered) checked
  Checking zone bitmaps...
    No error: 20 unmapped zones + 12 mapped zones checked
  Validating secondary metadata set against primary metadata set...
    No error: 34 blocks checked
No error detected
$ echo $?
0
```

`--repair` 也能干净地完成，且 `--check` / `--repair` 的 ASan 构建不报告任何内存
错误（只有退出时一个既存的一次性 `realpath()` 泄漏）。

多设备（缓存 + 顺序设备）配置也验证通过，因为它正是触发 `wp` 偏移路径的情形：

```
$ dmzadm --format /dev/loop0 /dev/zloop0 --force
$ dmzadm --start  /dev/loop0 /dev/zloop0
$ dmsetup table dmz-loop0
0 4063232 zoned 7:0 259:0
# ... mkfs, write 400 MiB, verify sha256 across a remount, stop ...
$ dmzadm --check /dev/loop0 /dev/zloop0
    No error: 13 mapped chunks (4 buffered) checked
    No error: 22 unmapped zones + 17 mapped zones checked
    No error: 42 blocks checked
  Tertiary superblock at block 131072 (zone 8)
    Checking super block... OK (version 2, generation 0)
No error detected
```

## 环境

```
dm-zoned-tools : v2.2.2 (master)
kernel         : 7.0.14-11-pve (x86_64)
backend        : zloop (CONFIG_BLK_DEV_ZONED_LOOP), 2 GiB, 32 x 64 MiB zones,
                 4 conventional zones
distro         : Debian trixie
gcc            : 14.x
```

如有帮助，我很乐意为这三个问题中的任意一个或全部发送补丁。
