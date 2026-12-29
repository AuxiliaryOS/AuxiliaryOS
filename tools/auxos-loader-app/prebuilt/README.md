# prebuilt/

Build inputs kept out of git. Gradle adds `prebuilt/assets/` to the app's
assets, so the APK carries:

```
prebuilt/assets/
  builtin/kernel.zst                 the built-in AuxOS kernel Image, zstd-compressed
  builtin/version.txt                its version, YYYY.MM.DD.r<12-char SHA> of
                                     the AuxOS commit it was built from
  modules/<kmi>/kexec-into-auxos.ko  the kexec module for one GKI generation,
                                     e.g. modules/android15-6.6/kexec-into-auxos.ko
  windows-drivers/                   the signed drivers for Windows disks
prebuilt/jniLibs/arm64-v8a/
  libwintool.so                      wintool, which makes and changes those disks
  libmke2fs.so ...                   the file system tools that native/fs-tools/build.sh makes: mke2fs,
                                     e2fsck, resize2fs, mkfs.f2fs, fsck.f2fs, mkfs.exfat. The app uses
                                     these for partitions and disks, never the ones of Android
```

The drivers and wintool are described in `native/windows/README.md`; without all these the app still
builds and boots AuxOS.

The app unpacks `builtin/kernel.zst` to its own storage on first start (and
again when `version.txt` changes), and picks the module whose `<kmi>` matches
the running kernel (`uname -r` 6.6.56-android15-8-... gives android15-6.6).

Without `builtin/`, the app still builds; it then boots only imported kernels.

## Drivers for the device

Windows disks also get the drivers of the device when the build is told where they are:

```sh
./gradlew assembleDebug -Pauxos.windowsDrivers=/path/to/windows-drivers-auxos-261226
```

or `AUXOS_WINDOWS_DRIVERS` in the environment; several folders have the separator of `PATH` between them.
Each has a folder for every driver, with one INF in it, the certificates in `certificates/`, and
`SHA256SUMS`, which is checked when it is there. `windows-drivers-skip.txt` names the drivers that stay
out, and why. It takes `xz` 5.4 or later, and minutes when the drivers have changed.

The drivers that a virtual disk starts with, `winvdisks` and those with it, can come from a pack of their own,
`auxos.windowsDiskDrivers` or `AUXOS_WINDOWS_DISK_DRIVERS`. They are left out of the other packs then.

The tasks `packWindowsDrivers` and `packWindowsDiskDrivers` make only the compressed files, in
`app/build/generated/`. Put the folders `windows-drivers-extra` and `windows-drivers-disk` of them in one folder and
name that with `auxos.packedDrivers` or `AUXOS_PACKED_DRIVERS`, without the packs themselves: they go into the APK as
they are. Of a driver that is in both, the app takes the one of `windows-drivers-disk`.

These are files of others, and they are not in git. Nobody has said that they may be passed on, so keep
an APK that was built with them to yourself. Without the property the APK has none of them.

- `qcdx` needs an AuxOS that reports the ID of the device, `c77f86b290` or later: else the panel has no settings.
- They are for the Y700 and Piano. Do not start such a disk on Warsaw yet.
- No image has been started with all of them so far. Try it on a disk that may be lost, and stay with the
  device when it charges in that Windows for the first time.

## The other files

To make them:

```sh
zstd -19 --long=27 -o prebuilt/assets/builtin/kernel.zst /path/to/AuxOS/kernel.kern
git -C /path/to/AuxOS log -1 --date=format:%Y.%m.%d --abbrev=12 --format=%cd.r%h \
	> prebuilt/assets/builtin/version.txt
tools/kexec-into-auxos/build-gki.sh /tmp/kia android15-6.6
cp /tmp/kia/kexec-into-auxos.ko prebuilt/assets/modules/android15-6.6/
```
