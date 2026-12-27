# Files for the ADSP's sensors

Status: the fourth version passed its security review; what that asked for is in
here. Being written in the order at the end. No program is started before its
own review. Belongs to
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

**The 351 files of persist are neither read nor served.** The ADSP is told
that they do not exist, and may build its registry from the JSON files,
uncalibrated. Turning a tablet needs no calibration.

## The interface: that of Linux, and no other

No new node, no ioctl of our own. The program does what `sscrpcd` does on
Linux and Android with `/dev/fastrpc-adsp-secure`:

1. `open`.
2. `FASTRPC_IOCTL_INIT_ATTACH_SNS`: the file belongs to the sensor domain.
3. `FASTRPC_IOCTL_INVOKE` on the static handle 3, the listener, again and
   again.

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
one that wants more is the end (below). So a request comes in one piece, and
there is no offset to get wrong.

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
   `fastrpc_device_t` now. This one gets `fastrpc_adsp_secure_device_t`. Until
   the program is there, only `kernel_t`, `init_t` and `sysadm_t` may open it,
   and a `neverallow` says so. The commit with the program adds `dspfiles_t` to
   both, and takes `init_t` and `sysadm_t` out. Without that the group is of no
   use to the program.
7. **A group for it.** The kernel makes secure nodes with `0:0` and `0600`. This
   one is made with `0:DEVICE_GID_FASTRPC_SENSORS` and `0660`, a fixed number in
   `device-groups.h` like the group of the other nodes, which is the group of
   the program's account and of no other. All other secure nodes stay `0600`.

What this does not promise: that signed code of the vendor on the ADSP has no
other way to memory. The ADSP boots with memory of its own, given by the
hypervisor or the secure world; nothing here widens or narrows that.

## What esysmgr lacks

A key for services, of trusted units only, as `security.domain` is:

    directories:
      - {name: config, path: /mnt/vendor/etc/sensors/config}
      - {name: sensors, path: /mnt/vendor/etc/sensors}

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
- Nothing else is inherited: 0 to 2, the sockets, the startup and heartbeat
  descriptors as today.

Not a helper which opens them: it would be one more program with rights, and
the check of what it gives out would be the same.

## Who serves

A process of its own, `dspfilesd`.

- An account of its own, `dspfiles`, whose group is that of the node, and in no
  other. No capability, no new privileges, limits of 1 process, 32 descriptors,
  with those that esysmgr gives it, and 8 MiB of memory.
- `dspfiles_exec_t`, and a domain `dspfiles_t` that is not in
  `service_domain`: that attribute has files, processes, `/proc`, the bus and
  the log socket, and nothing of it is needed. The whole of its policy:

      allow kernel_t/esysmgr_t -> dspfiles_t by dspfiles_exec_t
      allow dspfiles_t { dspfiles_exec_t lib_t ld_so_t }:file { open read getattr map execute }
      allow dspfiles_t fastrpc_adsp_secure_device_t:chr_file { open read write ioctl }
      allow dspfiles_t vendor_sensor_config_t:dir { read search getattr }
      allow dspfiles_t vendor_sensor_config_t:file { open read getattr }
      allow dspfiles_t esysmgr_t:fd use, esysmgr_t:fifo_file { write }
      neverallow { domain -dspfiles_t } fastrpc_adsp_secure_device_t:chr_file open
      neverallow dspfiles_t *:{ socket_class_set ipcbus_method process(fork) }
      neverallow dspfiles_t { file_type -vendor_sensor_config_t -dspfiles_exec_t
                              -lib_t -ld_so_t }:file open
      neverallow dspfiles_t *:file { write append create unlink execute_no_trans }

  The names of the first three lines are to be those of the policy as it is;
  what the loader opens is the program and the C library, no more.
  `vendor_sensor_config_t` is a type of its own, by path on the read-only vendor
  mount: the directory `etc/sensors`, the file `sns_reg_config` in it, and
  `config` with what is in it. Nothing else has that type. So a program that
  was taken over can read those 140 files, listed or not, and no other: they
  are the vendor's settings, the same on every tablet, with no secret.
- Its unit starts it when the sensor service appears on a board whose vendor
  partition has the directory. No more than three starts in a boot, which
  esysmgr counts; and see the first step below.

## What the program checks

It has one state at a time:

    ATTACHED -init2-> IDLE -next2 returns-> ASKED -answer is ready-> IDLE
    a request that is not well formed, a limit, a signal, an error of the
    ioctl -> CLOSED, the end of the program

A request that is well formed and refused, with any result of the table below
but 0, is an answer like others: back to IDLE.

`next2` in IDLE carries the answer of the last request, or context 0 and
result 0 the first time. The program answers each request before it asks for the
next, so one context is open at most, and it is the one answered next. The DSP
may use its number again after that, as it does on Linux; nothing is kept
about older ones, so none can be mixed up with them.

