# Several bridges, one accessory: shared Bluetooth identity

This describes the optional **shared identity** setup for people who park their
eBike in more than one place (garage, cellar, office, holiday home) and want a
bridge at each spot. It is an addition to the standard bridge setup
([`example-bridge.yaml`](example-bridge.yaml) or
[`factory-dual.yaml`](factory-dual.yaml)), not a replacement. Without a
`shared_identity:` block nothing changes.

Config keys: `shared_identity: bt_address`, `shared_identity: bonds` and
`shared_identity: sync` on `bosch_ebike_ldi` (one bike) and
`bosch_ebike_ldi_dual` (two bikes). Both components use the same keys and the
same export format, so a bond exported from one can be imported into the other.
`bonds` moves the keys by hand (export, `secrets.yaml`, reflash);
[`sync`](#automatic-sync-between-bridges) lets the bridges do that themselves
at runtime. Both ways can be combined.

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
   [I][bosch_ebike_ldi:...]: Bluetooth address: 0a:eb:1c:00:00:01
   ```

   It is also shown in the device's config dump at the start of the log.

   The feature is compiled in only when the YAML has a `shared_identity:` key,
   so a bridge without it does not print this line (and its firmware is the same
   size as before this feature). To get the line, add an empty
   `shared_identity:` to the bridge for one flash (ESPHome warns that it does
   nothing else); or take the address from your router/BLE scanner.
3. **Set `bt_address` on all bridges**, including the first, to that value
   (`0A:EB:1C:00:00:01` below is only an example, use the address from your log).
   Using the first bridge's *current* address means the existing bond stays
   valid and nothing has to be re-paired:

   ```yaml
   bosch_ebike_ldi_dual:
     id: ebike_dual_bridge
     shared_identity:
       bt_address: "0A:EB:1C:00:00:01"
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

   `export_bonds()` is only implemented in a build that has a `shared_identity:`
   block (it is configured on that bridge anyway, see step 3). Called without it,
   the lambda still compiles but only logs a warning.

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
       bt_address: "0A:EB:1C:00:00:01"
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

With [automatic sync](#automatic-sync-between-bridges) switched on, the
bridges pass a re-pairing on by themselves and none of the above needs a reflash.

Both keys are optional and independent. `bt_address` alone is what the bridge
needs *before* the export (steps 3 to 5). `bonds` without `bt_address` only
works if the bridge already uses the address the bonds were made for, and the
config check warns about it.

## Automatic sync between bridges

The manual path above (export, `secrets.yaml`, reflash every bridge) is needed
again after every re-pairing. With `sync:` the bridges on the same network pass
their bonds to each other at runtime instead: after a (re-)pairing on any
bridge, the others normally have the new keys a few seconds later (see "How
long it takes" below), without reflash or reboot. Without a `sync:` block
nothing changes and none of this code is compiled in. The same holds for the
rest of the feature: without a `shared_identity:` key nothing of it is in the
firmware (`USE_BOSCH_EBIKE_LDI[_DUAL]_SHARED_IDENTITY`, which `sync:` implies).

```yaml
time:                            # optional but recommended, see "Generations"
  - platform: sntp
    id: sntp_time

bosch_ebike_ldi_dual:            # or bosch_ebike_ldi
  shared_identity:
    bt_address: "0A:EB:1C:00:00:01"       # the address of your first bridge (see its log)
    bonds: !secret ebike_shared_bonds     # optional seed, see "Sync and the bonds option"
    sync:
      key: !secret ebike_sync_key         # 64 hex digits = AES-256 key, same on all bridges
      peers:                              # the OTHER bridges
        - ebike-bridge-2.local
        - 192.168.1.21
      port: 18600                         # optional, default 18600, same on all bridges
      interval: 60s                       # optional, how often the entries are sent again
      time_id: sntp_time                  # optional, see "Generations"
```

- `key`: make one with `openssl rand -hex 32` and put it in `secrets.yaml`.
  All bridges need the same key.
- `peers`: the other bridges, as IPv4 address, DNS name or mDNS name
  (`name.local`). At least one. Each bridge lists the others (it may list
  itself; it recognises and drops its own datagrams). A bridge also accepts
  datagrams from a bridge that is not in its list, as long as the key matches,
  so a one-way list works, but then only one direction is pushed.
- `time_id`: a `time:` component (SNTP, Home Assistant, ...). Optional, but
  recommended on all bridges (see "Generations").
- `sync` requires `bt_address` (it is an error without): bridges that present
  different Bluetooth addresses cannot share a bond.
- It needs ESPHome 2026.12 or newer (the asynchronous name lookup of the
  `socket` component) and wifi or ethernet. It carries at most 4 bonds, so
  `CONFIG_BT_NIMBLE_MAX_BONDS` must not be set higher than 4 (the default is 3;
  the build stops with an error otherwise).
- Do not mix the one-bike and the two-bike component in one sync group: the
  slots mean different things. The datagram says which component it comes from,
  and a bridge ignores (and logs, at most once a minute) datagrams of the other
  kind.

### How it works

The bridges merge **per bike**; nobody replaces the whole set of another bridge.
Each bonded bike (identified by its Bluetooth identity address) has a small
version record next to it:

- `gen`: the generation, a number (see "Generations"). A local change of a
  bike's bond (a new pairing, a re-pairing, any change of its keys) gives that
  bike a new, greater `gen`.
- `origin`: the Wi-Fi MAC of the bridge where the change happened.
- a **tombstone** flag: the bike's bond was deleted (`clear_bonding`, a
  repeat-pairing delete). A deletion is a change like any other: it gets a new
  `gen` and the deleting bridge as origin, and the bridge keeps a tombstone
  entry for that bike.

Every `interval`, and right after a local change, a bridge sends its entries
(the bonds with their keys, and the tombstones) in one UDP datagram to each
peer: about 180 bytes per bike. A bridge that receives it compares each entry
with its own, bike by bike:

| Received entry for a bike | Action |
|---------------------------|--------|
| greater version than ours (`gen`, then `origin`), or we have none | **wins**: a record is written to the bond store, a tombstone deletes the bond and frees its slot |
| the same version | nothing |
| lower | ignored; the sender gets our state in reply, see below |

Only where `gen` and `origin` are both equal can two different contents share
one version (a tombstone then beats a record, otherwise the greater hash of the
records wins). That only happens at `gen 0`, see "Sync and the `bonds` option",
where a different local bond is never overwritten.

So two bikes paired on two bridges at the same time both end up on both bridges.
If the same bike is re-paired on two bridges at about the same time, the greater
version wins everywhere. A deletion beats an older record and loses to a newer
re-pairing (the bike is back). A bridge that never knew the bike just stores a
tombstone, and only if it is newer than the ones it keeps.

A bike only counts as changed when the bridge sees the new bond in its store, a
few seconds after the Bluetooth stack reported the pairing (it writes its
records over a second or so), and then only if the same new state is seen
twice about 1.5 s apart, so a half-written bond is never sent. A bond that
vanishes while a re-pairing is going on (the bike asked to pair again, or a link
dropped before it was encrypted) is not recorded as deleted for 35 seconds, and
as long as a link exists that is not encrypted yet (at most 2 minutes): the
pairing may still complete and bring the bond back. Deleting on purpose (`clear_bonding`) has no
such wait. Only the bikes that
actually changed get a new `gen`: a re-pairing of one bike leaves the other
bike's entry as it was. An entry that is received while a local change is
waiting to be recorded waits too, and is compared after the local change has its
version, never over it.

#### Generations

- **With `time_id`** (a valid wall clock), a change gets
  `gen = max(counter + 1, unix time in seconds)`: the later change wins, as you
  would expect, even if the bridges were disconnected from each other at the
  time and even on a bridge whose counter is far behind (freshly flashed, or
  with erased flash). Two changes in the same second on different bridges are
  ordered by `origin` (the higher MAC wins). It needs the time to be right to
  within the span in which you change bonds, so use SNTP. While the time is not
  valid yet, a bridge uses the counter alone (and says so in the log, once every
  ten minutes); it never drops what it receives because of its own time.
- **Without `time_id`** the generation is a Lamport counter, saved in flash: a
  change gets `++counter`, and every datagram moves the counter up to the
  highest number in it. That gives a *causal* order only: a change made after
  the bridge had seen the other change wins, but two changes made without seeing
  each other (a bridge was off the network) are "concurrent", and then the
  higher `origin` MAC wins, not the later change.
- Bridges with and without `time_id` can be mixed: the counter follows the
  highest number any bridge has produced, so the counter-only bridges just
  continue from the wall-clock numbers. Wall-clock ordering only holds between
  bridges that all have it.
- Every key holder is trusted, and a received generation is only ever a
  maximum, so no bridge is cut off by a clock that is wrong. A **wall clock that
  is far in the future** spreads like any other number: all bridges continue
  from it, and wall-clock ordering is weakened (changes are ordered causally
  instead) until the real time catches up with the number. The log says so
  (once a minute) when a datagram carries a generation more than a day ahead of
  a valid local clock. Only a number at the very end of the range (above
  `UINT32_MAX - 2^20`) is refused, since nothing could be changed above it.

#### A new or reset bridge

A bridge without saved sync state (first boot with sync, erased flash) could
otherwise pair a bike before it has heard from the others, with a generation
below the ones the others hold, and its pairing would lose everywhere. So its
**first local change waits** until it has received a datagram from an
authenticated peer that has finished joining itself (that moves its counter
above everything that peer knows) or until three `interval`s have passed
without hearing one, and is recorded then. The datagrams say whether the sender
is still joining, so two bridges that are both new do not release each other;
if several bridges have their flash erased at once, they only settle by the
timeout, and a robust order after that needs `time_id`. Also, a bridge that receives a datagram from a peer that holds less than
it does (older versions, entries it lacks, a lower counter) **answers at once**
with its own state (at most once every five seconds per peer), so a bridge that
has just come up or back learns what the others hold within a moment instead of
at their next resend, and sends a hello when the network comes up for the same
reason. The saved sync state is stored under a key that contains its layout,
so a firmware with another layout starts like a new bridge (and logs a warning
if the store holds bonds). A bridge that ran an earlier development build of the
sync also starts that way.

#### Writing to the bond store

Writing uses the NimBLE API, which also adds the bike's IRK to the controller's
resolving list (so a bike with a private address is recognised at once), and
the advertising whitelist is refreshed afterwards. If the bike whose bond would
change or be deleted is **connected** at that moment, only that bike waits
(retried every half second) until it disconnects; nothing is cut off mid-ride
and the other entries are merged at once. A bridge stores what it wrote as the
version it compares against, so it does not send it back as if it were a new
change. A bond without a slot that belongs to a bike the bridge knows as
deleted is a leftover and is deleted, not taken as a new pairing.

The sync never lets NimBLE evict a bond to make room: when a received bond
would not fit, it is ignored and logged. Note that NimBLE itself evicts the
oldest bond when a *pairing* does not fit; that is a local change like any
other, and it **propagates** (the evicted bike is deleted on all bridges).

#### Slots (two-bike component)

The slot is part of an entry, a bike's claim. If, after a merge, two different
bikes claim the same slot, the entry with the greater version keeps it and the
other bike moves to the free slot (the log says so), or stays bonded **without a
slot** if none is free (warning in the log; it cannot connect until a slot is
freed, e.g. with the per-bike "clear bond"). Every bridge works this out from
the same entries and gets the same answer, so it is a local decision that
changes no `gen` and sends nothing; otherwise the bridges would keep overruling
each other. A bike that is connected is not moved; that waits for the
disconnect.

#### Tombstones are capped

At most 8 tombstones are kept. When there are more, the oldest are dropped. A
bridge that is off for so long that more than 8 deletions happened meanwhile can
therefore bring a deleted bike back when it returns: delete the bond again, or
clear it on that bridge.

#### Clearing a bond clears it everywhere

With sync on, `clear_bonding` (the "eBike Clear Bonding" button, or the per-bike
clear on the two-bike component) is a deletion like any other and is passed on:
it clears the bond **on all synced bridges**. It is no longer a way to clean up
one bridge only. To make one bridge forget the bonds for good without touching
the others, take it out of the sync group (remove `sync:` and flash).

#### How long it takes

After a pairing: about 3 s until the bridge looks at its store, 1.5 s until
it has seen the same state twice, then the datagram goes out; a peer that is
connected to the network applies it at once, or when the bike disconnects if
that bike is connected there. So typically five to ten seconds. A bridge that is
off the network, or a peer whose name cannot be resolved, gets it as soon as it
is back (it says hello, and the others answer at once) or at the latest at the
next periodic datagram.

Log lines (never key material):

```
Bond sync: local change, clock 4, sent to 2 peer(s)
Bond sync: merged 1 bike(s) from 192.168.1.20, clock 4
```

The device configuration dump shows whether sync is on, the peers, the port,
the interval, whether generations follow the wall clock, the clock and how many
bikes and deleted bikes are known.

### Sync and the `bonds` option

With sync, `bonds:` is only a **seed**:

- On the first boot with sync (clock 0) the bridge imports `bonds:` as before.
  The seeded bikes get `gen 0` and an all-zero origin: that is the starting
  point, not a change. It does not move the clock, so several fresh bridges
  flashed with the same seed do not fight over it, and **any real pairing or
  deletion (`gen` above 0) beats the seed** on every bridge.
- Bonds that a bridge already had when sync was switched on (no seed) also start
  at `gen 0`, with the bridge's own MAC as origin.
- **Generation 0 never overwrites a bond the bridge already has for that bike.**
  Nothing says which of two different records (two seeds, a seed and an old
  bond, two bridges that were paired separately before) is the one the bike
  accepts, and replacing a working bond with a wrong one would break the
  bridge. Both keep theirs and the bridge that would have taken the other one
  logs `the bond for bike ... differs between bridges; re-pair the bike once to
  resolve`. A real pairing (generation above 0) on either of them then replaces
  the other bond everywhere. A bridge that has no bond for the bike takes the
  one it is offered.
- Once the clock is above 0 (the bridge has synced, or had a change of its own),
  the `bonds:` import **does not run at boot** any more
  (`Shared identity: not importing bonds, bond sync is at clock N`). Otherwise
  it would add back a bond that was deleted by a sync, or restore old keys over
  new ones. To start over from a new `bonds:` value, erase the flash of that
  bridge (or remove `sync:` for one flash).

You can leave `bonds:` out entirely and pair on one bridge: the others get the
keys by sync. A new bridge needs only the same `bt_address`, `key` and `peers`.

### Security

- The datagram is encrypted and authenticated with **AES-256-GCM** (a fresh
  random 96-bit nonce for each datagram). The key is in `secrets.yaml`, and,
  like `bonds`, it is compiled into the firmware: do not share the firmware
  image, the generated `main.cpp` or build cache. Keep it out of shared YAML.
- The plaintext header holds only the magic, the version, the kind of
  component, a flag byte (whether the sender is still joining), the sender's MAC,
  the sender's counter and the nonce; it is
  authenticated (GCM additional data). The bond records, which hold the actual
  keys, are encrypted. Bridges with another protocol version (the version
  byte, currently 2) ignore each other and log that at INFO: update all bridges
  to the same release.
- **Anyone who has the key can push bonds** to your bridges (and so replace the
  identity your bike trusts), and anyone who can listen on your network
  learns that bridges sync and how often. Sync is meant for a trusted LAN. Do
  not route the port to the internet.
- A datagram with a wrong tag is dropped. It is logged at most once a minute per
  sender address, so a flood on the port cannot fill the log. A recorded datagram
  can be replayed without the key, but an entry is only acted on if its version
  is greater than the receiver's; a replay therefore at most re-applies
  something that was once valid to a bridge that had missed it, and newer
  entries from a real peer replace it within one `interval`.
- A leaked key is only gone when it is changed on **all** bridges (flash them);
  a leaked bond is gone once the bike is re-paired on one bridge and the new
  entries have synced.

### Names, firewall

- `name.local` peers are looked up by lwIP with a one-shot multicast mDNS
  query. In ESP-IDF this is the option `CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES`,
  which is **on by default**, and ESPHome keeps it on unless
  `esp32: advanced: enable_lwip_mdns_queries: false` is set. The peer must
  answer mDNS (ESPHome's `mdns:` component does that, and is on by default
  with the native API), and both bridges must be in the same multicast domain
  (same VLAN). A DNS name or an IP address works across VLANs.
- Names are looked up in the background (the main loop never waits for a
  lookup) and again every five minutes, so a peer whose address changes is
  found again. A peer that cannot be resolved is simply skipped until it can.
- Open **UDP port 18600** (or your `port`) between the bridges, in both
  directions. Each bridge listens on it and sends to it.

### One bridge off, or two changing at once

- A bridge that is off, out of Wi-Fi range or restarting misses datagrams. When
  it is back it says hello and gets the others' state at once (they answer a
  sender that holds less than they do), and at the latest from the next periodic
  datagram. It merges every entry that is newer than its own; the steps in
  between do not matter (beyond the tombstone cap above).
- Two bridges changing the same bike at the same time do not lose data silently:
  the greater version wins for that bike only (`gen`, then the higher MAC), and
  the log of the losing bridge shows the merge. With a time source the later
  change wins, without one "later" means "made after seeing the other". Pairing
  one bike at a time on one bridge avoids it altogether.

The manual export path stays available as a fallback (for example for a bridge
that is on another network): `export_bonds()` and the `bonds:` seed work as
described above.

## Firmware size

Everything in this document is compiled in only when it is configured. A
bridge without `shared_identity:` builds to the same image as before this
feature (measured: identical flash and static RAM on ESP32, +2 bytes flash on
ESP32-C3). Measured with ESPHome 2026.12.2 (ESP-IDF 6.1.1), the same YAML with
only these options changed, differences against a build without the feature:

| Configured | Dual, ESP32 | Single, ESP32 | Dual, ESP32-C3 |
|---|---|---|---|
| nothing | 0 | 0 | +2 B flash |
| `shared_identity` (`bt_address`, `bonds`) | +4.5 KiB flash, +32 B RAM | +4.3 KiB flash, +40 B RAM | +4.9 KiB flash, +32 B RAM |
| + `sync` | +31.5 KiB flash, +608 B RAM | +30.6 KiB flash, +616 B RAM | +34.9 KiB flash, +670 B RAM |
| + `sync` with `time_id` | +31.7 KiB flash, +616 B RAM | +30.7 KiB flash, +616 B RAM | +35.1 KiB flash, +678 B RAM |

RAM is static RAM as reported by the build; 1 KiB = 1024 bytes. With `sync`, the bridge also
allocates about 2.5 KiB of heap once for its send and receive buffers. Most of
the sync size is AES-GCM (PSA crypto) and the UDP socket layer; a firmware that
already uses them elsewhere pays less.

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
