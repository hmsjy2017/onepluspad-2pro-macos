#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a temporary v2 image containing the pinned Ubuntu boot and a small Erhai UEFI shim."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import tomllib

REPO = Path(__file__).resolve().parents[1]
PAGE = 4096


def align(size, alignment=PAGE):
    return (size + alignment - 1) // alignment * alignment


def need(condition, message):
    if not condition:
        raise ValueError(message)


def u32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def u64(data, offset):
    return struct.unpack_from('<Q', data, offset)[0]


def text_field(data):
    return data.partition(b'\0')[0]


def linux_cmdline(released, extra):
    if not extra:
        return released
    need(extra.isascii() and extra.isprintable() and extra == extra.strip(),
         'Expected printable Linux arguments without leading or trailing whitespace')
    return released + b' ' + extra.encode('ascii')


def read_v4(path):
    with path.open('rb') as f:
        header = f.read(PAGE)
        need(header[:8] == b'ANDROID!' and u32(header, 40) == 4 and u32(header, 20) == 1584,
             f'{path.name}: expected Android v4')
        k, r = struct.unpack_from('<II', header, 8)
        kernel = f.read(k)
        f.seek(PAGE + align(k))
        ramdisk = f.read(r)
        need(len(kernel) == k and len(ramdisk) == r, f'{path.name}: short image')
    return header, kernel, ramdisk


def linux_inputs(package, work):
    subprocess.run(['dpkg-deb', '-x', package, work / 'package'], check=True)
    release, = (work / 'package/usr/lib/erhai/boot').iterdir()
    meta = json.loads((release / 'meta.json').read_text())
    boot, linux, boot_ram = read_v4(release / 'boot.img')
    init, init_kernel, generic = read_v4(release / 'init_boot.img')
    need(not boot_ram and not init_kernel and not text_field(init[44:1580]), 'Unexpected Ubuntu init_boot layout')
    with (release / 'vendor_boot.img').open('rb') as f:
        vendor = f.read(PAGE)
        need(vendor[:8] == b'VNDRBOOT' and u32(vendor, 8) == 4 and u32(vendor, 12) == PAGE,
             'Expected vendor_boot v4 with 4 KiB pages')
        size = u32(vendor, 24)
        header_bytes, dtb_bytes, dt_addr, table_bytes, count, entry_size, config_bytes = struct.unpack_from(
            '<IIQIIII', vendor, 2096)
        need(header_bytes == 2128 and count == 1 and table_bytes == entry_size == 108 and config_bytes == 0,
             'Expected one platform ramdisk and empty static vendor bootconfig')
        ramdisk = f.read(size)
        f.seek(align(header_bytes) + align(size))
        dtb = f.read(dtb_bytes)
        f.seek(align(header_bytes) + align(size) + align(dtb_bytes))
        entry = f.read(entry_size)
        need(struct.unpack_from('<III', entry) == (size, 0, 1), 'Unexpected vendor ramdisk fragment')
    hashes = meta['inputs_sha256']
    for data, name in [(linux, 'Image'), (ramdisk, 'initramfs.cpio.gz'), (generic, 'init_boot-ramdisk.cpio.gz'),
                       (dtb, 'sm8750-erhai.dtb')]:
        need(hashlib.sha256(data).hexdigest() == hashes[name], f'{name} does not match the kernel package manifest')
    cmdline = b' '.join(s for s in (text_field(boot[44:1580]), text_field(vendor[28:2076])) if s)
    need(cmdline.decode() == meta['cmdline'], 'Linux command line differs from the released manifest')
    addresses = (u32(vendor, 16), u32(vendor, 20), u32(vendor, 2076), dt_addr)
    return linux, ramdisk + generic, dtb, cmdline, u32(boot, 16), addresses, meta['avb']['partitions']['boot']['partition_size']


def macos_shim(path):
    with path.open('rb') as f:
        header = f.read(PAGE)
        need(header[:8] == b'ANDROID!' and u32(header, 40) == 2 and u32(header, 36) == PAGE,
             'Expected an Android v2 Erhai UEFI boot image')
        need(u32(header, 16) == 0 and u32(header, 24) == 0, 'UEFI payload must be entirely in the kernel field')
        kernel = f.read(u32(header, 8))
    need(len(kernel) == u32(header, 8) and kernel[56:60] == b'ARMd' and u64(kernel, 16) == len(kernel),
         'Unexpected embedded BootShim header')
    return kernel


