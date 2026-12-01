#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the compiled selector against pmsg requests, FDT discovery, SPMI keys, menu timing, UI rendering and AArch64 ELF constraints."""
import ctypes
from pathlib import Path
import random
import re
import runpy
import shutil
import struct
import subprocess
import tempfile
import tomllib
import zlib

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
BOARD_DOC = tomllib.loads((REPO / 'boards/erhai/board.toml').read_text())
GOP_DOC = tomllib.loads((REPO / 'boards/erhai/gop.toml').read_text())
BOARD = BOARD_DOC['boot']['selector']
INPUT = BOARD_DOC['input']
GOP_U32 = GOP_DOC['arm-io']['gop-display']['u32']
GOP_U64 = GOP_DOC['arm-io']['gop-display']['u64']
SIZE = BOARD['pmsg_size']
HEADER = 12
CAPACITY = SIZE - HEADER
WINDOW = 18 * 64 - 1
rng = random.Random(709)
encode = runpy.run_path(str(REPO / 'tools/reboot-macos'))['payload']
coexist_tool = runpy.run_path(str(REPO / 'tools/boot-build-coexist.py'))


class SelectorFb(ctypes.Structure):
    _fields_ = [
        ('base', ctypes.c_uint64),
        ('size', ctypes.c_uint64),
        ('width', ctypes.c_uint32),
        ('height', ctypes.c_uint32),
        ('stride', ctypes.c_uint32),
        ('swap_rb', ctypes.c_uint32),
    ]


class SelectorFdtInfo(ctypes.Structure):
    _fields_ = [
        ('valid', ctypes.c_int),
        ('skip_menu', ctypes.c_int),
        ('have_fb', ctypes.c_int),
        ('fb', SelectorFb),
    ]


RD32_FN = ctypes.CFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint64)
WR32_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint32)
TICKS_FN = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_void_p)
FLUSH_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_size_t)


class SelectorIo(ctypes.Structure):
    _fields_ = [
        ('ctx', ctypes.c_void_p),
        ('rd32', RD32_FN),
        ('wr32', WR32_FN),
        ('ticks', TICKS_FN),
        ('flush', FLUSH_FN),
        ('freq', ctypes.c_uint64),
    ]


class SpmiKeys(ctypes.Structure):
    _fields_ = [
        ('pon_apid', ctypes.c_uint16),
        ('gpio_apid', ctypes.c_uint16),
        ('have_pon', ctypes.c_int),
        ('have_gpio', ctypes.c_int),
    ]


