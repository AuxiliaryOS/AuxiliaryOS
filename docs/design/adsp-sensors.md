# Motion sensors behind the ADSP, and turning with the tablet

Status: the lookup is written and works on hardware, the rest is design. The
numbers below were read from the message descriptors in the vendor library of
an SM8750 tablet.

## What there is

The tablets' accelerometer hangs on the ADSP's own bus, not on ours. The ADSP
runs, QRTR and QMI work, `kernel/drivers/sensors` has `accel`, `gravity` and
watches, and the window manager takes `SetRotation` and `SetRotationLock`.
Nothing asks the ADSP for data, so no motion sensor is on the bus.

## Kernel: one driver, `qcom-sns`

- It looks for the ADSP's sensor service over QMI (service 400, version 1, on
  the ADSP's QRTR node) and comes and goes with it, by the peer-down
  callback. No board names, no node of its own: a machine without the service
  has no such sensors.
- Requests and reports carry protobuf in one QMI field. A small encoder and
  decoder for the few messages used is written here, with every length and
  count checked: what the ADSP sends is not trusted.
- First a lookup by data type (`accel`, `device_orient`) gives the 128 bit id
  of each sensor, then its attributes give range, rates and axes.
- Each becomes a `sensor_device`. A stream is asked for while a watch exists
  and ended with the last one. Reports arrive as indications; nothing polls.
- How the sensor sits in the machine comes from the ADSP's registry, and else
  from a `mount-matrix` in the device tree. Without either the values are
  published and the orientation is not.

## Messages

A request is `suid` (1), `msg_id` (2, fixed32), `susp_config` (3) and `request`
(4), whose `payload` (2) is the sensor's own message. A report is `suid` (1)
and `events` (2) of `msg_id` (1), `timestamp` (2) and `payload` (3). A suid is
two fixed64, low and high.

| Id | Message | Fields |
| --- | --- | --- |
| 512 | look up a data type | `data_type` 1, `register_updates` 2, `default_only` 3 |
| 768 | its answer | `data_type` 1, `suid` 2, repeated |
| 1, 128 | attributes, asked and told | `attributes` 1 |
| 10 | end the stream | none |
| 513 | stream at a rate | `sample_rate` 1, float |
| 514 | report changes | none |
| 1025 | sample | `data` 1, floats, `status` 2 |
| 130 | error | `error` 1 |
| 776 | orientation | `state` 1: 0 default, 1 to 3 the other sides, -1 unknown |

The lookup itself has the suid `0xabababababababab`, both halves. Ids are per
sensor: 768 from another one is something else.

## The risk, to be settled before the driver

The sensor service reads its configuration and calibration through FastRPC
from files the host serves. Under Android a daemon attaches to the ADSP's
sensor domain for that. It serves the vendor's `etc/sensors/config` and a
registry in the persist partition, which the ADSP can write as well.
Windows' log on the same tablet shows such requests as well. If the service
does not come up without them, AuxiliaryOS has to serve them: read only, from
a fixed list of names, out of two directories of the vendor partition. The
registry in persist is neither read nor served, and nothing the ADSP writes is
taken. A name that is not on the list does not exist.

First step on hardware, about an hour: list the QRTR services once the ADSP
is up, ask for the id of `accel`, and note which files it wants. This decides
whether the file service is needed, and it changes nothing on the tablet.

Done on 2026-12-27: the service and the messages work as above, and it knows
no `accel` and no `device_orient`. So it needs its files, whose scope is in
[adsp-sensor-files.md](adsp-sensor-files.md).

## Turning: sensord

- sensord subscribes only while the display is on, the lock is off and no
  keyboard base is attached, and drops the subscription otherwise.
- `device_orient` is preferred: the ADSP reports a change and the CPUs sleep.
  Else `accel` at 5 Hz, or the lowest rate there is.
- With `accel`: a side is taken when gravity is within 30 degrees of it, for
  400 ms, and the last one is kept within 15 degrees of the border and while
  the tablet lies flat (within 25 degrees). Values are settings of the policy,
  not of a board.
- It calls `SetRotation`; the window manager alone decides, and refuses while
  an application or the user holds a rotation.
- The lock is the existing tile. It keeps the present side.
- An output that is not the internal panel never turns.

## Tests

Protobuf with cut off, oversized and nested input; service gone during a
stream; the border and flat rules on recorded samples; no wakeups with the
display off. On hardware: four sides, flat, lock, base attached, and the CPU
time and power with the display on and nothing moving.

## Order

1. Hardware step above. 2. File service, only if needed. 3. `qcom-sns`.
4. sensord policy and the setting. Each lands by itself.