def selector_defines(board_doc, gop_doc, offset, code1):
    config = board_doc['boot']['selector']
    inp = board_doc['input']
    gop_u32 = gop_doc['arm-io']['gop-display']['u32']
    gop_u64 = gop_doc['arm-io']['gop-display']['u64']
    return [
        '-DSELECTOR_FREESTANDING=1',
        f'-DPMSG_BASE={config["pmsg_base"]:#x}ULL',
        f'-DPMSG_SIZE={config["pmsg_size"]}u',
        f'-DKERNEL_LOAD={config["kernel_load"]:#x}ULL',
        f'-DINITRD_TOP={config["initrd_top"]:#x}ULL',
        f'-DDTB_WINDOW={config["dtb_window"]:#x}u',
        f'-DBOARD_COMPATIBLE="{config["board_compatible"]}"',
        f'-DTIMEOUT_SECONDS={config["timeout_seconds"]}u',
        f'-DSPMI_CORE_BASE={config["spmi_core"]:#x}ULL',
        f'-DSPMI_CONFIG_BASE={config["spmi_config"]:#x}ULL',
        f'-DSPMI_OBSERVER_BASE={config["spmi_observer"]:#x}ULL',
        f'-DPON_PPID={inp["pon_ppid"]:#x}u',
        f'-DPON_POWER_BIT={inp["pon_power_bit"]:#x}u',
        f'-DPON_VOL_UP_BIT={inp["pon_vol_up_bit"]:#x}u',
        f'-DPON_VOL_DOWN_BIT={inp["pon_vol_down_bit"]:#x}u',
        f'-DGPIO_PPID={inp["gpio_ppid"]:#x}u',
        f'-DGPIO_VOL_DOWN_BIT={inp["gpio_vol_down_bit"]:#x}u',
        f'-DGPIO_VOL_UP_BIT={inp["gpio_vol_up_bit"]:#x}u',
        f'-DPANEL_FB_BASE={gop_u64["framebuffer-base"]:#x}ULL',
        f'-DPANEL_FB_SIZE={gop_u64["framebuffer-size"]:#x}ULL',
        f'-DPANEL_WIDTH={gop_u32["framebuffer-width"]}u',
        f'-DPANEL_HEIGHT={gop_u32["framebuffer-height"]}u',
        f'-DPANEL_STRIDE={gop_u32["framebuffer-stride"]}u',
        f'-DSELECTOR_OFFSET={offset}',
        f'-DLINUX_CODE1={code1:#x}',
    ]


SELECTOR_SOURCES = ('Entry.S', 'Request.c', 'Fdt.c', 'Input.c', 'Ui.c', 'Selector.c')


def native_build():
    work = Path('/work')
    source = REPO / 'boot/select'
    board_doc = tomllib.loads((REPO / 'boards/erhai/board.toml').read_text())
    gop_doc = tomllib.loads((REPO / 'boards/erhai/gop.toml').read_text())
    info = json.loads((work / 'layout.json').read_text())
    defines = selector_defines(board_doc, gop_doc, info['offset'], info['code1'])
    objects = []
    for name in SELECTOR_SOURCES:
        out_obj = work / (name + '.o')
        subprocess.run(['clang', '--target=aarch64-none-elf', '-O2', '-fpie', '-fvisibility=hidden',
                        '-fno-jump-tables', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-mgeneral-regs-only',
                        '-mstrict-align', '-Wall', '-Wextra', '-Werror', *defines,
                        '-c', source / name, '-o', out_obj], check=True)
        objects.append(out_obj)
    elf = work / 'selector.elf'
    subprocess.run(['ld.lld', '--no-undefined', '--defsym', f'SELECTOR_IMAGE_OFFSET={info["offset"]}',
                    '-T', source / 'Selector.ld', *objects, '-o', elf], check=True)
    subprocess.run(['llvm-objcopy', '-O', 'binary', elf, work / 'selector.bin'], check=True)
    lines = subprocess.check_output(['llvm-nm', '-n', elf], text=True)
    (work / 'symbols').write_text(lines)
    boot = runpy.run_path(str(REPO / 'tools/boot-build-kc.py'))
    (work / 'combined.dtb').write_bytes(boot['abl_dtb'](work / 'linux.dtb', work, True))


