#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the board's PMIC GLINK battery and USB-C observer."""
import hashlib
import json
from pathlib import Path
import runpy
import tomllib

repo = Path('/project')
work = Path('/build/audio')
source = work / 'source/package'
here = Path(__file__).resolve().parent
pin = tomllib.loads((repo/'pins/power.lock.toml').read_text())
for root, files in ((here/'protocol', pin['protocol']['sha256']),
                    (source/'PianoPower', pin['publisher']['sha256'])):
    for name, digest in files.items():
        if hashlib.sha256((root/name).read_bytes()).hexdigest() != digest:
            raise SystemExit(f'Power input mismatch: {name}')
board = tomllib.loads((repo/'boards/erhai/board.toml').read_text())['power']
if board['battery_layout'] != 'oplus' or not 1 <= board['ucsi_connector'] <= 127:
    raise ValueError('Unsupported battery layout or UCSI connector')
sc = board['sc8547a']
if board['pps_apdo_max_mv'] >= board['vbus_ovp_mv'] or sc['vbus_ovp_uv'] != 10000000:
    raise ValueError('PPS voltage ceiling must stay strictly below the 10.0 V SC8547A VBUS_OVP')
(work/'ErhaiPowerBoard.h').write_text(
    '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
    f'#define ERHAI_PMIC_CHANNEL {json.dumps(board["glink_channel"])}\n'
    f'#define ERHAI_UCSI_CONNECTOR {board["ucsi_connector"]}\n'
    f'#define ERHAI_PD_INPUT_MAX_UA {board["fixed_pd_max_input_ua"]}u\n'
    f'#define ERHAI_PPS_DEFAULT {int(board["pps_enabled"])}u\n'
    f'#define ERHAI_PPS_TARGET_MV {board["pps_target_mv"]}u\n'
    f'#define ERHAI_PPS_START_MV {board["pps_start_mv"]}u\n'
    f'#define ERHAI_PPS_APDO_MIN_MV {board["pps_apdo_min_mv"]}u\n'
    f'#define ERHAI_PPS_APDO_MAX_MV {board["pps_apdo_max_mv"]}u\n'
    f'#define ERHAI_PPS_START_MA {board["pps_start_ma"]}u\n'
    f'#define ERHAI_PPS_CABLE_SAFE_MA {board["pps_cable_safe_ma"]}u\n'
    f'#define ERHAI_PPS_MAX_MA {board["pps_max_ma"]}u\n'
    f'#define ERHAI_QC_DEFAULT {int(board["qc_enabled"])}u\n'
    f'#define ERHAI_QC_TARGET_MV {board["qc_target_mv"]}u\n'
    f'#define ERHAI_DCP_5V_INPUT_UA {board["dcp_5v_input_ua"]}u\n'
    f'#define ERHAI_VBAT_MIN_MV {board["vbat_min_mv"]}u\n'
    f'#define ERHAI_VBUS_COLLAPSE_MV {board["vbus_collapse_mv"]}u\n'
    f'#define ERHAI_VBUS_OVP_MV {board["vbus_ovp_mv"]}u\n'
    f'#define ERHAI_PPS_CP_DEFAULT {int(board["pps_cp_enabled"])}u\n'
    f'#define ERHAI_SC8547_TLMM {sc["tlmm"]:#x}ULL\n'
    f'#define ERHAI_SC8547_ADDR {sc["address"]:#x}u\n'
    f'#define ERHAI_SC8547_DEVICE_ID {sc["device_id"]:#x}u\n'
    f'#define ERHAI_SC8547_MASTER_SDA {sc["master_i2c_pins"][0]}u\n'
    f'#define ERHAI_SC8547_MASTER_SCL {sc["master_i2c_pins"][1]}u\n'
    f'#define ERHAI_SC8547_SLAVE_SDA {sc["slave_i2c_pins"][0]}u\n'
    f'#define ERHAI_SC8547_SLAVE_SCL {sc["slave_i2c_pins"][1]}u\n'
    f'#define ERHAI_SC8547_IRQ_GPIO {sc["irq_gpio"]}u\n'
    f'#define ERHAI_SC8547_VBAT_OVP_UV {sc["vbat_ovp_uv"]}u\n'
    f'#define ERHAI_SC8547_IBUS_OCP_UA {sc["ibus_ocp_ua"]}u\n'
    f'#define ERHAI_SC8547_BTB_BATT_CH {sc["btb_vadc_channels"][0]:#x}u\n'
    f'#define ERHAI_SC8547_BTB_USB_CH {sc["btb_vadc_channels"][1]:#x}u\n'
    f'#define ERHAI_SC8547_BTB_HOT_MC {sc["btb_hot_mc"]}\n')
drivers = runpy.run_path(str(repo/'tools/build-support/drivers.py'))
codec = runpy.run_path(str(here/'prepare_protocol.py'))['prepare'](work/'BatteryBattmgrErhai.c')
drivers['compile_driver']('ErhaiPower',
    [here/'ErhaiPower.cpp', here/'PowerSource.cpp', codec,
     source/'PianoPower/PortEvents.c'],
    [here, here/'protocol', work, source/'include', source/'PianoPower'],
    descriptor=here/'ErhaiPower.json')
