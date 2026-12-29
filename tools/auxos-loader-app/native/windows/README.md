# Windows 磁盘

创建和维护 Windows 磁盘，包括给 winvdisks 用的启动盘。功能移植自 DroidVM，GPL-3.0-or-later。

| 部分 | 来源 | 改动 |
|---|---|---|
| `common/`、`pkg/`、`services/`、`store/` | DroidVM-Daemon `272530d` | 见下 |
| `host/` | 新写 | 代替 daemon 里磁盘登记、占用检查、请求分发；命令行 `cli.cpp` 供 adb 使用 |
| `jsoncpp/` | jsoncpp 1.9.6 | 无 |
| App 的 `windows/` 包和 `res/*/windows.xml` | DroidVM `0a447950` | 去掉虚拟机；新增 winvdisks、快照、调整容量、设备驱动 |

`pkg/` 里的改动：`windows_operation.cpp` 不再用 qemu-img，VHDX 由 wintool 直接写；去掉 DroidVM 的快照，另写下面的；新增 `disk-size-limits`、`disk-grow`、
`disk-shrink`、`winvdisks-setup`、`winvdisks-status`；证书可以只进指定的存储区。磁盘里的分区、文件系统和文件都由 wintool 读（`disk inspect`、`fs`），调整容量由 `disk resize` 一步做完，这里不再自己解析或改写磁盘。磁盘列表要的几个数由 `host/vhdx_summary.cpp` 直接从文件头读，免得每个磁盘启动一次 wintool。

## 启动盘

所有磁盘都放在 `/data/auxos/disks`：AuxOS 会扫描这里，Android 也没有单独加密。

- VHDX，固定或动态都可以。Windows 没有正常关机时，日志由 AuxOS 的内核重放；这一种还没有在实机上启动过。
- 逻辑扇区 4096，和 UFS 一样。AuxOS 映射出来的盘沿用底层扇区，512 的盘要再叠一层 loop 才找得到分区。
- 固定的盘先钉住再分配，然后整个写一遍零。只分配不够：f2fs 报告为未写入的块不能映射，空洞可以。
- AuxOS 的 vhdmap 把盘映射成最多 4096 段；段数更多、日志不空或有快照的，由内核直接读（`CONFIG_VDISK`，`ed2fe80c8b` 起）。
  打开 `next-os-write` 时它会拒绝这些盘；默认是关的，App 也不打开。winvdisks 自己找到文件并给它加块，所以位置不必固定。
- 装好后 `winvdisks-setup` 装入 `winvdisks`、`wvdufs` 两个驱动，写 `Services\winvdisks\Parameters\Boot`。磁盘改名或
  搬动后要重新设置。
- 驱动的 INF 必须是 `StartType=0`：Windows 首次配置会按 INF 重装设备，写 3 的话第二次启动就是 0x7B。
- `winvdisks-status` 按上面这些条件检查文件，并比较登记的位置。
- 动态 VHDX 长大时 userdata 要有空间。放不下时数据盘会被 Windows 脱机，腾出空间再挂载就好；启动盘会蓝屏 `0x57564446`。
- winvdisks 1.0.8.0 起另有 `Parameters\Boot\Disk`（REG_MULTI_SZ），有它就不看我们写的四个值。旧的四个值仍然有效。
  Windows 里的 `wvdctl` 会写 `Disk`，所以 `winvdisks-setup` 写好四个值以后把它和 `FileSystem` 删掉，启动状态也先看它。
  两种写法里没有写明可写的，驱动都按只读打开，Windows 起不来，启动状态会说“未设为启动盘”。
- 固定和动态的 VHDX 都在实机上启动过（见“实机记录”）。断电后写入是否还在，还没有实机结果。
- 用过 winvdisks 以后，安卓下次开机的 fsck 会重建三个配额文件（`Fixing Quota file`）。这是设计如此，winvdisks 不更新配额。

## root 服务的边界

- 请求里的主机路径只能在 `/data/auxos/disks`、App 自己的目录、共用存储（`/data/media`）之内；用 `openat2` 从该目录往下
  查，途中有符号链接就拒绝，目标只能是普通文件或目录。登记和删除磁盘同样检查。SD 卡和 U 盘（`/mnt/media_rw`）只能当来源
  读取，不能写入、登记或删除。见 `host/paths.h`。