Of C and D, in this order, before anything of it is used:

1. The context is not 0.
2. The length wanted is not more than the room, which is 68 KiB.
3. The scalars have no handles and no attributes, and are one of the rows
   below for the handle: 0, or 1, which is what `open` gives for `apps_std`.
4. D is a row: for each input a 32 bit length, and if it is not 0 the bytes
   from the next multiple of 8 on; then the lengths of the outputs. Each sum is
   checked for a wrap and against the length wanted before it is used. The
   bytes skipped are not looked at. Nothing may follow.
5. The first input is exactly as long as the row says, and each length in it
   is the length of its buffer. A string has 1 to 256 bytes, the last one NUL
   and no other. The outputs are exactly as long as the row says.

A step that fails is `CLOSED`, but for scalars that are well formed and not in
the table: those get "unsupported", and their number one line in the log.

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
| 1, 3 `fclose` | `0x03010000` | FILE | | | |
| 1, 4 `fread` | `0x04010200` | FILE, room b | | read i, end i | b, 64 KiB at most |
| 1, 8 `ftell` | `0x08010100` | FILE | | position i | |
| 1, 9 `fseek` | `0x09010000` | FILE, offset i, from 0 to 2 | | | |
| 1, 10 `flen` | `0x0a010100` | FILE | | length, 64 bit | |
| 1, 11 `rewind` | `0x0b010000` | FILE | | | |
| 1, 12 `feof` | `0x0c010100` | FILE | | end i | |
| 1, 16 `getenv` | `0x10020200` | n(name), room v | name | wanted i | v, 1024 at most |
| 1, 22 `fileExists` | `0x16020100` | n(name) | name | 1 byte, 0 or 1 | |
| 1, 26 `opendir` | `0x1a020100` | n(name) | name | DIR, 64 bit | |
| 1, 27 `closedir` | `0x1b010000` | DIR, 64 bit | | | |
| 1, 28 `readdir` | `0x1c010100` | DIR, 64 bit | | 4 bytes, name of 255 and 1 byte, end i | |
| 1, 31 `stat` | `0x1f020100` | 31, n(name) | name | 96 bytes | |

Method 31 in the scalars means that the number is the first word of the first
input. 31 is `stat`; what writes (5, 24, 29, 30, 32, 33) and what gives out
descriptors (34, 36) is "unsupported".

The name of `open` (0, 0) is that of a service, not of a file: it is `apps_std`,
all 9 bytes with the NUL, or the result is `AEE_EUNABLETOLOAD`.

"Unsupported" is also `fopen_with_env` (19), and every other method that makes a name out of
several, or tells where to look for one: only `fopen`, `fileExists`, `opendir`
and `stat` take a name, and it is the whole of it. `getenv` is `ENOENT` for all
names, without a look at the program's environment. If step one shows that the
ADSP needs one of them, that is a new design and a new review.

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
| `0x9` EBADF | `errno` | a `FILE` or `DIR` that is not open |
| `0x16` EINVAL | `errno` | a mode but `r` and `rb`, a position outside of the file |
| `0x18` EMFILE | `errno` | all 16 numbers are in use |
| `0x6` AEE_EUNABLETOLOAD | AEE | `open` of a service but `apps_std` |
| `0x14` AEE_EUNSUPPORTED | AEE | a method that is not in the table |

No other number is ever sent, whatever else the host's `errno` says: that is
`0x5`. With any result but 0, B is empty, so also `open` has no handle and no
error in its outputs then; with 0 its error is 0 and its handle 1.

The other way, `init2` and `next2` give the DSP's own numbers, with the offset,
as `errno` of the ioctl or its result. None is translated: every one but 0 is
the end, and is logged as it came.

## What is served

A name is looked at as bytes, with its length:

1. If it begins with a prefix out of a constant list, by which the ADSP calls
   the two directories, that is taken off, and says which one it is. What is
   left has only `[A-Za-z0-9_.-]`, so no `/`, and is not `.` or `..`. Nothing
   is cut, made lower case or otherwise put right.
2. It is `sns_reg_config` of one, or `json.lst` or a `*.json` which the other
   had at the start: that list is read once, 256 names at most.
3. `openat(dir, name, O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC)`, and `fstat`
   on that descriptor: a regular file, 256 KiB at most, on the file system of
   the directory. What is checked is what is read.

Everything else, the registry of persist included, does not exist.

## Limits

Of the program; there is one, with one thread, so no queue but the one request
the DSP has open.

| | Most | Beyond it |
| --- | --- | --- |
| Memory for requests and answers | two buffers of 68 KiB, allocated at the start | `CLOSED` |
| Memory for the list of names | 256 names, each of 255 bytes and its NUL as in a request: 64 KiB | the start fails |
| Descriptors | 3 standard, startup, heartbeat, 2 directories, the node, 16 files: 24 of the 32. It has no sockets | EMFILE for the DSP |
| Bytes read in a session | 64 MiB | `CLOSED` |
| Requests in a session | 100000 | `CLOSED` |
| Requests a second | 5000 in the first, then 200 | the program waits before its next `next2`, so the DSP does |
| Time for one answer | 2 s, by a timer of the program | `CLOSED` |
| Lines in the log | 32 names, 8 numbers of methods, the reason of the end | counted, and told at the end |