def combined_kernel(linux, shim, work):
    need(linux[56:60] == b'ARMd' and u64(linux, 8) == 0 and u64(linux, 16) >= len(linux),
         'Expected the pinned uncompressed arm64 Linux Image')
    span = u64(linux, 16)
    code1 = u32(linux, 4)
    need(code1 >> 26 == 0b000101, 'Linux code1 must be an AArch64 B instruction')
    immediate = (code1 & 0x03ffffff) << 2
    target = 4 + (immediate - (1 << 28) if immediate & (1 << 27) else immediate)
    need(64 <= target < len(linux), 'Original Linux branch points outside the kernel')
    offset = align(span)
    symbols = {name: int(addr, 16) for addr, _, name in (line.split() for line in (work / 'symbols').read_text().splitlines())}
    selector = (work / 'selector.bin').read_bytes()
    mac = offset + symbols['__mac_entry']
    need(symbols['_start'] == 0 and len(selector) <= symbols['__stack_end'] <= mac - offset and mac % (2 << 20) == 0,
         'Invalid selector, stack or BootShim placement')
    displacement = offset - 4
    need(displacement % 4 == 0 and displacement < 1 << 27, 'Selector outside arm64 branch range')
    result = bytearray(mac + len(shim))
    result[:len(linux)] = linux
    result[offset:offset + len(selector)] = selector
    result[mac:] = shim
    struct.pack_into('<I', result, 4, 0x14000000 | (displacement >> 2))
    struct.pack_into('<Q', result, 16, len(result))
    restored = bytearray(result[:len(linux)])
    struct.pack_into('<I', restored, 4, code1)
    struct.pack_into('<Q', restored, 16, span)
    need(restored == linux and not any(result[len(linux):span]), 'Original Linux image or BSS differs')
    return result, dict(linux_entry=target, linux_bytes=len(linux), linux_span=span, selector_offset=offset,
                        selector_bytes=len(selector), stack_end=offset + symbols['__stack_end'], macos_offset=mac,
                        macos_bytes=len(shim), arm64_image_bytes=len(result))


