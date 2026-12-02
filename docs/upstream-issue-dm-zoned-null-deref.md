# dm-zoned：设备不含有效元数据时 dmz_load_sb() 中的空指针解引用

## 概述

当传入一个不含有效 dm-zoned 元数据的顺序块设备（SMR）时（例如空白设备，
或带有其他目标（target）元数据的设备），`dmz_ctr()` 会触发内核空指针解引用
（NULL pointer dereference）。

`dmz_lookup_secondary_sb()` 在失败路径上有意将 `zmd->sb[1].dev` 清空，但它的
调用方 `dmz_load_sb()` 随即把这个指针传给 `dmz_dev_err()`，后者解引用它以访问
`->bdev`：

```c
	} else
		ret = dmz_lookup_secondary_sb(zmd);

	if (ret) {
		dmz_dev_err(zmd->sb[1].dev, "Read secondary super block failed");
		return ret;
	}
```

其中：

```c
#define dmz_dev_err(dev, format, args...)	\
	DMERR("(%pg): " format, (dev)->bdev, ## args)
```

由于 oops 发生在 target 构造函数内部，`dm_table_add_target()` 取得的模块引用
永远不会被释放：`dm_zoned` 模块被永久锁死、无法卸载（`refcnt` 卡在 1），
`dmsetup` 进程则陷入无法杀死的 `D` 状态。必须重启才能恢复。

受影响范围：当前主线（`drivers/md/dm-zoned-metadata.c`），在 7.0.14-11-pve 上
复现。该代码路径长时间未变，因此所有带 `dm-zoned` 的稳定内核都受影响。

## 调用路径

```
dmz_ctr()
  dmz_ctr_metadata()
    dmz_load_sb()
      dmz_check_sb(&zmd->sb[0])        -> -ENXIO   (bad magic on primary sb)
      dmz_lookup_secondary_sb()        -> -EIO, and sets zmd->sb[1].dev = NULL
      dmz_dev_err(zmd->sb[1].dev, ...) -> NULL->bdev  *** OOPS ***
```

`dmz_lookup_secondary_sb()`，失败路径：

```c
	dmz_free_mblock(zmd, mblk);
	zmd->sb[1].mblk = NULL;
	zmd->sb[1].zone = NULL;
	zmd->sb[1].dev = NULL;

	return -EIO;
```

因此，带着 `sb[1].dev == NULL` 走到错误打印处并非边界情况，而是该函数失败时
的既定结果。

## 复现方法

无需特殊硬件；内核自带的 zoned 回环驱动即可（`CONFIG_BLK_DEV_ZONED_LOOP=m`）。

```sh
modprobe zloop
mkdir -p /var/local/zloop/0
echo "add id=0,capacity_mb=1024,zone_size_mb=64,conv_zones=4" > /dev/zloop-control

# Make sure the device carries no valid dm-zoned metadata
dd if=/dev/zero of=/dev/zloop0 bs=4096 count=64 conv=fsync

# Try to create a dm-zoned target on it
sectors=$(blockdev --getsz /dev/zloop0)
echo "0 $sectors zoned /dev/zloop0" | dmsetup create dmz-test
```

结果：

```
device-mapper: zoned metadata: (zloop0): Invalid meta magic (needed 0x445a4244, got 0x00000000)
BUG: kernel NULL pointer dereference, address: 0000000000000000
#PF: supervisor read access in kernel mode
#PF: error_code(0x0000) - not-present page
Oops: Oops: 0000 [#1] SMP PTI
CPU: 13 UID: 0 PID: 525929 Comm: dmsetup Tainted: P           O        7.0.14-11-pve #1
RIP: 0010:dmz_ctr_metadata+0xfa1/0x1180 [dm_zoned]
RAX: 0000000000000000 RBX: 00000000fffffffb RCX: 0000000000000000
Call Trace:
 <TASK>
 dmz_ctr+0x34b/0x790 [dm_zoned]
 dm_table_add_target+0x198/0x3d0
 table_load+0x172/0x310
 ctl_ioctl+0x309/0x630
 dm_ctl_ioctl+0xe/0x20
 __x64_sys_ioctl+0xa5/0x100
 x64_sys_call+0x103b/0x2390
 do_syscall_64+0x10b/0x14e0
 entry_SYSCALL_64_after_hwframe+0x76/0x7e
 </TASK>
note: dmsetup[525929] exited with irqs disabled
```

`RAX = 0` 是 NULL 的 `struct dmz_dev *`，`RBX = 0xfffffffb` 是
`dmz_lookup_secondary_sb()` 返回的 `-EIO`。

我最初是在一份改了名字、超级块（super block）魔数不同的 dm-zoned 树外副本上
碰到这个问题的，这使「设备带有外来元数据」的情形极易触发；上面的回溯来自
**未修改的树内 `dm_zoned`** 模块读取一个以不同魔数写入的设备，因此该 bug 与
我的改动无关。

### 后果

```
# no dm device was created, but:
$ cat /sys/module/dm_zoned/refcnt
1
$ ls /sys/module/dm_zoned/holders/      # empty
$ rmmod dm_zoned                        # blocks forever
$ ps -eo pid,stat,comm | awk '$2 ~ /D/'
 525929 D    dmsetup
```

泄漏的模块引用和无法杀死的任务会一直持续到重启。

## 建议修复

当 `sb[1].dev` 可能已被清空时，不要解引用它。此时 `sb[0].dev` 总是已赋值
（`dmz_load_sb()` 在读取主超级块之前就为它赋值），因此可用它作为回退，以保持
错误信息有用：

```diff
 	} else
 		ret = dmz_lookup_secondary_sb(zmd);
 
 	if (ret) {
-		dmz_dev_err(zmd->sb[1].dev, "Read secondary super block failed");
+		/*
+		 * dmz_lookup_secondary_sb() clears sb[1].dev on failure, so the
+		 * secondary device may be unknown here. Report against the
+		 * primary device instead of dereferencing a NULL pointer.
+		 */
+		dmz_dev_err(zmd->sb[1].dev ? : zmd->sb[0].dev,
+			    "Read secondary super block failed");
 		return ret;
 	}
```

应用此修复后，同样的复现方法会干净地失败；重要的是，模块引用被释放，模块
不再处于无法卸载的状态：

```
device-mapper: zoned metadata: (zloop0): Invalid meta magic (needed 0x445a4244, got 0x00000000)
device-mapper: zoned metadata: (zloop0): Read secondary super block failed
device-mapper: table: 252:12: zoned: Metadata initialization failed (-EIO)
device-mapper: ioctl: error adding target to table
```

```
$ cat /sys/module/dm_zoned/refcnt
0
$ rmmod dm_zoned                 # succeeds
$ echo $?
0
```

（我在同一代码的树外副本上验证了该修复，并使用不同的 target 名和模块名，以便
能与卡死的树内模块并存加载。上述失败路径与正常路径——格式化、创建 target、
mkfs.ext4、写入 200 MiB、跨重新挂载校验 sha256——都实测通过。）

需要说明的是，也可以在 `dmz_dev_err()` 本身加入防御性的 `WARN_ON_ONCE()`/`NULL`
检查，但修复调用方能让错误信息保持信息量。

## 环境

```
kernel  : 7.0.14-11-pve (x86_64), CONFIG_DM_ZONED=m, CONFIG_BLK_DEV_ZONED=y
backend : zloop (CONFIG_BLK_DEV_ZONED_LOOP), 1 GiB, 16 x 64 MiB zones
hardware: QEMU/KVM guest
```

如有帮助，我很乐意发送补丁。
