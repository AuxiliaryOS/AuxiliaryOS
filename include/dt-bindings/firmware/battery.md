# Battery descriptions

`data/battery/*.dts` name the cells for which a vendor charging table has been
confirmed on hardware. The device tree carries the table but not the names the
fuel gauges report, and Windows' PMIC GLINK driver only starts its charge pump
for a cell it can recognize. Each file describes one cell, with root compatible
`auxiliaryos,battery-description`, and is embedded in the kernel.

## Selection

A description is selected by the charging table itself, never by the machine.
`match-buckchg-jeita` and `match-quick-charger` list properties of the enabled
`mca,buckchg_jeita` and `mca,quick_charger` nodes. Every listed property must
be there with exactly the same bytes, and neither list may be empty. A table
that more than one description matches is of no known cell.

| Property | Meaning |
| --- | --- |
| `auxiliaryos,cell-code` | The vendor's code of the cell, which picks its row in `batt_para` |
| `auxiliaryos,cell-model` | One or two model names, exactly as the gauges report them |
| `auxiliaryos,cell-maker` | One or two maker names, exactly as the gauges report them |

The two name lists are checked separately, so any listed model with any listed
maker must be a cell this table is good for.

## Published limits

All limits come from the device tree, none from the description:

| `qcom,mca-charge-bands-v2` field | Source |
| --- | --- |
| Temperatures, hystereses | `jeita_para` columns 1 to 4; an open end becomes -100 or 200 |
| Float voltage | The lowest of `jeita_para` column 6, `batt_para_*` column 6 and the last voltage in each step table of the row |
| Currents and steps | At every voltage, the lowest of `jeita_para` column 5, `batt_para_*` column 5 and the current in each step table of the row |

A row's step tables are the ones that column 8 of `jeita_para` and column 8 of
`batt_para_*` name. Where both name one, their steps are merged.

A `batt_para_*` row whose column 5 is 0 sets no current limit of its own. If it
names no step table it is left out; if it names one, that table and the row's
column 6 still limit the band. What the vendor's driver does with such a row is
not known, so the lower limit is taken.

No band's float voltage exceeds that of the band with the highest current, the
one at room temperature. This is stricter than the vendor's tables, which float a
cold cell higher; the values in the device tree are left as they are.

Column 3 of `jeita_para` is published as the hysteresis of the lower edge and
column 4 as that of the upper edge. That order comes from disassembling the
vendor's `mca_buckchg_jeita` module of another machine, Warsaw; it has not been
confirmed for Piano, whose table is the one described here. A driver should not
depend on it: Windows' takes the larger one for either edge, and only to leave
a stricter band.

The table goes out as `qcom,mca-charge-bands-v2` with `qcom,mca-cell-model-v2`
and `qcom,mca-cell-maker-v2`. The names without `-v2` are never published:

| Windows `qcpmicglink` | Effect |
| --- | --- |
| 5484.1653 (`8f47241`) and later | Reads the `-v2` names; with any old name beside them it uses no table |
| 5484.1559 to 5484.1620 | Withdrawn, never to be installed: they read the `-v2` names too, but may miss a hard temperature limit |
| `6d72ba3` to `9140e4b` (5484.1541) | Knows only the old names, so it sees no table and stays at 5 V and 500 mA. It may charge on past a hard temperature limit, which is why the names changed |
| Before `6d72ba3` | Carries tables of its own, which the new names do not switch off |

The faster `*_ffc` tables are not used. `qcom,mca-conn-sensors` names the ADC
channels behind the thermal zones of `xiaomi,connector_antiburn`. Disabled nodes
do not count. When two are enabled, or a zone property holds more than one
string, that property is left out. On a machine with a supported charge pump the
table still goes out then, and the driver does not charge fast without the
sensors; what a described fixed supply does is in [machine.md](machine.md).

The table is dropped as a whole, with a warning, when no description matches,
when a value cannot be read, when bands leave a gap, when a row's current rises
with its voltage, when a row takes more than three steps, when a hotter band
takes back at any voltage what a cooler one gave up, when a limit is out of the
driver's range, when a hysteresis is wider than its band, when no band charges,
when either end still charges, or when the bands do not reach from -100 to 200.
Without it the driver stays at 5 V and 500 mA.