- 服务自己的文件（驱动、更新缓存、磁盘列表、临时文件）在 `/data/auxos/app`，只有 root 能改。卸载 App 不会删它，
  更新缓存可能有几 GB；App 里有「清除更新缓存」，设置页也写明了。
- 改动磁盘之前先查有没有别人在用：loop 设备、映射到这些块的 device-mapper、挂载、打开着它或映射进内存的程序。查不了也按
  使用中处理。登记时查一次，拿到写锁后再查，之后每次启动会写盘的 wintool 前都再查。见 `host/in_use.h`。
- 写入的路径（输出、BCD、磁盘本身）在每次启动 wintool 前再核对一次。核对之后路径仍以文字交给 wintool，所以能在这一瞬间
  往底层放符号链接的人（root 或本 App）不在防范之内。
- wintool 只认构建时的那一个：构建把 `libwintool.so` 的 SHA-256 写进 `BuildConfig.WINTOOL_SHA256`，服务启动时核对，不符
  就不启动。

## 本机的分区

由 `host/partition_edit.cpp` 做，只改 userdata 及其后面的分区。

- 安卓每次开机、挂载 userdata 之前都会运行 `resize.f2fs`，把文件系统撑满分区。缩小过的 F2FS 只要分区比它大，这个工具就会
  算小元数据区，毁掉数据。所以缩小之后，分区必须正好在 F2FS 结束的地方结束；放大时也只提供这个工具不会算错的大小。
- 缩小 userdata 之前先留下记录 `userdata-shrinking`（分区的 GUID 和起点）。中途停下的，下次启动服务或下次改分区时凭记录
  做完；分区表有一份损坏也能从另一份重建。没有记录、或者记录说的不是这个分区时，什么都不改。
- **从 F2FS 缩小到分区表写完之间有极短的一段时间，这时断电的话，安卓下次开机会先于本服务看到多出来的空间。** 这一段在 App
  里无法消除，缩小时不要断电或重启。
- 每次改变大小都要求安卓下次挂载时做完整检查。在那之前不能再缩小。
- 给 Windows 用的分区一般是 Basic Data。Y700 的固件按这个类型在所有 LUN 上找 modem，不是正好一个就放弃，安全处理器随之
  不启动，spdaemon 会让安卓内核崩溃；所以在 Y700 上改用恢复分区的类型（`DE94BBA4-…`）。wintool 由 `--windows-type` 得知
  实际类型，除 ESP 和 MSR 外都可以。

## 借给别的程序

- 导出到文件管理：虚拟磁盘里 NTFS、FAT、exFAT、ext2/3/4 的分区都可以，不要求有 Windows。写入由 wintool 分段完成。
- 查占用时要看所有程序打开的文件，其中有 App 自己借出去的。只能取内核缓存的属性（`AT_STATX_DONT_SYNC`），否则会去问 App，
  而 App 正等着这次写入。

## 快照和差分磁盘

由 wintool 的 `disk snapshot / revert / merge / derive / layers` 做，格式读写和 Windows 驱动是同一份代码。

- 做快照：现在的文件改名为 `磁盘名.快照名.avhdx`，不再写入；原文件名换成一个只记差异的新 VHDX。所以盘里登记的路径不用改。
- 还原：丢掉差异，重新从最新快照开始。删除快照：把它上面那一层并进去，磁盘内容不变。中途断电后磁盘内容仍然正确，再删一次
  即可接着做完。
- 从快照新建磁盘：同一个快照上再建一个差异文件，换掉磁盘和分区的 GUID（启动配置里的也一起改），并把盘里登记的路径改成新的。还有别的磁盘用着的快照不能删。
- 删除磁盘会连同只有它在用的快照一起删。有快照的磁盘不能调整容量。
- 有快照的磁盘也能作启动盘；用 winvdisks 1.0.10.0 时蓝屏过，见“实机记录”，1.0.12.0 还没有结果。

## 调整容量

