# Windows 磁盘

创建和维护 Windows 磁盘，包括给 winvdisks 用的启动盘。功能移植自 DroidVM，GPL-3.0-or-later。

| 部分 | 来源 | 改动 |
|---|---|---|
| `common/`、`pkg/`、`services/`、`store/` | DroidVM-Daemon `272530d` | 见下 |
| `host/` | 新写 | 代替 daemon 里磁盘登记、占用检查、请求分发；命令行 `cli.cpp` 供 adb 使用 |
| `jsoncpp/` | jsoncpp 1.9.6 | 无 |
| `wintool/0001-vhdx.patch` | wintool `5491a91` | 加上连续、写满的 VHDX |
| App 的 `windows/` 包和 `res/*/windows.xml` | DroidVM `0a447950` | 去掉虚拟机；新增 winvdisks、扩容 |

`pkg/` 里的改动：`windows_operation.cpp` 不再用 qemu-img，VHDX 由 wintool 直接写；去掉快照；新增 `disk-grow`、
`winvdisks-setup`、`winvdisks-status`。`windows_disk_fs.cpp` 能读这种 VHDX。`vhdx.cpp` 与 wintool 补丁里的是同一份。

## 启动盘

放在 `/data/winvdisks`：在 userdata 顶层的下一层目录，AuxOS 会扫描，Android 也没有单独加密。

- VHDX，所有块都已分配、顺序排列、没有日志，所以数据区就是带偏移的 raw，wintool 原地读写。
- 先钉住再分配，然后整个写一遍零。只分配不够：f2fs 报告为未写入的块不能映射。
- 装好后 `winvdisks-setup` 装入 `winvdisks`、`wvdufs` 两个驱动，写 `Services\winvdisks\Parameters\Boot`。磁盘改名或
  搬动后要重新设置。
- `winvdisks-status` 用 FIEMAP 检查文件，并比较登记的位置。

## 构建输入

都不进 git：

```
prebuilt/jniLibs/arm64-v8a/libwintool.so    打过补丁的 wintool，NDK r29，API 31
prebuilt/assets/windows-drivers/            已签名的驱动，manifest.json 的格式见 load_builtin_driver_pack()
libs/zstd/upstream                          子模块
```

## 命令行

```sh
libwindows-disks.cli.so TOOL DATA DRIVERS DISKS '{"command":"disk_list"}' '{"action":"winvdisks-status","diskId":"…"}'
```
