# Machine descriptions

`data/smbios/*.dts` are the built-in machine descriptions. Each file describes
one machine or SoC family, with root compatible `auxiliaryos,smbios-machine`,
and is embedded in the kernel. The `match-*` children and the selection order
are described in [smbios.md](smbios.md); the same selected description serves
every consumer, so a machine is identified by the same rules whether its running
FDT is a mainline or a vendor tree. Neither tree has to be modified.

C code contains no machine identification. Drivers read the selected description
through `machine_description()` and `machine_description_node(path)` from
`include/kernel/firmware/machine.h`. The description is read-only and lives for
the whole run. Only the embedded description is consulted for device data; an
external `smbios_dtb` replaces SMBIOS tables only.

## Root nodes

- `/smbios`: SMBIOS tables, see [smbios.md](smbios.md).
- One node per device class, beside `/smbios`, for machine data that neither
  the mainline nor the vendor device tree carries. Each such node has a
  `compatible` list naming the controllers it applies to; a driver uses it only
  when its device is compatible with one of those strings.

## `bluetooth`

Applies to Qualcomm UART Bluetooth controllers (`btqca`).

- `qcom,nvm-overrides`: a byte string of records that rewrite the controller's
  main NVM after the driver has applied its own transport settings. Each record is:

  | Field | Size | Meaning |
  |---|---|---|
  | tag | 2, big endian | NVM tag id |
  | offset | 2, big endian | byte offset inside the tag's data |
  | length | 1 | number of bytes to replace, at least 1 |
  | old | length | bytes the NVM must contain |
  | new | length | replacement bytes |

  A record is applied only when the tag exists, `offset + length` fits the tag
  and the current bytes equal `old`. Otherwise it is skipped with a warning,
  so a different NVM release is never patched blindly. A truncated record ends
  the list. Peripheral NVMs are never rewritten.

### Vendor HAL rewrites that are not applied

The Qualcomm Android HAL rewrites more NVM data per device. Only what was
measured to matter is described; the rest is listed here for reference:

- per-channel gain and RSSI compensation tables (tags 35, 39, 86, 87, 173, 178,
  211, 217 on the Brahma NVM);
- calibration data appended from `/data/vendor/bluetooth/calibration.bin`.

## `pmic-glink`

Applies to PMIC GLINK nodes whose charger has no charge pump that Windows'
driver supports. It states the fixed USB PD supply the driver may charge from
without one. All three properties are required:

| Property | Type | Value | Meaning |
|---|---|---|---|
| `qcom,mca-pd-layout` | string | `pd-21014` | How the ADSP's charger firmware numbers its USB PD properties |
| `qcom,mca-fixed-pd-mv` | one cell | 5000 | Supply voltage, in mV |
| `qcom,mca-fixed-pd-ma` | one cell | 500 to 1600 | Highest input current, in mA |

`pd-21014` is firmware which reports the source's capabilities as property
0x21014, the Type-C mode as 0x21018 and the sink's state as 0x2100e. No device
tree states the numbering, so it must have been seen on that machine's own
firmware. The values are those the driver accepts; it does not start with any
other.

They go out in PMGK's `_DSD` under the same names, together with the charging
table of [battery.md](battery.md). Unless the `compatible` matches, all three
values are valid and that table can be published, none of them does, and
charging stays at 5 V and 500 mA. The same holds when the device tree has an
enabled `xiaomi,connector_antiburn` node whose sensors cannot all be found, a
property of it which names more than one thermal zone, or two such nodes.
Without such a node they go out with no connector temperature. A machine with a
supported pump does not use this node.