- 先用 `disk resize-plan` 查能不能调、最小多少；`disk-size-limits` 把结果给界面。
- 扩大：先加长 VHDX（新的部分写零，包括原来最后一块里没用到的一段），再扩展 Windows 分区。分区表没改成就把 VHDX 缩回去。
- 缩小：先缩小 NTFS 和分区，再裁短 VHDX。移动文件的过程中断电可能损坏磁盘，界面上写明了。
- 改完后 NTFS 带有检查标记，Windows 下次启动会检查。在那之前不能再调整：wintool 不动没检查过的 NTFS。

## 设备驱动

显示、触摸、网络这些驱动不在仓库里，编译时指定驱动包的目录，见 `prebuilt/README.md`。

- 编译时检查：SHA256SUMS、每个驱动一个 INF、支持 ARM64、有签名目录文件。不对就编译失败。
- APK 里是一个 tar.xz。每次装好 App 后，root 服务第一次启动时解到 `/data/auxos/app/drivers/extra`，之后只核对是不是这个
  APK 解的；目录只有 root 能改。
- 建盘时默认全部装入，专业模式可以挑选。根证书只进 `ROOT`，签名证书只进 `TrustedPublisher`，并打开测试签名。
- 不按机型挑选：同一套驱动给所有机型用，由 ACPI 的硬件 ID 决定用哪个。
- 已有的磁盘可以在「驱动管理」里装入。
- 驱动包里可以带 `winvdisks` 和 `wvdufs`，这时用包里的，不用 `prebuilt/` 的那一份。

## 更新文件的来源

由 wintool 负责，已核对 `53250b2` 的（到 `99abb9c` 这几个文件没有变） `src/uup.cpp`、`uup_api.cpp`、`uup_http.hpp`：

- 目录和 SHA-256 清单只从 `https://api.classfun.cn/uup/v1` 取，校验证书；目录锁定后内容变了就拒绝。服务启动时清掉能改
  目录地址和证书的环境变量。
- 更新文件可以走 HTTP（`--allow-http`，微软的分发服务器就是这样），但只限微软的四类域名；HTTPS 不能重定向成 HTTP，HTTP
  也不能重定向到别的主机。
- 每个文件下完（含续传）都重算整个文件的 SHA-256，不符就清空重来，相符才改成正式名字。缓存里的文件每次取用前也重算。

核对过的构建（NDK r29，API 31）的 SHA-256 是 `d5c0dd633ee916897f771c6a74c05f3d5edb3b7a164ed81e87774c9e9135f5e9`；
构建日志里的 `wintool:` 一行是实际装进 APK 的。换 wintool 版本时要重新核对这一节。

## 构建输入

都不进 git：

```
prebuilt/jniLibs/arm64-v8a/libwintool.so    wintool `99abb9c`，NDK r29，API 31；缩小容量和相机驱动要这一版
prebuilt/assets/windows-drivers/            已签名的驱动，manifest.json 的格式见 load_builtin_driver_pack()
libs/zstd/upstream                          子模块
```

## 命令行

```sh
libwindows-disks.cli.so TOOL DATA DRIVERS DISKS '{"command":"disk_list"}' '{"action":"winvdisks-status","diskId":"…"}'
```

## 实机记录

2026-12-27，测试机甲，Windows 11 专业版 26300.9457，驱动包 `20261227b`，wintool `5491a91` 加后来收进 `53250b2` 的补丁：用命令行建盘约 2 分钟，经 AuxOS 启动两次，完成首次
配置并正常关机。Windows 里启动盘是 `WINVDISK VIRTUAL DISK`，可写；`ntoskrnl.exe` 的 SHA-256 与离线读出的一致；回到 Android
后 NTFS 干净、文件未移动。AuxOS 需要 `fix/vhdmap-extents`。这一次没有测 App 界面。

同日在同一台上用命令行核对了 root 服务的边界：目录之外、经过符号链接、带 `..` 的路径都被拒绝；镜像挂着 loop、被映射、被程序打开
时拒绝改动和删除，仍可读取；改名后能查出登记的位置不符，重新设置后恢复。

同日在 App 里实测：建快照、从快照新建磁盘、还原、删除快照、扩容、修改启动配置的确认、删除磁盘。没有测过：UUP 下载、从新目录启动。