In the kernel it is a file like others: 8 contexts, and 16 MiB in one call at
most, of which it uses 2 and 136 KiB.

## The first step, and what stops it

Step one gives out nothing of any file. It is not the unit above but one of
its own, which no other starts: `dspfiles-probe`, `mode: once`, with the same
account and domain and without directories.

**The gate** is esysmgr's alone. The probe neither writes nor sees it, so its
policy stays as it is above. It is a key of units, trusted ones only as well:
`once-per-boot: true`. Before esysmgr forks for such a unit it creates
`/run/esysmgr/once/<unit>` with `O_CREAT|O_EXCL|O_NOFOLLOW`, in a directory
that only it may write; if that fails, for whatever reason, so does the start.
There is nothing in that file, and nobody removes it. `/run` is memory, so a
new boot has a new try, and only one made by hand, as nothing starts the unit.

How it went is not in the gate but in what esysmgr has of every unit, the exit
code or signal, and in the log, where the probe's last line has the reason:

| In this boot | Gate | The unit's result | A start |
| --- | --- | --- | --- |
| not started | no file | none | is done |
| running | file | none yet | is refused |
| *clean*: all 60 s or 2000 requests, and closed | file | exit code 0 | is refused |
| *failed*: a check, `init2` or `next2` | file | another exit code | is refused |
| *stopped* by who watches, or crashed | file | the signal | is refused |
| esysmgr itself ended and began anew | file | none | is refused |

**What is watched**, by a script of the one who does the step, in their own root
shell and not in the probe's domain, from 10 s before to 60 s after:

| What | Where from |
| --- | --- |
| the root, audio, charger and sensor domains | the service registry's notifications, as the kernel gets them |
| restarts of the ADSP | the state and crash count of its remoteproc |
| faults of the ADSP's contexts | the IOMMU's fault count |
| battery | the power supply's readings, still changing |
| Wi-Fi | the link |

Before the step nothing plays and no charger is attached; before and after it
a sound is played and heard, and Android's hash of persist is compared.

**The step**: attach, `init2`, then 60 s or 2000 requests, whichever is first.
`open` of `apps_std` is granted; every name is `ENOENT`. Method, name and
sizes are noted. Then the file is closed, which releases the domain.

**It stops at once** on a change of a domain, a restart, a fault, a check that
fails, or an error of `init2` or `next2`. For the last two the probe ends by
itself, for the others the script stops the unit. Then the logs are saved and
the tablet is started anew. It is reported and not tried again before it is
understood.

**Step two** needs: a step one that was *clean*, all records the same before
and after, and names asked for that are in the two directories. The unit of
`dspfilesd` is not part of any image before that. Then `accel` has to be
found, and the hash of persist be the same. If the ADSP does not bear a
refusal, this way ends here.

## Tests

- Kernel, with a fake transport: two calls at a time, one of which waits; a
  signal, `close`, and the end of the channel during a wait, each before, with
  and after the answer; an abandoned context's id and buffers; the ninth. The
  session ID in the address for both positions; a bank for each file, that no
  two share one, and none left; each row of the table for attaching, and that
  nothing was sent to the DSP for those that fail.
- esysmgr: a component that is a symbolic link, a mount that can be written, a
  directory that is not there, order and names, what a child of another unit
  inherits, the key in a unit that is not trusted.
- Program, with requests from a file: each row of the table right, and with
  each length one more and one less; sums that wrap; bytes after the end; 0, 2
  and 257 bytes of a string; a context that is 0, and one used again after its
  answer; one byte more wanted than there is room; numbers of files closed, open
  twice, 17; every limit; every row of the results as the bytes sent, and an
  `errno` that is not in it.
- Names: empty, 255 and 256 bytes, NUL inside, `/` first, last and twice, `.`,
  `..`, another case, a symbolic link, a FIFO, a directory, too large, one
  that is replaced between the list and the open. `fopen_with_env` is
  unsupported, whatever its strings are; `getenv` is `ENOENT`, also for a
  variable that the program has. After each of these the next request works.
- Policy: that what is written above works, the loader included, that each
  `neverallow` holds, and that no other domain and no other group opens the
  node.
- Gate: a start in each row of its table; a link in the place of its file or
  directory; two starts at a time.

## Order

1. The seven changes of the kernel; 1, 4 and 5 are written. 2. The two keys of
esysmgr. 3. Account, types and
policy. 4. The probe with its gate, and step one, with someone present. 5. The
program and step two. Each is reviewed by itself, and 4 needs a word of its
own.