def full_record(record):
    pair = record + bytes(n ^ 0xff for n in record)
    return (pair * ((CAPACITY + len(pair) - 1) // len(pair)))[:CAPACITY]


def build_fdt(root_props=None, children=None):
    """Build a minimal compliant FDT v17 binary from nested dicts."""
    strings = bytearray()
    str_offsets = {}

    def intern(name):
        if name not in str_offsets:
            str_offsets[name] = len(strings)
            strings.extend(name.encode('ascii') + b'\x00')
        return str_offsets[name]

    struct_buf = bytearray()

    def emit_node(name, props, subnodes):
        struct_buf.extend(struct.pack('>I', 1))
        raw_name = name.encode('ascii') + b'\x00'
        struct_buf.extend(raw_name + b'\x00' * ((-len(raw_name)) % 4))
        for k, v in (props or {}).items():
            struct_buf.extend(struct.pack('>III', 3, len(v), intern(k)))
            struct_buf.extend(v + b'\x00' * ((-len(v)) % 4))
        for sub_name, (sub_props, sub_children) in (subnodes or {}).items():
            emit_node(sub_name, sub_props, sub_children)
        struct_buf.extend(struct.pack('>I', 2))

    emit_node('', root_props, children)
    struct_buf.extend(struct.pack('>I', 9))

    off_rsvmap = 40
    rsvmap = b'\x00' * 16
    off_struct = off_rsvmap + len(rsvmap)
    off_strings = off_struct + len(struct_buf)
    totalsize = off_strings + len(strings)
    hdr = struct.pack('>10I', 0xd00dfeed, totalsize, off_struct, off_strings, off_rsvmap,
                      17, 16, 0, len(strings), len(struct_buf))
    return hdr + rsvmap + bytes(struct_buf) + bytes(strings)


def u32_be(v):
    return struct.pack('>I', v)


def reg64(base, size):
    return struct.pack('>QQ', base, size)


class FakeSpmiModel:
    def __init__(self, freq=19_200_000):
        self.freq = freq
        self.now = 1_000_000
        self.core_ver = 0x70010000
        self.apids = {
            5: (0x013, 2),   # non-zero owner PON
            12: (0x013, 0),  # EE 0 owner PON (preferred)
            27: (0x18d, 0),  # PM8550 GPIO6
        }
        self.pon_rt = 0x00
        self.gpio_rt = 0x01  # active-low GPIO6 released = 1
        self.cmd_writes = []
        self.illegal_writes = []
        self.flushes = []
        self.transient_errors = 0
        self.denied = False
        self.hang = False
        self.schedule = []  # sorted list of (tick, keys_mask)
        self._pending_apid = None
        self._pending_reg = None

    def set_keys(self, mask):
        self.pon_rt = 0
        self.gpio_rt = INPUT['gpio_vol_down_bit'] | INPUT['gpio_vol_up_bit'] or 0x01
        if mask & 1:
            self.pon_rt |= INPUT['pon_power_bit']
        if mask & 2:
            self.pon_rt |= INPUT['pon_vol_up_bit']
            if INPUT['gpio_vol_up_bit']:
                self.gpio_rt &= ~INPUT['gpio_vol_up_bit']
        if mask & 4:
            self.pon_rt |= INPUT['pon_vol_down_bit']
            if INPUT['gpio_vol_down_bit']:
                self.gpio_rt &= ~INPUT['gpio_vol_down_bit']

    def _sync_schedule(self):
        while self.schedule and self.now >= self.schedule[0][0]:
            _, mask = self.schedule.pop(0)
            self.set_keys(mask)

    def rd32(self, _ctx, addr):
        self.now += 20  # ~1 us per MMIO read
        self._sync_schedule()
        core = BOARD['spmi_core']
        cfg = BOARD['spmi_config']
        obs = BOARD['spmi_observer']
        if addr == core + 0x0000:
            return self.core_ver
        if addr == core + 0x0004:
            return 64
        if core + 0x2000 <= addr < core + 0x2000 + 64 * 4:
            apid = (addr - (core + 0x2000)) // 4
            if apid in self.apids:
                ppid, _ = self.apids[apid]
                return (ppid << 8) | 0x80000000
            return 0
        if cfg <= addr < cfg + 64 * 4:
            apid = (addr - cfg) // 4
            if apid in self.apids:
                return self.apids[apid][1]
            return 0
        if obs <= addr < obs + 64 * 0x20:
            apid = (addr - obs) // 0x20
            off = (addr - obs) % 0x20
            if off == 0x08:
                if self.denied:
                    return 0x04
                if self.hang:
                    return 0x00
                if self.transient_errors > 0:
                    self.transient_errors -= 1
                    return 0x02
                return 0x01 if self._pending_apid == apid else 0x00
            if off == 0x18 and self._pending_apid == apid:
                ppid = self.apids[apid][0]
                if self._pending_reg == 0x10:
                    return self.pon_rt if ppid == INPUT['pon_ppid'] else self.gpio_rt
                return 0
        return 0

    def wr32(self, _ctx, addr, val):
        self.now += 20
        self._sync_schedule()
        obs = BOARD['spmi_observer']
        if obs <= addr < obs + 64 * 0x20 and (addr - obs) % 0x20 == 0x00:
            apid = (addr - obs) // 0x20
            self._pending_apid = apid
            self._pending_reg = (val >> 4) & 0xff
            self.cmd_writes.append((apid, val))
        else:
            self.illegal_writes.append((addr, val))

    def ticks(self, _ctx):
        # Advance virtual time smoothly when polled in wait loops (~0.25 ms per poll).
        self.now += self.freq // 4000
        self._sync_schedule()
        return self.now

    def flush(self, _ctx, addr, size):
        self.flushes.append((addr, size))

    def make_io(self):
        self._cb_rd = RD32_FN(self.rd32)
        self._cb_wr = WR32_FN(self.wr32)
        self._cb_tk = TICKS_FN(self.ticks)
        self._cb_fl = FLUSH_FN(self.flush)
        return SelectorIo(None, self._cb_rd, self._cb_wr, self._cb_tk, self._cb_fl, self.freq)


def check_aarch64_elf(work):
    clang = shutil.which('clang')
    lld = shutil.which('ld.lld')
    objcopy = shutil.which('llvm-objcopy') or shutil.which('aarch64-linux-gnu-objcopy')
    nm = shutil.which('llvm-nm') or shutil.which('aarch64-linux-gnu-nm')
    readobj = shutil.which('llvm-readobj') or shutil.which('aarch64-linux-gnu-readelf')
    objdump = shutil.which('llvm-objdump') or shutil.which('aarch64-linux-gnu-objdump')
    assert clang and lld and objcopy and nm and readobj and objdump, 'Missing AArch64 LLVM/binutils verification tools'

    offset = 0x3180000
    defines = coexist_tool['selector_defines'](BOARD_DOC, GOP_DOC, offset, 0x1486a83b)
    objs = []
    for name in coexist_tool['SELECTOR_SOURCES']:
        out_o = work / (name + '.aarch64.o')
        subprocess.run([clang, '--target=aarch64-none-elf', '-O2', '-fpie', '-fvisibility=hidden',
                        '-fno-jump-tables', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                        '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-mgeneral-regs-only',
                        '-mstrict-align', '-Wall', '-Wextra', '-Werror', *defines,
                        '-c', HERE / name, '-o', out_o], check=True)
        objs.append(out_o)
    elf = work / 'selector.elf'
    raw_bin = work / 'selector.bin'
    subprocess.run([lld, '--no-undefined', '--defsym', f'SELECTOR_IMAGE_OFFSET={offset}',
                    '-T', HERE / 'Selector.ld', *objs, '-o', elf], check=True)
    subprocess.run([objcopy, '-O', 'binary', elf, raw_bin], check=True)

    syms = {n: int(a, 16) for a, _, n in (l.split() for l in subprocess.check_output([nm, '-n', elf], text=True).splitlines())}
    assert syms['_start'] == 0
    assert raw_bin.stat().st_size <= syms['__stack_end'] <= syms['__mac_entry']
    assert syms['__mac_entry'] == 0x80000  # 0x3200000 - 0x3180000 = 512 KiB zero-image-growth budget
    assert raw_bin.stat().st_size < 65536

    relocs = subprocess.check_output([readobj, '-r', elf], text=True)
    assert 'R_AARCH64_' not in relocs

    disasm = subprocess.check_output([objdump, '-d', elf], text=True)
    assert not re.search(r'\b[qv](?:[0-9]|[12][0-9]|3[01])\b', disasm), 'Selector must not touch FP/SIMD registers'
    return raw_bin.stat().st_size


def run():
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        harness = work / 'harness.c'
        harness.write_text('''
#include <stdint.h>
#include <stddef.h>
int fail, calls, cpu_ok_val = 1;
uint64_t counter_val = 0, freq_val = 19200000ULL;
uint8_t host_pmsg_zone[%d];

void selector_flush(volatile uint8_t *p, size_t n) {
    ++calls;
    if (fail && n > 0) p[n - 1] = 1;
}
int selector_cpu_ok(void) { return cpu_ok_val; }
uint64_t selector_counter(void) { counter_val += 4800; return counter_val; }
uint64_t selector_frequency(void) { return freq_val; }
uintptr_t host_pmsg_addr(void) { return (uintptr_t)host_pmsg_zone; }
''' % SIZE)

        defines = [
            '-DPMSG_BASE=host_pmsg_addr()',
            f'-DPMSG_SIZE={SIZE}u',
            f'-DKERNEL_LOAD={BOARD["kernel_load"]:#x}ULL',
            f'-DINITRD_TOP={BOARD["initrd_top"]:#x}ULL',
            f'-DDTB_WINDOW={BOARD["dtb_window"]:#x}u',
            f'-DBOARD_COMPATIBLE="{BOARD["board_compatible"]}"',
            f'-DTIMEOUT_SECONDS={BOARD["timeout_seconds"]}u',
            f'-DSPMI_CORE_BASE={BOARD["spmi_core"]:#x}ULL',
            f'-DSPMI_CONFIG_BASE={BOARD["spmi_config"]:#x}ULL',
            f'-DSPMI_OBSERVER_BASE={BOARD["spmi_observer"]:#x}ULL',
            f'-DPON_PPID={INPUT["pon_ppid"]:#x}u',
            f'-DPON_POWER_BIT={INPUT["pon_power_bit"]:#x}u',
            f'-DPON_VOL_UP_BIT={INPUT["pon_vol_up_bit"]:#x}u',
            f'-DPON_VOL_DOWN_BIT={INPUT["pon_vol_down_bit"]:#x}u',
            f'-DGPIO_PPID={INPUT["gpio_ppid"]:#x}u',
            f'-DGPIO_VOL_DOWN_BIT={INPUT["gpio_vol_down_bit"]:#x}u',
            f'-DGPIO_VOL_UP_BIT={INPUT["gpio_vol_up_bit"]:#x}u',
            f'-DPANEL_FB_BASE={GOP_U64["framebuffer-base"]:#x}ULL',
            f'-DPANEL_FB_SIZE={GOP_U64["framebuffer-size"]:#x}ULL',
            f'-DPANEL_WIDTH={GOP_U32["framebuffer-width"]}u',
            f'-DPANEL_HEIGHT={GOP_U32["framebuffer-height"]}u',
            f'-DPANEL_STRIDE={GOP_U32["framebuffer-stride"]}u',
        ]
        host_hdr = work / 'host_decl.h'
        host_hdr.write_text('#include <stdint.h>\nuintptr_t host_pmsg_addr(void);\n')
        lib = work / 'selector_host.so'
        subprocess.run(['cc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-include', str(host_hdr), *defines,
                        HERE / 'Request.c', HERE / 'Fdt.c', HERE / 'Input.c',
                        HERE / 'Ui.c', HERE / 'Selector.c', harness, '-o', lib], check=True)

        obj = ctypes.CDLL(str(lib))
        array = ctypes.c_ubyte * SIZE
        obj.consume_request.argtypes = [ctypes.POINTER(ctypes.c_ubyte), ctypes.c_size_t]
        obj.consume_request.restype = ctypes.c_int
        obj.selector_parse_fdt.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(SelectorFdtInfo)]
        obj.selector_parse_fdt.restype = ctypes.c_int
        obj.spmi_keys_init.argtypes = [ctypes.POINTER(SelectorIo), ctypes.POINTER(SpmiKeys)]
        obj.spmi_keys_init.restype = ctypes.c_int
        obj.spmi_keys_sample.argtypes = [ctypes.POINTER(SelectorIo), ctypes.POINTER(SpmiKeys), ctypes.POINTER(ctypes.c_uint8)]
        obj.spmi_keys_sample.restype = ctypes.c_int
        obj.selector_run_menu.argtypes = [ctypes.POINTER(SelectorIo), ctypes.POINTER(SpmiKeys),
                                          ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(SelectorFb), ctypes.c_uint32]
        obj.selector_run_menu.restype = ctypes.c_int
        obj.selector_entry.argtypes = [ctypes.c_void_p]
        obj.selector_entry.restype = ctypes.c_int

        calls = ctypes.c_int.in_dll(obj, 'calls')
        fail = ctypes.c_int.in_dll(obj, 'fail')
        counter_val = ctypes.c_uint64.in_dll(obj, 'counter_val')
        host_zone = (ctypes.c_ubyte * SIZE).in_dll(obj, 'host_pmsg_zone')

        # 1. Retained pmsg request decoding & one-time consumption.
        def check_pmsg(ring, requested, damaged=False, fault=False):
            raw = bytearray(rng.randbytes(HEADER) + ring)
            if damaged:
                for start in (HEADER, HEADER + CAPACITY // 2):
                    for bit in rng.sample(range(8 * WINDOW), round(.04 * 8 * WINDOW)):
                        raw[start + bit // 8] ^= 1 << (bit % 8)
            before = bytes(raw)
            buf = array.from_buffer(raw)
            calls.value = 0
            fail.value = int(fault)
            assert bool(obj.consume_request(buf, SIZE)) == (requested and not fault)
            assert calls.value == int(requested)
            if requested and not fault:
                assert raw[:4] == before[:4] and not any(raw[4:])
                assert obj.consume_request(buf, SIZE) == 0 and calls.value == 1
            elif not requested:
                assert raw == before

        valid = encode(CAPACITY, bytes(range(16)))
        for offset in (0, CAPACITY // 2, CAPACITY - WINDOW, CAPACITY - 64):
            for phase in range(64):
                pos = (offset + phase) % CAPACITY
                ring = valid[pos:] + valid[:pos]
                check_pmsg(ring, True)
                check_pmsg(ring, True, damaged=True)
        original = valid[:32]
        check_pmsg(bytes(CAPACITY), False)
        check_pmsg(rng.randbytes(CAPACITY), False)
        check_pmsg(full_record(original[:-1] + bytes([original[-1] ^ 1])), False)
        for pos in (8, 9):
            altered = bytearray(original[:-4])
            altered[pos] += 1
            check_pmsg(full_record(bytes(altered) + struct.pack('<I', zlib.crc32(altered))), False)
        other = encode(CAPACITY, b'x' * 16)
        check_pmsg(valid[:CAPACITY // 2] + other[CAPACITY // 2:], False)
        check_pmsg(valid, True, fault=True)

        # Verify selector_entry returns SELECT_MACOS immediately (0 timer ticks) when pmsg request is present.
        fail.value = 0
        calls.value = 0
        counter_val.value = 777
        ctypes.memmove(host_zone, b'RAMO' + b'\x00' * 8 + valid, SIZE)
        assert obj.selector_entry(None) == 1
        assert counter_val.value == 777 and calls.value == 1
        assert not any(bytes(host_zone)[4:])

        # 2. FDT parser checks (simple-framebuffer, splash_region, board fallback, charger/recovery skip, overlap rejection).
        def parse_blob(blob):
            aligned = (ctypes.c_ubyte * (len(blob) + 8))()
            addr = ctypes.addressof(aligned)
            pad = (-addr) % 8
            ctypes.memmove(addr + pad, blob, len(blob))
            info = SelectorFdtInfo()
            ok = obj.selector_parse_fdt(ctypes.c_void_p(addr + pad), BOARD['dtb_window'], ctypes.byref(info))
            return bool(ok), info

        # Tier 1: simple-framebuffer via memory-region phandle with BGR swap format.
        fdt_sfb = build_fdt(
            root_props={'#address-cells': u32_be(2), '#size-cells': u32_be(2),
                        'compatible': b'vendor,test\x00'},
            children={
                'reserved-memory': (
                    {'#address-cells': u32_be(2), '#size-cells': u32_be(2)},
                    {'framebuffer@e0000000': ({'phandle': u32_be(42), 'reg': reg64(0xe0000000, 0x1000000)}, {})},
                ),
                'chosen': (
                    {'bootargs': b'console=tty0 quiet\x00'},
                    {'framebuffer0': ({
                        'compatible': b'simple-framebuffer\x00',
                        'memory-region': u32_be(42),
                        'width': u32_be(1280),
                        'height': u32_be(800),
                        'stride': u32_be(5120),
                        'format': b'a8b8g8r8\x00',
                    }, {})},
                ),
            },
        )
        ok, info = parse_blob(fdt_sfb)
        assert ok and info.valid and not info.skip_menu and info.have_fb
        assert (info.fb.base, info.fb.width, info.fb.height, info.fb.stride, info.fb.swap_rb) == (0xe0000000, 1280, 800, 5120, 1)

        # Tier 2: /reserved-memory/splash_region injected by abl_dtb().
        fdt_splash = build_fdt(
            root_props={'#address-cells': u32_be(2), '#size-cells': u32_be(2), 'compatible': b'qcom,sm8750\x00'},
            children={
                'memory@80000000': ({'device_type': b'memory\x00', 'reg': reg64(0x100000000, 0x200000000)}, {}),
                'reserved-memory': (
                    {'#address-cells': u32_be(2), '#size-cells': u32_be(2)},
                    {'splash_region': ({'reg': reg64(0xfc800000, 0x2b00000), 'label': b'cont_splash_region\x00'}, {})},
                ),
            },
        )
        ok, info = parse_blob(fdt_splash)
        assert ok and info.have_fb and info.fb.base == 0xfc800000 and info.fb.width == 3392 and info.fb.height == 2400

        # Tier 3: Live FDT where ABL stripped splash_region but root compatible is oneplus,erhai.
        fdt_live = build_fdt(
            root_props={'#address-cells': u32_be(2), '#size-cells': u32_be(2),
                        'compatible': b'oneplus,erhai\x00qcom,sm8750\x00'},
            children={'memory@80000000': ({'device_type': b'memory\x00', 'reg': reg64(0x100000000, 0x200000000)}, {})},
        )
        ok, info = parse_blob(fdt_live)
        assert ok and info.have_fb and info.fb.base == 0xfc800000

        # Reject fallback if HLOS /memory claims the splash range or overlaps [KERNEL_LOAD, INITRD_TOP).
        fdt_mem_conflict = build_fdt(
            root_props={'#address-cells': u32_be(2), '#size-cells': u32_be(2),
                        'compatible': b'oneplus,erhai\x00qcom,sm8750\x00'},
            children={'memory@80000000': ({'device_type': b'memory\x00', 'reg': reg64(0xfc000000, 0x4000000)}, {})},
        )
        ok, info = parse_blob(fdt_mem_conflict)
        assert ok and not info.have_fb

        fdt_kern_overlap = build_fdt(
            root_props={'#address-cells': u32_be(2), '#size-cells': u32_be(2)},
            children={
                'reserved-memory': (
                    {'#address-cells': u32_be(2), '#size-cells': u32_be(2)},
                    {'splash_region': ({'reg': reg64(0xab000000, 0x2b00000)}, {})},
                ),
            },
        )
        ok, info = parse_blob(fdt_kern_overlap)
        assert ok and not info.have_fb

        # Bootmode skip checks.
        for mode_arg in (b'quiet oplusboot.mode=charger', b'oplusboot.mode=recovery', b'erhai.installer=1'):
            fdt_skip = build_fdt(
                root_props={'#address-cells': u32_be(2), '#size-cells': u32_be(2),
                            'compatible': b'oneplus,erhai\x00'},
                children={'chosen': ({'bootargs': mode_arg + b'\x00'}, {})},
            )
            ok, info = parse_blob(fdt_skip)
            assert ok and info.skip_menu == 1

        ok, _ = parse_blob(b'BAD!' + b'\x00' * 64)
        assert not ok

        # 3. SPMI v7 observer & Erhai button polarity tests.
        spmi = FakeSpmiModel()
        io = spmi.make_io()
        keys = SpmiKeys()
        assert obj.spmi_keys_init(ctypes.byref(io), ctypes.byref(keys)) == 1
        assert keys.pon_apid == 12 and keys.gpio_apid == 27  # preferred EE 0 owner over APID 5

        raw = ctypes.c_uint8()
        for expected in (0, 1, 2, 4, 3, 6):
            spmi.set_keys(expected)
            assert obj.spmi_keys_sample(ctypes.byref(io), ctypes.byref(keys), ctypes.byref(raw)) == 1
            assert raw.value == expected

        spmi.transient_errors = 2
        spmi.set_keys(4)
        assert obj.spmi_keys_sample(ctypes.byref(io), ctypes.byref(keys), ctypes.byref(raw)) == 1 and raw.value == 4
        assert not spmi.illegal_writes

        spmi.denied = True
        assert obj.spmi_keys_sample(ctypes.byref(io), ctypes.byref(keys), ctypes.byref(raw)) == 0
        spmi.denied = False

        # 4. Interactive menu state machine, debounce, arm-on-release, and framebuffer guard canary checks.
        def run_menu_scenario(width, height, events, timeout_s=2):
            stride = width * 4
            fb_bytes = stride * height
            canary = b'\xa5\x5a\xc3\x3c' * 256
            backing = bytearray(canary + b'\x00' * fb_bytes + canary)
            fb_type = ctypes.c_uint32 * (width * height)
            fb_ptr = fb_type.from_buffer(backing, len(canary))
            fb = SelectorFb(0xfc800000, fb_bytes, width, height, stride, 0)

            model = FakeSpmiModel()
            base_t = model.now
            if events and events[0][0] == 0.0:
                model.set_keys(events[0][1])
                events = events[1:]
            model.schedule = [(base_t + int(sec * model.freq), m) for sec, m in events]
            mio = model.make_io()
            mkeys = SpmiKeys()
            assert obj.spmi_keys_init(ctypes.byref(mio), ctypes.byref(mkeys)) == 1
            choice = obj.selector_run_menu(ctypes.byref(mio), ctypes.byref(mkeys), fb_ptr, ctypes.byref(fb), timeout_s)
            assert backing[:len(canary)] == canary and backing[-len(canary):] == canary
            for f_addr, f_size in model.flushes:
                assert 0xfc800000 <= f_addr and f_addr + f_size <= 0xfc800000 + fb_bytes
            elapsed_s = (model.now - base_t) / model.freq
            return choice, elapsed_s, bytes(backing[len(canary):-len(canary)]), model

        # 4a. Untouched timeout defaults to Ubuntu (0).
        choice, elapsed, snap_ubuntu, _ = run_menu_scenario(848, 600, [], timeout_s=2)
        assert choice == 0 and 1.95 <= elapsed <= 2.35

        # 4b. Power held from cold boot (t=0..0.6s) is ignored until released; Vol- at 0.8s selects macOS; Power tap at 1.1s confirms early!
        choice, elapsed, snap_macos, _ = run_menu_scenario(
            848, 600,
            [(0.0, 1), (0.60, 0), (0.80, 4), (0.86, 0), (1.10, 1), (1.16, 0)],
            timeout_s=5,
        )
        assert choice == 1 and 1.14 <= elapsed <= 1.45
        assert snap_macos != snap_ubuntu

        # 4c. Contact bounce (<30 ms = 1-2 samples) is ignored; Vol+ wraps macOS -> Ubuntu; chords (Power+Vol-) do not confirm.
        choice, elapsed, _, _ = run_menu_scenario(
            848, 600,
            [(0.10, 4), (0.115, 0),          # 15 ms bounce -> ignored
             (0.30, 4), (0.36, 0),           # valid Vol- -> macOS (1)
             (0.55, 5), (0.65, 0),           # Power+Vol- chord -> ignored
             (0.85, 2), (0.91, 0),           # valid Vol+ -> wraps back to Ubuntu (0)
             (1.10, 1), (1.16, 0)],          # valid Power tap -> confirms Ubuntu (0)
            timeout_s=5,
        )
        assert choice == 0 and 1.14 <= elapsed <= 1.45

        # 4d. Full-resolution Erhai panel (3392x2400, scale=4) render + Vol- select macOS + Power confirm.
        choice, _, snap_panel, panel_model = run_menu_scenario(
            3392, 2400,
            [(0.20, 4), (0.26, 0), (0.50, 1), (0.56, 0)],
            timeout_s=5,
        )
        assert choice == 1 and not panel_model.illegal_writes
        assert any(b != 0 for b in snap_panel)

        # 5. Freestanding AArch64 ELF compilation, relocation, register, and size budget checks.
        bin_bytes = check_aarch64_elf(work)
        print(f'pmsg (256 rotations + 4% bit flips), FDT (3 tiers + guards), SPMI keys, menu debounce, '
              f'HiDPI UI (3392x2400) and AArch64 ELF ({bin_bytes} B, 0 relocs, no SIMD) all passed')


if __name__ == '__main__':
    run()