同日又测了调整容量和设备驱动（驱动包 `windows-drivers-auxos-261226`，73 个）：28 GiB 缩到 21502 MiB、扩到 30 GiB，前后各核对
7 个文件的校验值；扩大中途失败会缩回原大小。建盘并装入全部驱动用时 1 分 47 秒，75 个驱动都登记在 `SYSTEM` 或 `DRIVERS`
里，引导检查正常。没有测过：带这些驱动启动 Windows。

2026-12-28，Y700 测试机乙（原厂 ROM），App 界面里的安装向导，驱动包 `windows-drivers-auxos-261228`（第六版，79 个），wintool `34b6325`，
AuxOS `98920da7787c`：

- 本地映像 26300.9457 装到 UFS：从安卓划出空间、替换现有 Windows、未使用的空间，各约 2 分钟；都不影响安卓冷启动。
- 每次装好后第一次启动会重启一次，第二次启动进到桌面。桌面上没有异常设备（被 KDNET 占用的 USB 除外）；时钟由 App 交给 AuxOS，
  开机就是对的。26200.10251 用命令行从更新缓存装，约 20 分钟，也到了桌面。
- 启动 AuxOS 时还开着的导出会先收回。
- 同日在 测试机甲：在线版本列表、开始后取消、失败后重试；虚拟磁盘里 ext4、exFAT、NTFS 分区的可写导出，写入后校验一致；USB 可写
  挂载，由电脑写入后三个文件系统都干净。
- 同日在 piano 用命令行：装到固定和动态 VHDX、QCOW2、RAW。
- 从虚拟磁盘启动（winvdisks 1.0.8.0）：向导把 26300.9457 装进 userdata 里 64 GiB 的固定大小 VHDX，约 3 分钟；第一次启动自动重启，
  第二次进到桌面，C: 就在这个虚拟磁盘上。两次回到安卓后，磁盘以外的 1504 个文件校验都一致，fsck 没有报错，重建了配额文件。
  这样启动时 GPU 和传感器报错，ADSP、CDSP 没有启动（装在分区上的都正常）：从源码看，
  是 `wvdufs` 到 1.0.9.0 为止都没有登记 RPMB；还没有在实机上直接证实。没有 GPU 加速、声音、传感器和充电管理，
  所以从虚拟磁盘启动算**测试未通过**，等 `wvdufs` 补上以后重测。
- 同日下午，驱动包第七、八版（winvdisks、wvdufs 1.0.10.0）：固定和动态 VHDX 都进到桌面，GPU 画 3D 正常；动态盘用第八版时传感器、
  Wi-Fi 扫描、视频、时钟也正常，麦克风打不开（0x8007045d），扬声器没有证实，所以仍算**测试未通过**。每次回到安卓后 1504 个文件
  校验一致，fsck 没有报错。动态盘用的是还没合并的测试内核 `bde3403bc3`。
- 有快照的动态盘：同一套驱动和内核，进入 Windows 约六分钟后蓝屏 0xA。原因在 winvdisks：它把当时的线程写进自己发出的读请求，
  线程先结束，请求完成时 `EtwpTraceIo` 就读到无效地址。没有快照的盘也可能遇到，要等修好的 winvdisks 再重测。
- 同日换成驱动包第十版（winvdisks、wvdufs 1.0.12.0）、内置 AuxOS `ed2fe80c8b`，Y700 测试机乙：单独一份动态盘、两层快照再从快照新建的盘，都跑完首次配置并正常关机，
  打开的都是选中的那一份；回到安卓后 1504 个文件一致。
- 同一套放到 piano（小米 Pad 8 Pro，24H2 26100.9457）：启动几秒后蓝屏 0x7E，在 Windows 自带的 `qci2c_i!bus_gsi_callback`，由 `qcgpi8750` 报上来的
  总线错误引起；虚拟磁盘挂载正常。要等修好的 `qcgpi8750`。
- 没有测过：没有正常关机的 VHDX 启动；Windows 写入时断电；缩小 userdata 时断电；内核拒绝改分区大小。
- 恢复分区以外的类型只试过一次随机 GUID，那次 Windows 没有进到系统，原因未定。
