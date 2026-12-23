"""Bosch eBike Live Data Interface (LDI) BLE Bridge - ESPHome External Component."""
import logging
import re

from esphome import core
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID

try:
    # ESPHome >= 2026.9.0 excludes the ESP-IDF "bt" component from the build
    # by default (compile-time optimization) unless something asks for it
    # back via this call - without it, esp_bt.h is no longer on the include
    # path at all and the build fails with "esp_bt.h: No such file or
    # directory" (issue #81, same root cause as the single-bike component).
    # Older ESPHome versions never excluded "bt" in the first place, so this
    # import fails there and the call is simply skipped.
    from esphome.components.esp32 import request_bluetooth
except ImportError:
    request_bluetooth = None

_LOGGER = logging.getLogger(__name__)

CODEOWNERS = ["@Xunil99"]
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["binary_sensor", "sensor"]
MULTI_CONF = False

bosch_ebike_ldi_dual_ns = cg.esphome_ns.namespace("bosch_ebike_ldi_dual")
BoschEbikeLdiDual = bosch_ebike_ldi_dual_ns.class_("BoschEbikeLdiDual", cg.Component)

CONF_DEVICE_NAME = "device_name"
CONF_SHARED_IDENTITY = "shared_identity"
CONF_BT_ADDRESS = "bt_address"
CONF_BONDS = "bonds"

# Export format v1 (see SHARED_IDENTITY.md): "v1;" + bonds joined by ";", each
# "<slot 0|1>:<peer record hex>:<own record hex>", a record being exactly 71
# bytes = 142 lowercase hex digits. Checking this at config time turns a
# truncated paste into a clear error instead of a silent no-op at boot.
_BOND = r"[01]:[0-9a-f]{142}:[0-9a-f]{142}"
_BONDS_RE = re.compile(rf"^v1;{_BOND}(;{_BOND})*$")


def _bt_address(value):
    mac = cv.mac_address(value)
    # A Bluetooth public address is an IEEE address, so the multicast bit must
    # be clear. (ESP-IDF itself only enforces this for the base MAC, but a
    # multicast address would be rejected or ignored by peers.)
    if mac.parts[0] & 0x01:
        raise cv.Invalid(
            f"{mac} is a multicast address (lowest bit of the first octet is set); "
            "use the bridge's own Bluetooth address from its log"
        )
    return mac


def _check_record(rec, idx, what):
    """Same acceptance rules as blob_to_sec() in the firmware."""
    flags = rec[70]
    if rec[0] > 1:
        raise cv.Invalid(f"bond {idx}: {what} record has an invalid address type")
    if rec[7] > 16:
        raise cv.Invalid(f"bond {idx}: {what} record has an invalid key size")
    if flags & 0xE0:
        raise cv.Invalid(f"bond {idx}: {what} record has unknown flag bits")
    if not flags & 0x07:
        raise cv.Invalid(f"bond {idx}: {what} record contains no key")


def _bonds(value):
    value = cv.string_strict(value).strip()
    if not _BONDS_RE.match(value):
        raise cv.Invalid(
            "bonds must be the 'v1;...' text after 'SHARED_BONDS: ' from the export "
            "log line (is it truncated? raise logger: tx_buffer_size)"
        )
    # The format matches; now repeat the checks the firmware does at boot, so
    # `esphome config` rejects everything the firmware would refuse to import.
    peers = set()
    slots = set()
    for idx, bond in enumerate(value[3:].split(";")):
        slot, peer_hex, our_hex = bond.split(":")
        peer, our = bytes.fromhex(peer_hex), bytes.fromhex(our_hex)
        _check_record(peer, idx, "peer")
        _check_record(our, idx, "own")
        if peer[:7] != our[:7]:
            raise cv.Invalid(
                f"bond {idx}: peer and own record belong to different addresses"
            )
        if peer[:7] in peers:
            raise cv.Invalid(f"bond {idx} repeats an earlier peer address")
        peers.add(peer[:7])
        if slot in slots:
            raise cv.Invalid(f"bond {idx} repeats slot {slot}")
        slots.add(slot)
    return value


def _shared_identity(value):
    value = SHARED_IDENTITY_SCHEMA(value or {})
    if not value:
        _LOGGER.warning(
            "shared_identity is empty and does nothing; set bt_address and/or bonds"
        )
    elif CONF_BONDS in value and CONF_BT_ADDRESS not in value:
        _LOGGER.warning(
            "shared_identity has bonds but no bt_address: the imported bonds only "
            "work if this bridge already uses the address they were made for"
        )
    return value


SHARED_IDENTITY_SCHEMA = cv.Schema(
    {
        cv.Optional(CONF_BT_ADDRESS): _bt_address,
        cv.Optional(CONF_BONDS): _bonds,
    }
)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(BoschEbikeLdiDual),
        cv.Optional(CONF_DEVICE_NAME, default="HA eBike Bridge"): cv.string,
        cv.Optional(CONF_SHARED_IDENTITY): _shared_identity,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_device_name(config[CONF_DEVICE_NAME]))

    if CONF_SHARED_IDENTITY in config:
        shared = config[CONF_SHARED_IDENTITY]
        if CONF_BT_ADDRESS in shared:
            cg.add(var.set_shared_bt_address(*shared[CONF_BT_ADDRESS].parts))
        if CONF_BONDS in shared:
            cg.add(var.set_shared_bonds(shared[CONF_BONDS]))

    # ESP-IDF only - NimBLE is the host stack we depend on
    cg.add_build_flag("-DBOSCH_EBIKE_LDI_DUAL_NIMBLE")

    # Issue #81: keep the ESP-IDF "bt" component in the build on ESPHome
    # versions that exclude it by default. No-op on older ESPHome.
    if request_bluetooth is not None:
        request_bluetooth()
