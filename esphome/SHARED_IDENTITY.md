# Several bridges, one accessory: shared Bluetooth identity

This describes the optional **shared identity** setup for people who park their
eBike in more than one place (garage, cellar, office, holiday home) and want a
bridge at each spot. It is an addition to the standard bridge setup
([`example-bridge.yaml`](example-bridge.yaml) or
[`factory-dual.yaml`](factory-dual.yaml)), not a replacement. Without a
`shared_identity:` block nothing changes.

Config keys: `shared_identity: bt_address` and `shared_identity: bonds` on
`bosch_ebike_ldi` (one bike) and `bosch_ebike_ldi_dual` (two bikes). Both
components use the same keys and the same export format, so a bond exported
from one can be imported into the other.

---

## The problem

The bike is the Bluetooth *central*: it connects to the bridge, not the other
way round. After pairing, the bike remembers **one** bridge: its Bluetooth
address plus the bond keys. It only ever reconnects to that device. A second
bridge in another room has a different address and no keys, so the bike ignores
it, and pairing it there would make the bike forget the first one.

## How it works

All bridges present the **same Bluetooth address and the same bond records**.
To the bike they are one single accessory that happens to exist in several
places. Whichever bridge is in range answers when the bike reconnects.

- `bt_address` makes a bridge use a fixed Bluetooth address instead of the one
  derived from its own chip.
- `bonds` copies the bond records (the keys the bike and the bridge agreed on
  while pairing) into a bridge's bond store at boot.

You pair **once**, on one bridge, then export its bond and import it on the
others.

## Step by step

1. **Pair the bike with the first bridge** as usual (Flow app, pairing window).
   If it is already paired, skip this.
2. **Find the bridge's Bluetooth address** in its log, printed once after the
   BLE stack starts:

   ```
   [I][bosch_ebike_ldi:...]: Bluetooth address: e4:65:b8:76:ea:f6
   ```

   It is also shown in the device's config dump at the start of the log.
3. **Set `bt_address` on all bridges**, including the first, to that value.
   Using the first bridge's *current* address means the existing bond stays
   valid and nothing has to be re-paired:

   ```yaml
   bosch_ebike_ldi_dual:
     id: ebike_dual_bridge
     shared_identity:
       bt_address: "E4:65:B8:76:EA:F6"
   ```

   Flash the first bridge with this change. Its address does not change, so the
   bike still connects.
4. **Add an export button** to the bridge that holds the bonds (see the
   commented example in `example-bridge.yaml` / `factory-dual.yaml`):

   ```yaml
   button:
     - platform: template
       name: "Export Bonding"
       on_press:
         then:
           - lambda: 'id(ebike_dual_bridge).export_bonds();'
   ```

   Raise the logger buffer so the line is not cut off. One bond is about 300
   characters, two bikes about 600, and the default is 512:

   ```yaml
   logger:
     tx_buffer_size: 1024
   ```
5. **Press the button** and read the log (ESPHome dashboard, `esphome logs`).
   It prints a warning and then one line, both at WARN level so they also show
   with `logger: level: WARN`:

   ```
   [W][bosch_ebike_ldi_dual:...]: SHARED_BONDS: v1;0:3f9a...:b21c...;1:...
   ```
6. **Put everything after `SHARED_BONDS: `** (starting with `v1;`) into your
   `secrets.yaml`:

   ```yaml
   ebike_shared_bonds: "v1;0:3f9a...:b21c...;1:..."
   ```
7. **Use it on every bridge, the first one included.** The first bridge already
   holds the bond, but it needs the same `bonds` value so that later changes
   reach all bridges the same way (see "Re-pairing" below):

   ```yaml
   bosch_ebike_ldi_dual:
     id: ebike_dual_bridge
     shared_identity:
       bt_address: "E4:65:B8:76:EA:F6"
       bonds: !secret ebike_shared_bonds
   ```

   Flash them. At boot each bridge logs
   `Shared identity: imported N bond(s), M written`. It writes to flash only
   what is missing or different, so boots with an unchanged list write nothing.

A malformed or truncated `bonds` string is rejected when you run
`esphome config`/`compile`: the format, the record contents (address type, key
size, flag bits, at least one key, peer and own record for the same address)
and duplicates are checked the same way the firmware checks them at boot, so a
bad paste cannot get as far as a bridge.

### What happens to bonds already on the bridge

The bridge remembers a hash of the `bonds` string it imported last.

- **New string** (you deployed a fresh export): the YAML wins. Records that
  differ from the local ones are replaced, each logged as a warning
  (`local bond for ... differs from configured bonds, replacing`).
- **Same string as on the last boot**: only *missing* records are written. A
  local record that differs is kept (the bike was re-paired on this bridge
  since), with the warning `local bond for ... is newer than configured bonds,
  keeping it; re-export and update all bridges`.

The hash is saved only after every write succeeded, so a failed import is
retried on the next boot.

The hash preference is written with ESPHome's normal flash write interval (not
immediately). If a bike is re-paired on a bridge within the first minute after
a new blob was deployed and the power is lost before the hash reaches flash,
the next boot sees a "new" blob and overwrites that re-pairing once more.