def write_v2(path, kernel, ramdisk, dtb, cmdline, version, addr, limit):
    need(len(cmdline) < 512, 'Linux command line exceeds the 511-byte primary v2 field')
    ka, ra, tags, da = addr
    header = bytearray(PAGE)
    struct.pack_into('<8s10I', header, 0, b'ANDROID!', len(kernel), ka, len(ramdisk), ra, 0, 0, tags, PAGE, 2, version)
    header[64:64 + len(cmdline)] = cmdline
    digest = hashlib.sha1()
    for data in (kernel, ramdisk, b'', b'', dtb):
        digest.update(data)
        digest.update(struct.pack('<I', len(data)))
    header[576:596] = digest.digest()
    struct.pack_into('<IIQ', header, 1644, 1660, len(dtb), da)
    actual = PAGE + sum(align(len(data)) for data in (kernel, ramdisk, dtb))
    need(actual <= limit, f'Combined image ({actual} bytes) exceeds the released boot capacity ({limit})')
    with path.open('xb') as out:
        out.write(header)
        for data in (kernel, ramdisk, dtb):
            out.write(data)
            out.write(bytes(-len(data) % PAGE))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--inputs', type=Path, required=True, help='optional local download cache used by tools/build')
    p.add_argument('--macos-image', type=Path, required=True, help='small Erhai probe or ESP-loader v2 image')
    kernel_source = p.add_mutually_exclusive_group()
    kernel_source.add_argument('--linux-output', type=Path, help='Linux build cache (default: linux/ beside the combined image)')
    kernel_source.add_argument('--linux-image', type=Path, help='use an existing arm64 Image matching the Linux build lock')
    p.add_argument('--linux-extra-cmdline', default='', help='append diagnostic arguments to the released Linux command line')
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    output = args.output.resolve()
    need(not output.is_relative_to(REPO), 'Build outside the source repository')
    need(output != args.macos_image.resolve(), 'Choose a separate output file for the combined image')
    need(not output.exists() or output.is_file(), 'The combined image must be a regular file')
    output.parent.mkdir(parents=True, exist_ok=True)
    build = runpy.run_path(str(REPO / 'tools/build'))
    inputs = args.inputs.resolve()
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        work = Path(tmp)
        for name in ('linux_boot', 'dtc', 'libfdt'):
            pin = build['PIN'][name]
            path = work / pin['filename']
            build['stage_file'](pin, inputs, path)
            if name != 'linux_boot':
                subprocess.run(['dpkg-deb', '-x', path, work / 'tools'], check=True)
        linux, ramdisk, dtb, cmdline, version, addresses, limit = linux_inputs(work / build['PIN']['linux_boot']['filename'], work)
        builder = runpy.run_path(str(REPO / 'tools/boot-build-linux.py'))
        release = builder['PIN']['release']
        if args.linux_image:
            image_path = args.linux_image.resolve()
        else:
            cache = (args.linux_output or output.parent / 'linux').resolve()
            need(not cache.is_relative_to(REPO), 'Build Linux outside the source repository')
            image_path = builder['build_image'](inputs, cache, linux)
        linux = image_path.read_bytes()
        need(hashlib.sha256(linux).hexdigest() == release['image_sha256'], 'Linux Image differs from the build lock')
        cmdline = linux_cmdline(cmdline, args.linux_extra_cmdline)
        (work / 'linux.dtb').write_bytes(dtb)
        (work / 'layout.json').write_text(json.dumps(dict(offset=align(u64(linux, 16)), code1=u32(linux, 4))))
        image = build['container_image'](inputs, work)
        subprocess.run(['docker', 'run', '--rm', '--network', 'none', '--platform', 'linux/amd64',
                        '--memory', '14g', '--memory-swap', '20g', '--cpus', str(min(8, os.cpu_count() or 1)), '--user', f'{os.getuid()}:{os.getgid()}',
                        '-v', f'{work}:/work', '-v', f'{REPO}:/project:ro', '-w', '/work', '-e', 'HOME=/work',
                        '-e', 'PYTHONDONTWRITEBYTECODE=1', '-e', 'LD_LIBRARY_PATH=/work/tools/usr/lib/x86_64-linux-gnu',
                        '-e', 'PATH=/work/tools/usr/bin:/usr/lib/llvm-21/bin:/usr/bin:/bin',
                        image, 'python3', '-c', 'import runpy;runpy.run_path("/project/tools/boot-build-coexist.py")["native_build"]()'],
                       check=True)
        kernel, layout = combined_kernel(linux, macos_shim(args.macos_image), work)
        candidate = work / 'combined.img'
        config = tomllib.loads((REPO / 'boards/erhai/board.toml').read_text())['boot']['selector']
        dtb = (work / 'combined.dtb').read_bytes()
        # Estimate the span of the packaged bytes. ABL may extend the delivered
        # initrd at runtime. The actual size is published in /chosen by ABL.
        initrd_start = config['initrd_top'] - align(len(ramdisk))
        dtb_start = initrd_start - config['dtb_window']
        need(config['kernel_load'] + len(kernel) <= dtb_start and len(dtb) <= config['dtb_window'],
             'Payloads overlap in the board ABL boot window')
        layout.update(kernel_load=config['kernel_load'], file_only_dtb_start=dtb_start,
                      file_only_initrd_start=initrd_start, file_only_initrd_end=initrd_start + len(ramdisk))
        write_v2(candidate, kernel, ramdisk, dtb, cmdline, version, addresses, limit)
        with candidate.open('rb') as stream:
            checksum = hashlib.file_digest(stream, 'sha256').hexdigest()
        layout.update(linux_image_sha256=release['image_sha256'], kernelrelease=release['kernelrelease'],
                      ramdisk_bytes=len(ramdisk), image_bytes=candidate.stat().st_size,
                      cmdline=cmdline.decode(), sha256=checksum)
        candidate.replace(output)
        print(json.dumps(layout, indent=2))
        print(output)


if __name__ == '__main__':
    main()
