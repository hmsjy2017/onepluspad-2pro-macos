#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apply the board PDO setter extension to the pinned battery codec."""
from pathlib import Path
import sys

def prepare(destination):
    source = Path(__file__).resolve().parent / 'protocol/BatteryBattmgr.c'
    old_usb = 'if (opcode == PBM_OP_USB_SET) return property == PbmPropUsbInputLimit;'
    old_bat = 'property == PbmPropOplusChargeEnable &&'
    text = source.read_text()
    if text.count(old_usb) != 1 or text.count(old_bat) != 1:
        raise ValueError('Battery vendor-property allowlist changed')
    new_usb = (
        'if (opcode == PBM_OP_USB_SET) {\n'
        '        if (property == PbmPropUsbInputLimit) return 1;\n'
        '        return (property == 34 || property == 35 || property == 39 || property == 40 || '
        'property == 49 || property == 67) && b->layout == PbmLayoutOplus && !b->layout_assumed;\n'
        '    }'
    )
    new_bat = '(property == PbmPropOplusChargeEnable || property == 25 || property == 26 || property == 46) &&'
    destination = Path(destination)
    destination.write_text(text.replace(old_usb, new_usb).replace(old_bat, new_bat))
    return destination


if __name__ == '__main__':
    prepare(sys.argv[1])