### Re-pairing and revoking

Bonds exist once per pairing. After **any** re-pairing, `clear_bonding` or
suspected leak: re-export on the bridge that has the new bond, put the new line
into `secrets.yaml` and flash **every** bridge. A leaked key is only gone once
all bridges carry the new blob; as long as one bridge still imports the old
keys, they remain usable against it.

`clear_bonding` on a bridge that imports `bonds` removes the imported bonds
too. After a reboot they come back, because the same blob re-adds every record
that is *missing* (only differing local records are kept). To get rid of a bond
for good, take it out of `bonds` (or remove `bonds`) on that bridge as well.

Both keys are optional and independent. `bt_address` alone is what the bridge
needs *before* the export (steps 3 to 5). `bonds` without `bt_address` only
works if the bridge already uses the address the bonds were made for, and the
config check warns about it.

## Things to know

- **The export line is a secret.** It contains the bond keys; anybody with it
  and a Bluetooth adapter near your bike could impersonate your bridge. Treat
  it like a password. It lands in the device log, in the dashboard and in any
  log you copy into a bug report. The `bonds` value is also compiled into the
  firmware as a plain string, so it is present in the generated `main.cpp`, in
  the firmware `.bin`, in OTA images, in the build cache and in the
  dashboard's firmware download. Do not share any of those, and keep the value
  in `secrets.yaml`, not in YAML you share. If it leaked, see "Re-pairing and
  revoking" above.
- **Pair on one bridge only.** Never pair the bike separately on a second
  bridge: that creates different keys, and the bridges would no longer match.
- **Bridges that import do not delete.** A bridge keeps local bonds that are
  not in the list. A bridge that was paired by itself before still holds that
  old bond; clear it (`clear_bonding`) if you want it to carry the shared
  identity only.
- **The slot is part of the bond** on the two-bike component: an exported bond
  records whether it is eBike 1 or 2, so the same bike keeps the same entities
  on every bridge. The two-bike component rejects a blob that uses a slot
  twice and, on import, moves a slot's address assignment to the imported bike
  (it releases the other slot if that held the same address, and warns when it
  overwrites a different one).
- **Single-bike and two-bike blobs are interchangeable with one limit.** A
  single-bike bridge imports all bonds of a blob (the bond store holds several)
  but only ever connects one bike at a time. A blob exported from a single-bike
  bridge works on a two-bike one only with exactly one bond (a single-bike
  export marks every bond as slot 0).
- **Other stored data is not copied.** NimBLE also stores notification
  subscriptions (CCCD records). They are not part of the blob; this bridge
  re-enables the notifications on every connection anyway, so nothing is lost.
- **Two bridges in range at once is fine.** The bike connects to one of them;
  the other keeps advertising.
- **A bridge with a shared address can no longer be a `bluetooth_proxy`**, as
  before for this component: it owns the Bluetooth radio.
- **Choose the address carefully.** Each ESP32 has its own factory address; the
  shared one has to be unique among *your* devices and must have the lowest bit
  of the first octet cleared (unicast). Reusing the address of the first bridge
  is the safe choice.

## Home Assistant: one device per bridge

Each bridge is a separate ESPHome device, so each reports its own sensors. The
bike is connected to exactly one of them at a time (or none). To get a single
set of sensors, combine them with a trigger-based template sensor (Home
Assistant 2024.10 or newer syntax). It restores its last value after a restart,
updates when a bridge reports a new battery value or when a bridge's connected
sensor turns on, and takes the value only from a bridge that currently has the
bike connected, so it keeps its last value while the bike is out of range of
every bridge. The entity ids are examples; use your own:

```yaml
template:
  - triggers:
      - trigger: state
        entity_id: sensor.bridge_garage_ebike_battery_soc
        id: garage
      - trigger: state
        entity_id: binary_sensor.bridge_garage_ebike_connected
        to: "on"
        id: garage
      - trigger: state
        entity_id: sensor.bridge_cellar_ebike_battery_soc
        id: cellar
      - trigger: state
        entity_id: binary_sensor.bridge_cellar_ebike_connected
        to: "on"
        id: cellar
    sensor:
      - name: "eBike battery"
        unique_id: ebike_battery_combined
        unit_of_measurement: "%"
        device_class: battery
        state_class: measurement
        state: >
          {% set bridges = {
            'garage': ['binary_sensor.bridge_garage_ebike_connected',
                       'sensor.bridge_garage_ebike_battery_soc'],
            'cellar': ['binary_sensor.bridge_cellar_ebike_connected',
                       'sensor.bridge_cellar_ebike_battery_soc'],
          } %}
          {% set conn, soc = bridges[trigger.id] %}
          {% if is_state(conn, 'on') and states(soc) | is_number %}
            {{ states(soc) }}
          {% else %}
            {{ this.state if this.state | is_number else none }}
          {% endif %}
```

The same pattern works for the other sensors (odometer, charger connected, ...)
and for the connected state itself (`on` if any bridge reports `on`).
