# Files for the ADSP's sensors

Status: the seventh version. The first step of the fourth was tried once, got no
request, and is withdrawn, see
[below](#the-first-step-and-why-it-is-withdrawn). The fifth has the calls before
`init2`, more methods, what becomes of writes, who the board is, and that the
program does not end a session by itself. New after its review: what is checked
of each call before `init2`, that the vendor's directory is proven before any
attach, how numbers of the DSP are added up, and that nothing attaches twice in
a boot. The seventh has which files of `soc0` have to be there, what is checked
of the vendor's mount, and what has to hold before the first start. Until it is
settled nothing is attached to the sensor domain on any device. Belongs to
[adsp-sensors.md](adsp-sensors.md).

## Why

On an SM8750 tablet under AuxiliaryOS the ADSP's sensor service answers 0.1 s
after it came up, and says that it has no `accel` and no `device_orient`. Its
drivers wait for their configuration, which it reads through FastRPC from
files of the host. Under Android `sscrpcd` serves them, attached to the
ADSP's sensor domain as the user `system`.

What there is on that tablet, by name and size only:

| Directory | Files | Size | Contents |
| --- | --- | --- | --- |
| `/vendor/etc/sensors/config` | 139 | 576 KiB | `*.json`, `json.lst`, for several boards |
| `/vendor/etc/sensors` | `sns_reg_config` | 271 B | where the two others are |
| `/mnt/vendor/persist/sensors/registry/registry` | 351 | 2.9 MiB | the same, taken apart, with calibration |

**The 351 files of persist are neither read nor served, and never written.**
The ADSP finds an empty registry there, as on a new device, builds it from the
JSON files and writes it into the program's memory, uncalibrated. Turning a
tablet needs no calibration. To serve them read only would save the parsing and
bring the calibration, but the ADSP renames and removes files of it at will, so
it would see a mixture of the vendor's registry and its own; that is for a
later design, if a sensor needs its calibration.

## The interface: that of Linux, and no other

No new node, no ioctl of our own. The program does what `sscrpcd` does on
Linux and Android with `/dev/fastrpc-adsp-secure`:

1. `open`.
2. `FASTRPC_IOCTL_INIT_ATTACH_SNS`: the file belongs to the sensor domain.
3. `FASTRPC_IOCTL_INVOKE` three times, to register the default listener:

   | Handle | Method | Scalars | In | Out |
   | --- | --- | --- | --- | --- |
   | 0, remotectl | 0 `open` | `0x00020200` | 23, 256; `adsp_default_listener` and its NUL | handle, error; 256 bytes of text |
   | that handle | 0 `register` | `0x00000000` | nothing | nothing |
   | 0, remotectl | 1 `close` | `0x01010200` | handle, 0 | error; nothing |

4. `FASTRPC_IOCTL_INVOKE` on the static handle 3, the listener, again and
   again.

**The three calls of 3 are checked one by one**, and the next is only sent if all
of it holds:

| Call | The ioctl | Outputs |
| --- | --- | --- |
| `open` | 0 | the error is 0; the handle is above 255, as the lower numbers are those of static handles, 3 of the listener among them |
| `register` | 0 | none |
| `close` | 0 | the error is 0 |

The ioctl's result is an `errno` or a number of the DSP, see
[below](#what-the-program-checks). The outputs are filled with an error and
handle 0 before the call, so an answer that leaves them alone does not pass. The
text of `open` goes into the log, 255 bytes at most, and only what can be printed.

If anything does not hold, `close` included, the program sends nothing more: no
`init2`, no call to take the registration back, no second try. It closes the
file and ends. The kernel then sends `RELEASE` for the domain, and if the DSP
does not confirm that, the bank is given to nobody before the DSP is started
anew. The gate below keeps a second program out for the rest of the boot.

- **Registered twice.** The program registers once in its life, and there is one
  in a boot. What the DSP does with a second registration, after a program that
  ended, is not known. If it refuses one, that is a `register` that failed.
- **Who takes a registration away.** The host has no call for it that we know of.
  Whether `RELEASE` does it, or the end of the domain, or nobody before the DSP
  is started anew, is **not known**, and has to be proven
  [before the first start](#the-first-start-of-dspfilesd).

The DSP does not start calls. A call to the listener returns when the DSP
wants something, and the answer goes along with the next one. So the kernel
has no reverse call to dispatch: for it these are calls like others, with
buffers of the program that it copies in and out. What is in them is for the
program to check, as it is on Linux.

| Call to handle 3 | Method | Scalars | In | Out |
| --- | --- | --- | --- | --- |
| `init2` | 3 | `0x03000000` | nothing | nothing |
| `next2` | 4 | `0x04020200` | A 16 bytes: context, result, length of B, room in D. B: the answer | C 16 bytes: context, handle, scalars, length wanted. D: the request |

These numbers are 32 bit, unsigned but for `result`, little endian. From
Qualcomm's library (github.com/qualcomm/fastrpc, cee3789, BSD-3-Clause). It has
a third call, `get_in_bufs2`, for the rest of a request that is longer than D.
It is not used: D has the length of the longest request that is allowed, and
one that wants more gets an error (below). So a request comes in one piece, and
there is no offset to get wrong.

**Which listener.** Qualcomm's library first tries `adsp_listener1`, the static
handle 7 with `init2` 5 and `next2` 6, and takes handle 3 if the DSP says that it
has no such module. hexagonrpcd knows only handle 3, and users report it working
on this SoC. This program takes handle 3 and has no second way: the requests are
the same, `adsp_listener1` adds nothing that is needed here, and to fall back
after an error would be one more state of the DSP that nobody has seen. If
`init2` fails again with the default listener registered, handle 7 is the next
thing to read about, and not to try by itself.

Who may do this is a matter of the security policy: the node is the only way,
for root and one group, and only the program's domain may open it (below). A program that was
taken over could then call any handle of the sensor domain, which runs with no
more rights towards the host than its IOMMU context gives; that is why the
context matters.

## What the kernel lacks

Each is a change of its own, with its own review and tests, and useful without
this service. They come first, in this order.

1. **A call that waits must not hold up others.** `fastrpc_invoke()` holds the
   channel's `tx_lock` until the answer is there, so one `next2` would stop
   all users of the ADSP. The lock is to be held for the sending only.
2. **No end after 10 s.** The time limit is right for calls of the kernel and
   wrong for this one. As in Linux a call of a program waits until it is
   answered, and a signal ends the wait.
   - The states of a context: *sent*, *answered*, *abandoned*. A signal,
     `close` or the end of the channel turns *sent* into *abandoned* under the
     channel's lock. The answer turns *sent* into *answered*, and frees an
     *abandoned* one. No other changes exist, so either of the two sees it.
   - An abandoned context keeps its buffers mapped, as the DSP may write to
     them. It ends with the late answer, or when the domain is released and
     the DSP confirms that, or with the restart of the DSP. Its id is not used
     again before. A file has 8 at most; the next call fails with `EBUSY`.
   - A late answer reaches no program: its buffers are gone from there.
3. **Calls without buffers.** `init2` has none and is refused now.
4. **A session of its own for each file.** The device tree has a
   `qcom,fastrpc-compute-cb` node for each context bank of a DSP. Two numbers of
   it must not be mixed up:

   - `reg` is the *session ID*, 3 to 8 for the ADSP of an SM8750. It goes into
     the addresses the DSP gets, above bit 32, or above 56 on the SoCs whose
     compatible says so.
   - `iommus` has the *streams*, `0x1003` with mask `0x80` and `0x1043` with
     `0x20` for session 3. The IOMMU sees these; which one the DSP uses follows
     from the session ID in the address, by its hardware.

   All files of a channel shared the first bank, and no address had a session
   ID. Now each file gets a bank which no other file has, out of those below
   the node of this channel, or `EBUSY`. All streams of its `iommus` lead to one
   page table, which has the buffers of this file and nothing else, and every
   address sent is that of the table plus the session ID. Behind an IOMMU no
   memory changes its owner, so there is no VMID: `qcom,vmids` of the ADSP is for
   the heap of its audio domain, and has nothing to do with this.

   Which bank it is depends on the domain. The device tree of a vendor says in
   `pd-type` what each is for: 1 root, 2 audio, 3 sensors, 5 OIS, 7 users'
   domains, as in Qualcomm's public `fastrpc_common.h`; on an SM8750 session 4
   is that of the sensors. Mainline has no `pd-type`. So a file gets its bank
   with the first call, or with the attach: for the sensors one of type 3, or
   without a type, and no other; for the root domain one of type 1, without a
   type, or 7, in this order. `qcom,nsessions`, by which several files would
   share one, is not followed.

   **The lease.** A file keeps its bank until it is closed *and* the last of its
   contexts is gone, the abandoned ones included: the bank, its streams and
   what is mapped there stay as they are until the DSP answered or is started
   anew. If the DSP did not confirm that it released the domain, or that it
   attached, nobody gets that bank again before it is started anew. Another
   bank comes in the place of the first only if the file is not attached and
   has no context. After an `INIT_ATTACH_SNS` that failed the file is not
   attached, and every call to a handle of the domain fails with `EPERM`.
5. **No sensors without it.** `INIT_ATTACH_SNS` fails before anything is sent to
   the DSP. This is a rule of AuxiliaryOS; Linux has no such check.

   | The file's bank | Result |
   | --- | --- |
   | none, or the IOMMU is off | `ENODEV` |
   | attached, but with the addresses unchanged (`iommu_device_dma_direct()`) | `ENODEV` |
   | `reg` missing | `ENODEV` |
   | a stream that is of no `compute-cb`, or of one for another DSP or no named one | `ENODEV` |
   | no bank for the sensors, or for anything | `ENODEV` |
   | there is one, which another file has | `EBUSY` |
   | right, but the node is not the secure one | `EACCES` |
   | right | the domain is attached |

   One case is let through without an IOMMU: the sensor DSP (`sdsp`) of older
   SoCs has none, and a memory of its own, assigned to it by `qcom,vmids`. That
   is not the ADSP, and not this service. `INIT_ATTACH`, the root domain, stays
   as it is, with or without an IOMMU, for the users it has.
6. **A label for the secure node of the ADSP.** All FastRPC nodes are
   `fastrpc_device_t` now, which the policy does not tell from other devices.
   This one gets `fastrpc_adsp_secure_device_t`. Only the program's `dspfiles_t`
   and `kernel_t` may open it, and a `neverallow` says so: not root's
   `sysadm_t` either, nor `init_t`, which starts the program.
7. **A group for it.** The kernel makes secure nodes with `0:0` and `0600`. This
   one is made with `0:DEVICE_GID_FASTRPC_SENSORS` and `0660`, a fixed number in
   `device-groups.h` like the group of the other nodes, which is the group of
   the program's account and of no other. All other secure nodes stay `0600`.

8. **Who the board is.** 133 of the 139 JSON files say for which `soc_id` and
   `hw_platform` they are, `639` and `QRD` on the tablet above. hexagonrpcd
   serves the ADSP `/sys/devices/soc0` for that. The kernel has both from SMEM
   and gave them to no program. The directory has the names that a vendor's
   kernel uses, of which six are served: `soc_id`, `hw_platform`,
   `platform_subtype`, `platform_subtype_id`, `platform_version`, `revision`.
   They say nothing about the owner; there is no file with the serial number. A
   label of its own, `sysfs_soc_t`, lets the program read them.

   esysmgr does not hand over this directory: it wants a file system that is
   mounted read only, which sysfs is not. The program opens the six files by
   their names before the attach, reads each into its memory and closes it. It
   may search `/sys` and the directories on the way, but list none.

   | File | What the firmware must tell | For the service |
   | --- | --- | --- |
   | `soc_id` | any layout | required: the JSON files name it |
   | `hw_platform` | layout 3 or later, a number with a known name | required: they name it too |
   | `platform_version` | layout 4 or later | wanted |
   | `platform_subtype_id` | layout 6 or later | wanted |
   | `platform_subtype` | the same, and a name for the number | wanted |
   | `revision` | any layout | wanted |

   Without a required one nothing is attached: the ADSP could not tell which
   files are its own. A wanted one that is missing is `ENOENT` for the ADSP, as
   on a vendor's kernel that lacks it, and the log says so. What the ADSP does
   then is not known, so **the first start needs all six**. Of a layout later than
   23, the last known one, the kernel gives `soc_id` and `revision` of the six
   alone. That is without `hw_platform`, so there is no service before such a
   layout has been read.

What this does not promise: that signed code of the vendor on the ADSP has no
other way to memory. The ADSP boots with memory of its own, given by the
hypervisor or the secure world; nothing here widens or narrows that.

## What esysmgr lacks

A key for services, of trusted units only, as `security.domain` is:

    directories:
      - {name: config, path: /mnt/vendor/etc/sensors/config, from: vendor}
      - {name: sensors, path: /mnt/vendor/etc/sensors, from: vendor}

- Four at most; a name is `[a-z0-9][a-z0-9-]{0,30}`, used once in a unit.
- The service's process opens the path itself after `fork`, as root, before it
  gets its user and execs: from `/`, each component with
  `O_PATH|O_DIRECTORY|O_NOFOLLOW`, then the last one anew for reading.
  `fstatfs` has to say that it is mounted read only, or the start fails, which
  is told as any other failure to exec. The manager touches none of these file
  systems, as it would stop with a storage that does.
- They follow the listening sockets, `ESYSMGR_DIR_FDS=n` with
  `ESYSMGR_DIR_FD_START`, and `ESYSMGR_DIR_NAMES=config:sensors` in the order
  of the unit; one that does not exist is `-` there and has no descriptor.
  They are opened `CLOEXEC` and lose it only in their final places.
- Nothing else is inherited: 0 to 2, the sockets, the startup descriptor, and
  that of the heartbeat if the unit has one. This one has neither sockets nor a
  heartbeat. The descriptors of the way to a directory are closed before the
  exec, so they do not count for the program.

Not a helper which opens them: it would be one more program with rights, and
the check of what it gives out would be the same.

**That the directory is the vendor's** is a condition for the first attach. The
label below is that of `etc/sensors` in any EROFS file system, and read only is
any of them, so neither proves it. Four things together do:

1. The kernel maps the logical partitions of one `super`. If the boot arguments
   name the storage booted from, it is the one there, and no other. If they name
   none, it is the only one on storage that is built in, a UFS or a soldered eMMC,
   as the board needs its firmware from there; that of a disk that is plugged in is
   never mapped then, and with two built in none is.
2. The kernel links `/dev/block/by-slot/vendor` to the device of `vendor` with the
   suffix of the slot. This is what is trusted, so the boot arguments have to name
   the storage and the slot. Without either there is no link, also where 1 has
   mapped something: `_a` is not guessed. Nor is a name enough: a device has a mark
   if the kernel itself mapped it in 1, with the number of the `super` it is from,
   and that one has to be on the controller booted from. What a program maps by
   `/dev/mapper/control` never has the mark, whatever it is called.
3. The unit `android-vendor` mounts this link at `/mnt/vendor`, with `ro`,
   `nosuid`, `nodev` and `noexec`, for a service that requires it. If something
   else is mounted there it fails, and mounts nothing over it.
4. With `from: vendor` in its entry, three things have to hold for the opened
   directory, or the start fails. Its device, by `fstat` on the descriptor that is
   handed over, is the one behind the link of 2. Its mount has the four options of
   3, by `fstatfs` on the same descriptor; the unit may have found a mount that is
   not its own. And each mount of that device on the way to the path is one of the
   whole file system, by the root in `/proc/self/mountinfo`: with a folder of it
   bound there, another part of `vendor` would pass for `etc/sensors`.

The program checks that it got both directories, and that they are on one device.
**Before all four are reviewed and in the image, no image has a program that can
attach.**

What is trusted here is the storage booted from, and no more: **the contents are
not verified.** Nothing checks the partition against the vbmeta of Android, so who
could write to that storage before can have changed the files. Nor does it hold
against root without a limit, which may make devices and links of its own; such a
process needs no help of a DSP.

## Who serves

A process of its own, `dspfilesd`.

- An account of its own, `dspfiles`, whose group is that of the node, and in no
  other. No capability, no new privileges, limits of 1 process, 32 descriptors,
  with those that esysmgr gives it, and 16 MiB of memory.
- `dspfiles_exec_t`, and a domain `dspfiles_t` that is not in
  `service_domain`: that attribute has files, processes, `/proc` and the bus,
  and nothing of it is needed. The whole of its policy is in
  `data/security/policy/85-dspfiles.te`:

  - It is entered from `init_t` alone, by `dspfiles_exec_t`.
  - It opens four kinds of files: its program, the libraries of the image
    (`lib_t`), `vendor_sensor_config_t`, and to read `sysfs_soc_t`, which is
    to be added. To get to the libraries it may walk through directories, but
    not list any.
  - It opens one device, the node, and uses what it is started with: the null
    device, the stream to the log, the pipes to esysmgr.
  - `neverallow` says that it opens no other file and no other device, writes to
    no file, makes no process, runs no other program, and has no socket of its
    own and no call on the bus.

  `vendor_sensor_config_t` is `etc/sensors` of an EROFS file system, with all
  that is in it, by the path in that file system. So a program that was taken
  over can read the vendor's settings for the sensors, listed or not: 139 files
  in `config` and a handful next to it on the tablet above, the same on every
  one, with no secret. A vendor partition with another file system has no such
  label, and there the program gets nothing to read.
- Its unit is in the kernel's own file system or in no image. `security.domain` is
  for trusted units, and one in another directory, as that of the initramfs for
  tests, makes esysmgr refuse every reload. A test loads the units of the image and
  reloads, so that this shows.
- Its unit has `restart: none` and `once-per-boot`, and nothing starts it. When
  it has worked, a change of its own lets it start on a board whose vendor
  partition has the directory.
- **One attach in a boot, whatever happens.** What the domain does when its host
  goes and another comes is not known. So nobody attaches again in this boot

  - when the program died, by a signal, a limit or a mistake: the kernel closes
    its file as [above](#the-interface-that-of-linux-and-no-other), and the gate
    refuses the next start;
  - when the ADSP was started anew: the call that waits ends with an error, the
    program ends, and its file cannot attach to the new channel;
  - when the ADSP crashed and its recovery is off: it stays down, which is the
    same for the program.

  The sensors are gone until the next boot then, and the log says which of these
  it was.

## What the program checks

It has one state at a time:

    READY -attach-> ATTACHED -open, register, close-> LISTENED -init2-> IDLE
    IDLE -next2 returns-> ASKED -answer is ready-> IDLE
    a signal, an error of the ioctl, a context of 0 -> CLOSED, the end

**It does not end a session by itself.** A domain whose host is gone waits for
an answer that never comes, which is worse for it than an error. So a request
that is not well formed, or beyond a limit, is answered with an error like one
that is refused, and nothing of it is used: back to IDLE. The end is only for
what cannot be answered. All that can fail in the program's own hands comes
before the attach, in READY: the memory, the two directories, the list of names,
who the board is, and opening each file that is served and reading its first
bytes. If any of it fails nothing is attached.

`next2` in IDLE carries the answer of the last request, or context 0 and
result 0 the first time. The program answers each request before it asks for the
next, so one context is open at most, and it is the one answered next. The DSP
may use its number again after that, as it does on Linux; nothing is kept
about older ones, so none can be mixed up with them.

Of C and D, in this order, before anything of it is used:

1. The context is not 0.
2. The length wanted is not more than the room, which is 260 KiB: 256 KiB of a
   file, and what is around it.
3. The scalars have no handles and no attributes, and are one of the rows
   below for the handle: 0, or 1, which is what `open` gives for `apps_std`.
4. D is a row: for each input a 32 bit length, and if it is not 0 the bytes
   from the next multiple of 8 on; then the lengths of the outputs. Each sum is
   checked for a wrap and against the length wanted before it is used. The
   bytes skipped are not looked at. Nothing may follow.
5. The first input is exactly as long as the row says, and each length in it
   is the length of its buffer. A string has 1 to 256 bytes, the last one NUL
   and no other. The outputs are exactly as long as the row says.

The first is `CLOSED`. Each other step that fails gets `AEE_EBADPARM`, but for
scalars that are well formed and not in the table: those get "unsupported", and
their number one line in the log. A request that is refused changes no table, no
position and no file, and its answer is made anew from zero.

**Numbers of the DSP are added up in 64 bit, signed**, and compared with the
limits before one of them becomes a size, is rounded up to a block or is stored:

- `fseek`: from is 0, 1 or 2; the offset plus 0, the position or the length is
  between 0 and the length. If not it is `EINVAL`, and the position stays.
- `ftrunc`: a length below 0 is `EINVAL`, one above 256 KiB `ENOSPC`.
- `fread`: b above 64 KiB is a request that is too long; the end is that of the
  file, by what is left of it, not by a sum.
- `fwrite`: the position plus n(data) above 256 KiB is `ENOSPC`. The blocks that
  it needs beyond those of the file are counted first, and if there are not as
  many free it is `ENOSPC` as well. Only then the first byte is copied.

`FILE` and `DIR` are numbers from 1 to 16, given out by the program and looked
up in a table; one that is closed is not given out again before all others
were. `n(x)` is the length of buffer x with its NUL. "i" is 32 bit signed; what
has no other width in the table is 32 bit unsigned. 64 bit are the length of a
file and `DIR`, whose upper half must be 0.

| Handle, method | Scalars | First input | Others | First output | Others |
| --- | --- | --- | --- | --- | --- |
| 0, 0 `open` | `0x00020200` | n(name), room e | name | handle i, error i | e, 1024 at most |
| 0, 1 `close` | `0x01010200` | handle i, room e | | error i | e |
| 1, 0 `fopen` | `0x00030100` | n(name), n(mode) | name, mode | FILE | |
| 1, 2 `fflush` | `0x02010000` | FILE | | | |
| 1, 3 `fclose` | `0x03010000` | FILE | | | |
| 1, 4 `fread` | `0x04010200` | FILE, room b | | read i, end i | b, 64 KiB at most |
| 1, 5 `fwrite` | `0x05020100` | FILE, n(data) | data, 256 KiB at most | written i, end i | |
| 1, 8 `ftell` | `0x08010100` | FILE | | position i | |
| 1, 9 `fseek` | `0x09010000` | FILE, offset i, from 0 to 2 | | | |
| 1, 10 `flen` | `0x0a010100` | FILE | | length, 64 bit | |
| 1, 11 `rewind` | `0x0b010000` | FILE | | | |
| 1, 12 `feof` | `0x0c010100` | FILE | | end i | |
| 1, 13 `ferror` | `0x0d010100` | FILE | | 0 | |
| 1, 16 `getenv` | `0x10020200` | n(name), room v | name | wanted i | v, 1024 at most |
| 1, 19 `fopen_with_env` | `0x13050100` | n(variable), n(separator), n(name), n(mode) | these four | FILE | |
| 1, 22 `fileExists` | `0x16020100` | n(name) | name | 1 byte, 0 or 1 | |
| 1, 23 `fsync` | `0x17010000` | FILE | | | |
| 1, 24 `fremove` | `0x18020000` | n(name) | name | | |
| 1, 26 `opendir` | `0x1a020100` | n(name) | name | DIR, 64 bit | |
| 1, 27 `closedir` | `0x1b010000` | DIR, 64 bit | | | |
| 1, 28 `readdir` | `0x1c010100` | DIR, 64 bit | | 4 bytes, name of 255 and 1 byte, end i | |
| 1, 29 `mkdir` | `0x1d020000` | n(name), mode | name | | |
| 1, 31 `stat` | `0x1f020100` | 31, n(name) | name | 96 bytes | |
| 1, 31 `ftrunc` | `0x1f010000` | 32, FILE, length i | | | |
| 1, 31 `frename` | `0x1f030000` | 33, n(old), n(new) | old, new | | |

Method 31 in the scalars means that the number is the first word of the first
input. Each row is to be held against Qualcomm's `apps_std_skel.c` once more
when it is written, the new ones above all.

**34 `fopen_fd` and 36 `fopen_with_env_fd` are "unsupported"**, and with them 35,
which closes what they gave. They hand the DSP a buffer with the whole file,
mapped into its domain, which this program is not to do. An ADSP of this age may
ask for them first. That it takes 0 or 19 after the refusal, as it has to with an
older host, is an assumption; the log of the first start will show it.

The name of `open` (0, 0) is that of a service, not of a file: it is `apps_std`,
all 9 bytes with the NUL, or the result is `AEE_EUNABLETOLOAD`.

**No name is put together out of parts.** `fopen_with_env` is how hexagonrpcd's
users see files being opened, so it is served, but as `fopen`: the variable and
the separator are checked as strings and then not used. A name that does not
begin with `/` would be one to look for, and is `ENOENT`. `getenv` is `ENOENT`
for all names, without a look at the program's environment.

An answer B is the outputs: for each its length, and the bytes from the next
multiple of 8. With an error it is empty. Room that is not used is zero.

**Results.** `result` in A is a 32 bit number, never negative and never with an
offset. That is what Qualcomm's library sends: its `AEEStdErr.h` has
`AEE_EOFFSET` as 0x80000400 when it is built for the DSP and as 0 when it is
built for the host, and `listener_android.c` hands on what the method gave,
which is `errno` for files. So both kinds of numbers are sent as they are:

| `result` | Kind | When |
| --- | --- | --- |
| 0 | | done |
| `0x2` ENOENT | `errno` | a name that is not served; any `getenv` |
| `0x5` EIO | `errno` | reading failed |
| `0x9` EBADF | `errno` | a `FILE` or `DIR` that is not open, or not for this |
| `0x16` EINVAL | `errno` | a mode that is none, a position outside of the file |
| `0x18` EMFILE | `errno` | all 16 numbers are in use |
| `0x1c` ENOSPC | `errno` | a limit of what is written |
| `0x1e` EROFS | `errno` | anything but reading, outside of the registry |
| `0x6` AEE_EUNABLETOLOAD | AEE | `open` of a service but `apps_std` |
| `0xe` AEE_EBADPARM | AEE | a request that is not well formed, or too long |
| `0x14` AEE_EUNSUPPORTED | AEE | a method that is not in the table |

No other number is ever sent, whatever else the host's `errno` says: that is
`0x5`. With any result but 0, B is empty, so also `open` has no handle and no
error in its outputs then; with 0 its error is 0 and its handle 1.

The other way, `init2` and `next2` give the DSP's own numbers, with the offset, as
the result of the ioctl, which is negative then but no `errno`. An `errno` is the
kernel's. The two are logged as what they are, the DSP's in hexadecimal. Every
one but 0 is the end.

## What is served

A name is looked at as bytes, with its length:

1. If it begins with a prefix out of a constant list, the longest that fits, that
   is taken off, and says which directory it is. What is left has only
   `[A-Za-z0-9_.-]`, so no `/`, and is not `.` or `..`. Nothing is cut, made lower
   case or otherwise put right.

   | Prefix | Also as | What it is |
   | --- | --- | --- |
   | `/vendor/etc/sensors/config/` | `/system/vendor/…` | the vendor's directory, read only |
   | `/vendor/etc/sensors/` | `/system/vendor/…` | `sns_reg_config` alone, read only |
   | `/mnt/vendor/persist/sensors/registry/registry/` | `/persist/…` | memory: the registry |
   | `/mnt/vendor/persist/sensors/registry/` | `/persist/…` | memory: `sns_reg_version`, `parsed_file_list.csv` and the like |
   | `/mnt/vendor/persist/sensors/` | `/persist/…` | memory: `cam_registry_dump.txt` and the like |
   | `/sys/devices/soc0/` | | the six names of who the board is |

   `opendir`, `stat`, `fileExists` and `mkdir` take these also without the last
   `/`. `mkdir` of one in memory is done already, with 0.
2. Of the vendor's it is `sns_reg_config`, or `json.lst` or a `*.json` which the
   directory had at the start: that list is read once, 256 names at most.
3. These are opened with `openat(dir, name,
   O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC)`, and `fstat` on that descriptor has
   to say: a regular file, 1 byte to 256 KiB, on the file system of the
   directory. What is checked is what is read. An empty one is what the reports
   of the assertion are about, so with one in the list nothing is attached.

Everything else does not exist, the files that Android has in persist included.

**The files of other boards are served too.** The program does not choose by
`soc_id` and `hw_platform`, though it knows both. The vendor gives the ADSP the
whole directory and leaves the choice to it, by what the files say and the six
names above tell. How the ADSP takes it when a file of that directory does not
exist is not known. Files without contents made it fail an assertion, by the
reports below, so to leave some out could bring about what it should prevent.
Little is gained either: they are the vendor's own files, the same on every
tablet, and the ADSP's code that chooses is the vendor's as well.

## What becomes of writes

The registry is the ADSP's own, and it writes it when it finds none. It gets
that in the memory of the program, and nowhere else: no file is written, no
right to write one is added, and `neverallow` stays as it is.

- **What is there** is a table of files, each a directory of the three, a name
  and its bytes. It is empty at the start. What the ADSP wrote it reads back, by
  `fread`, `flen`, `stat`, `readdir` and `fileExists`, at once and until the
  program ends. Then it is gone, so each boot builds it anew.
- **Modes** are `r`, `w` or `a`, each with a `b` and a `+` once at most, as for
  `fopen()`, which Android's library hands them to. `w` makes the file empty or
  makes a new one, `a` writes at the end, `r` wants one that is there. A user of
  hexagonrpcd reports the loss of sensors with a `w` that empties; Android's does
  empty. So the program logs a file that is shorter when it is closed than it
  was before a `w`.
- `ftrunc` makes a file shorter or longer, with zeros. `fseek` goes no further
  than its end.
- `frename` puts the new name in the place of the old one, and what had that
  name is gone, in one step, as nothing else runs. Both have to be in memory.
- `fremove` takes the name away. A file that is still open under a number lives
  on until it is closed, without a name, as on Linux.
- `fflush` and `fsync` have nothing to do.
- **Limits**: 1024 files, 256 KiB in one, 6 MiB in all, with the nameless ones.
  A second tablet of the model has 311 files in it, with 118 KiB. A write that
  goes over a limit writes nothing and is `ENOSPC`; what was there stays.
- The memory comes in one piece at the start, so that no write fails for want
  of it. A file has blocks of 4 KiB out of 1536, and a table which blocks.

Nothing of it is given to anybody but the ADSP: there is no file, no name on the
bus, no dump. The log has names and sizes, never contents.

## Limits

Of the program; there is one, with one thread, so no queue but the one request
the DSP has open.

| | Most | Beyond it |
| --- | --- | --- |
| Memory for requests and answers | buffers of 260 and 68 KiB, allocated at the start | `AEE_EBADPARM` |
| Memory for the list of names | 256 names, each of 255 bytes and its NUL as in a request: 64 KiB | not attached |
| Memory for what is written | 6 MiB, and the table of 1024 files | `ENOSPC` |
| Descriptors | 3 standard, startup, 2 directories, the node, 16 files: 23 of the 32. Before the attach, one more at a time for what is read then. No sockets, no heartbeat | EMFILE for the DSP |
| Requests | 50000 at once, and 200 more for each second | the program waits before its next `next2`, so the DSP does |
| Lines in the log | 64 names, 16 refusals, 8 numbers of methods, the reason of the end | counted, and told at the end |

There is no limit to a session as a whole, as its end would be the harm that it
should prevent: the rate bounds what the ADSP can cost. The unit has no
heartbeat for the same reason.

In the kernel it is a file like others: 8 contexts, and 16 MiB in one call at
most, of which it uses 2 and 328 KiB.

## The first step, and why it is withdrawn

It was to give out nothing: a program `dspfiles-probe`, started by hand once in
a boot, that granted `open` of `apps_std`, answered every name with `ENOENT`
and noted what was asked for. It ran once, on 2026-12-27, on the tablet above:

- The attach succeeded. `init2` failed with 0x8000040E, `AEE_EBADPARM` of the
  DSP. The program ended 10 ms after its start; no request came.
- The ADSP and the CDSP kept running and lost no service. Android's hash of
  the 356 files of persist was the same before and after.
- 50 s later the tablet restarted into Android. The last thing in the log is
  that the service of the Wi-Fi chip went. The cause is not known, so it may
  have to do with the attach.

**Why `init2` failed** is not proven. The numbers are those of Qualcomm's stub,
and what goes to the DSP is the same as from Linux. But
[hexagonrpcd](https://github.com/linux-msm/hexagonrpc), which does this on
Linux, makes three calls between the attach and `init2` that are missing here:
`open` of `adsp_default_listener` by remotectl, handle 0; `register`, method 0
of the handle that gives; `close` of it.

**Why it is not done again**, with these calls added: there are reports that the
sensor domain does not bear a refusal. They are of users, in
[issue 29 of hexagonrpc](https://github.com/linux-msm/hexagonrpc/issues/29), and
not confirmed by its maintainers or by us:

- On the same model of tablet, with configuration files of 0 bytes, the domain
  failed an assertion in `sns_registry` at every attach. The whole SoC was reset
  some ms after the recovery of the ADSP began. With the vendor's files there
  was no assertion, without support for writing yet.
- On an X1P42100 a registry that could not be written was enough for the
  assertion, and the ADSP restarted.

So the domain gets the vendor's files from its first request on, or nothing is
attached to it. The gate, the key `once-per-boot` of esysmgr's trusted units,
stays: before esysmgr forks for such a unit it creates
`/run/esysmgr/once/<unit>` with `O_CREAT|O_EXCL|O_NOFOLLOW` in a directory that
only it may write, and does not start the unit if that fails. Nobody removes
the file, and `/run` is memory, so there is one start in a boot.

## The first start of dspfilesd

It may take the whole device down. **Each of these has to hold before it, and one
that does not is no start.** None is waived by the others.

- This design and the program have passed their reviews, and `from: vendor` is
  written and in the image.
- **It is proven that the DSP's side of the registration goes when the service
  ends**, however it ends: by itself, killed, or with a `RELEASE` that the DSP did
  not confirm. If it stayed, the DSP would send its next request to a program that
  is gone, or to the memory of another. As proof count the source or the manual of
  what runs on the DSP, or a trace of the vendor's own service on the same firmware
  ending and starting anew, with the sensors working after it. That our kernel
  sent a `RELEASE` and got an answer is not one, nor is what a domain does that is
  made for one program: the sensor domain is there before it and stays after it.
  **There is no such proof yet.**
- **The recovery of the ADSP is off, and that is written down.** AuxiliaryOS does
  not recover a crashed ADSP by itself: it stays `crashed` until something writes
  `enabled` or `recover` to `recovery` of its remoteproc, and no program of ours
  does. The reports have the reset some ms after a recovery began. So the script
  writes `disabled`, reads it back, and notes both with the image's version; that
  no service of that image writes the files of a remoteproc is looked up again;
  and nobody does by hand during the run.
- The state before is known and noted: both remoteprocs `running`, no crash of
  either in the log, no other user of the sensor domain, `dspfilesd` not started in
  this boot, and all six files of `soc0` there.
- The user agreed to the device, by name, for this start. It has come back to
  Android by itself after a hard reset before; the tablet that is free for this has
  not. The one kept for apps and the one that does not charge are out.
- The user has said whether they restarted the tablet 50 s after the first
  step, or the cause was found otherwise.
- A run in the same image without the start shows that what watches works.

Watched from 10 s before to 5 minutes after, by a script in a root shell: the
servers on QRTR, each domain of the ADSP having one, the state of both
remoteprocs, the IOMMU's faults, the battery's readings, Wi-Fi. No charger but
the USB of the host that watches, and nothing plays. Android's hash of persist
is taken before and after. Of the program it is written down what each of the
three calls before `init2` gave, with its outputs. If it ends by itself, also
whether the DSP confirmed the `RELEASE`, and whether the domain still has its
servers on QRTR after that, which has to agree with the proof above.

It is good if `accel` is found, nothing watched has changed, and the hash is the
same. On anything else the logs are saved, the program is **not** stopped if the
ADSP still runs, as that would be one more thing that is not known, and the
device is started anew in the ordinary way. It is reported and not tried again
before it is understood.

## Tests

- Kernel, with a fake transport: two calls at a time, one of which waits; a
  signal, `close`, and the end of the channel during a wait, each before, with
  and after the answer; an abandoned context's id and buffers; the ninth. The
  session ID in the address for both positions; a bank for each file, that no
  two share one, and none left; each row of the table for attaching, and that
  nothing was sent to the DSP for those that fail.
- esysmgr: a component that is a symbolic link, a mount that can be written, a
  directory that is not there, order and names, what a child of another unit
  inherits, the key in a unit that is not trusted. With `from: vendor`: another
  device, a mount without `noexec`, a folder of the partition bound to the path.
- Program, with requests from a file: each row of the table right, and with
  each length one more and one less; sums that wrap; bytes after the end; 0, 2
  and 257 bytes of a string; a context that is 0, and one used again after its
  answer; one byte more wanted than there is room; numbers of files closed, open
  twice, 17; every limit; every row of the results as the bytes sent, and an
  `errno` that is not in it. After each that is refused the next one works; only
  a context of 0 and an error of the ioctl end it.
- The start: each of the three calls before `init2` failing by an `errno`, by a
  number of the DSP and by its error, outputs that were left alone, a handle of 0,
  3 and 255: nothing more is sent and the file is closed. An empty JSON file, a
  directory that is missing or on another device, no `soc_id`, no `hw_platform`:
  the node is not even opened. Each of the other four of `soc0` missing alone: the
  ADSP gets `ENOENT` for that one and the rest works.
- Numbers: `fseek` and `ftrunc` with the least and the greatest of 32 bit, -1, the
  limit and one more, from each of the three places; a write that ends at a block,
  at 256 KiB and at 6 MiB, and one byte beyond. After each that is refused the
  position, the length and the count of free blocks are as before.
- For long: 100000 requests in a row that are refused, of each kind; the lines in
  the log stay below their limit, no number and no block is lost, and a right one
  after them works. All 16 numbers in use at once, with the descriptors counted.
- Writes: each mode on a file that is there and one that is not; what was
  written read back by each method that can; `w` on one that is open twice; a
  rename onto a name that is there, onto itself, out of the memory and into it;
  a file removed while it is open; the file, the byte and the block after the
  last; nothing lost of what was there when a write is `ENOSPC`.
- Names: empty, 255 and 256 bytes, NUL inside, `/` first, last and twice, `.`,
  `..`, another case, a symbolic link, a FIFO, a directory, too large, one
  that is replaced between the list and the open; each prefix alone, without its
  last `/`, and with one character less. `fopen_with_env` gives the same as
  `fopen` whatever its variable and separator are, and `ENOENT` for a name without
  a `/` in front; `getenv` is `ENOENT`, also for a variable that the program has.
  After each of these the next request works.
- Policy: that what is written above works, the loader included, that each
  `neverallow` holds, and that no other domain and no other group opens the
  node.
- Gate: a second start after each way the first one can end; a link in the place
  of its file or directory; two starts at a time.

## Order

1. The first seven changes of the kernel. 2. The two keys of esysmgr. 3. Account,
types and policy. 4. The kernel's `soc0` and its label. 5. The four parts of `from:
vendor`. These are written; 5 waits for its review. 6. The program with its unit,
in no image but one made for it, and not before 5. 7. The first start. Each is
reviewed by itself, and 7 needs a word of its own.
