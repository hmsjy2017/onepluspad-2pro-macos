#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the native GPU and account files, then build the configured desktop volumes."""
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import sys
import tomllib

DEFAULT_USER = 'erhai'
DEFAULT_PASSWORD = 'yzddmr6'

PROJECT = Path(__file__).resolve().parents[2]
SUPPORT = PROJECT / 'tools/build-support'
sys.path.insert(0, str(PROJECT / 'image'))
import root_inputs
BUNDLE = 'NativeAdrenoMetal.bundle'
# The project's own components live in the project image, which the boot bundle carries together with the kernel collection and
# the trust cache that names their code: a new bundle brings all three, and nothing of an earlier one is left in use. At boot each
# of these directories of the image is shown read-only over the directory of the same path (System/... of the system, every other
# of the Data volume). Such a view makes the whole directory read-only, so only directories that are the project's own or the
# sealed system's are listed. The Data volume itself holds the user's data and settings only.
PROJECT_MOUNTS = (
    'Library/Application Support/onepluspad-2pro-macos',
    'Library/Firmware/WCN7860',
    'Library/Firmware/novatek',
    'Library/GPUBundles',
    'System/Library/LaunchAgents',
    'System/Library/LaunchDaemons',
    'opt/erhai',
    'private/var/piano',
)
# Directories that the user and other software install into stay writable directories of the Data volume. A component staged for
# one of them goes to the image's own tree instead, and text files that name its path are rewritten. The third field says whether
# the old path stays as a symbolic link to the new one (image/project-links.sh makes it at boot): programs a person runs by name
# or sees in the Finder, and the script an installed Data volume's rc.server names.
RELOCATED = (
    ('usr/local/bin/', 'opt/erhai/bin/', True),
    ('usr/local/libexec/', 'opt/erhai/libexec/', False),
    ('Library/PrivilegedHelperTools/', 'opt/erhai/libexec/', False),
    ('Library/Scripts/', 'opt/erhai/libexec/', True),
    ('Applications/', 'opt/erhai/Applications/', True),
    ('Library/LaunchDaemons/', 'System/Library/LaunchDaemons/', False),
    ('Library/LaunchAgents/', 'System/Library/LaunchAgents/', False),
)
RELOCATED_LIST = 'opt/erhai/share/relocated'


def relocate(files, work):
    """Move Project files out of shared directories; returns the list image/project-links.sh reads."""
    moved = {}
    entries = {}
    for item in files:
        if item['volume'] != 'Project':
            continue
        for old, new, link in RELOCATED:
            if item['path'].startswith(old):
                target = new + item['path'][len(old):]
                moved['/' + item['path']] = '/' + target
                # An application bundle is one entry: the bundle directory.
                parts = 2 if old == 'Applications/' else None
                head = '/'.join(item['path'].split('/')[:parts])
                entries[head] = ('link' if link else 'move', new + head[len(old):])
                item['path'] = target
                break
    if any(any(c in path for c in ' \t\n') for path in entries):
        raise ValueError('relocated paths must not contain white space')
    staging = work / 'relocated'
    for index, item in enumerate(files):
        if item['volume'] != 'Project':
            continue
        data = Path(item['source']).read_bytes()
        named = [old for old in moved if old.encode() in data]
        if not named:
            continue
        if data[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
            raise ValueError(f"{item['source']} names {named[0]}, which the image holds at {moved[named[0]]}; change its source")
        # Longest first: a path may begin another.
        for old in sorted(named, key=len, reverse=True):
            data = data.replace(old.encode(), moved[old].encode())
        copy = staging / str(index) / Path(item['path']).name
        copy.parent.mkdir(parents=True, exist_ok=True)
        copy.write_bytes(data)
        item['source'] = str(copy)
    listing = staging / 'list'
    listing.parent.mkdir(parents=True, exist_ok=True)
    listing.write_text(''.join(f'{kind}\t{old}\t{new}\n' for old, (kind, new) in sorted(entries.items())))
    return listing


def save_private(path, text):
    with open(path, 'x', opener=lambda name, flags: os.open(name, flags, 0o600)) as stream:
        stream.write(text)


def firmware_entries():
    specs = PROJECT / 'drivers/soc/gpu/erhai/StockFirmware.h'
    records = re.findall(r'\{"([^"]+)",\s*(\d+),\s*\{([^}]*)\}\}', specs.read_text())
    if not records:
        raise ValueError(f'No GPU firmware entries in {specs}')
    for name, length, values in records:
        src = PROJECT / 'firmware/vendor/erhai/Adreno830' / name
        digest = bytes(int(v, 0) for v in values.split(','))
        if src.stat().st_size != int(length) or hashlib.sha256(src.read_bytes()).digest() != digest:
            raise ValueError(f'GPU firmware differs from the board pin: {src}')
        yield src, 'System/Library/Firmware/Adreno830/' + name


def touch_firmware():
    """The touch firmware at the path ErhaiTouch reads, checked against its stock pin."""
    header = (PROJECT / 'drivers/board/erhai/touch/ErhaiBoard.h').read_text()
    path, = re.findall(r'firmwarePath\[\]\s*=\s*"/(Library/Firmware/[^"]+)"', header)
    member = path.removeprefix('Library/Firmware/')
    pins = tomllib.loads((PROJECT / 'pins/vendor-firmware.lock.toml').read_text())
    pin, = [f for f in pins['file'] if f['path'] == member]
    src = PROJECT / 'firmware/vendor/erhai' / member
    data = src.read_bytes()
    if len(data) != pin['size'] or hashlib.sha256(data).hexdigest() != pin['sha256']:
        raise ValueError(f'Touch firmware differs from its pin: {src}')
    return src, path


def desktop_recipe(output, recipe, work):
    graphics = output / 'graphics'
    bundle = graphics / BUNDLE
    options = tomllib.loads(recipe.read_text()) if recipe else {}
    settings = options.get('settings', {})
    if not recipe:
        # The published default account: users log in automatically and change the password later.
        settings = dict(user=DEFAULT_USER, password=DEFAULT_PASSWORD, auto_login=True, accessibility_keyboard=True, skip_setup=True)

    files = []
    def add(source, target, volume='Project', mode=0o644):
        files.append(dict(source=str(source), path=target, volume=volume, mode=mode))

    identity = runpy.run_path(str(PROJECT / 'tools/project_identity.py'))
    identity_root = work / 'identity'
    for file in sorted(identity['stage'](identity_root).rglob('*')):
        if file.is_file():
            add(file, str(file.relative_to(identity_root)))

    wifi = output / 'wifi/install'
    entries = runpy.run_path(str(SUPPORT / 'wifi.py'))['install_entries'](wifi)
    for file, mode in entries:
        add(file, str(file.relative_to(wifi)), mode=mode)
    bt = output / 'bluetooth/install'
    bt_entries = runpy.run_path(str(SUPPORT / 'bluetooth.py'))['install_entries'](bt)
    for file, mode in bt_entries:
        add(file, str(file.relative_to(bt)), mode=mode)
    rot = output / 'rotate/install'
    rot_entries = runpy.run_path(str(SUPPORT / 'rotate.py'))['install_entries'](rot)
    for file, mode in rot_entries:
        add(file, str(file.relative_to(rot)), mode=mode)
    utilities = output / 'utilities/install'
    for file, mode in runpy.run_path(str(SUPPORT / 'utilities.py'))['install_entries'](utilities):
        add(file, str(file.relative_to(utilities)), mode=mode)
    for src, target in firmware_entries():
        add(src, target, 'SystemOS')
    add(*touch_firmware())
    for src in sorted(path for path in bundle.rglob('*') if path.is_file()):
        target = Path('Library/GPUBundles') / BUNDLE / src.relative_to(bundle)
        add(src, str(target), mode=src.stat().st_mode & 0o777)
    for name in ('adreno-firmware', 'erhai-metal-probe'):
        add(graphics / name, 'Library/PrivilegedHelperTools/' + name, mode=0o755)
    add(PROJECT / 'userland/firmware-loader/org.unixnu.adreno-firmware.plist',
        'Library/LaunchDaemons/org.unixnu.adreno-firmware.plist')
    add(PROJECT / 'image/project-links.sh', 'opt/erhai/libexec/erhai-project-links', mode=0o755)
    add(PROJECT / 'image/org.erhai.project-links.plist', 'System/Library/LaunchDaemons/org.erhai.project-links.plist')
    add(PROJECT / 'image/pmset-defaults.sh', 'opt/erhai/libexec/erhai-pmset-defaults', mode=0o755)
    add(PROJECT / 'image/org.erhai.pmset-defaults.plist', 'System/Library/LaunchDaemons/org.erhai.pmset-defaults.plist')
    # /private/etc is the administrator's: this one line stays in the Data volume and only starts the image's script.
    add(PROJECT / 'image/desktop-rc.sh', 'private/etc/rc.server', 'Data', mode=0o755)
    add(PROJECT / 'image/bringup/erhai-state.sh', 'Library/Scripts/erhai-state.sh', mode=0o755)

    for item in options.get('file', []):
        files.append(dict(item, source=str((recipe.parent / item['source']).resolve())))
    files.append(dict(source=str(relocate(files, work)), path=RELOCATED_LIST, volume='Project', mode=0o644))
    used = [m for m in PROJECT_MOUNTS if any(f['volume'] == 'Project' and Path(f['path']).is_relative_to(m) for f in files)]
    lines = ['project_mounts = ' + json.dumps(used), '', '[settings]']
    lines.extend(f'{json.dumps(k)} = {json.dumps(v, ensure_ascii=False)}' for k, v in settings.items())
    for item in files:
        lines.append('\n[[file]]')
        lines.extend(f'{json.dumps(k)} = {json.dumps(v, ensure_ascii=False)}' for k, v in item.items())
    combined = work / 'desktop.toml'
    tmp = work / 'desktop.toml.tmp'
    tmp.unlink(missing_ok=True)
    save_private(tmp, '\n'.join(lines) + '\n')
    tmp.replace(combined)
    return combined


def final_trustcache(work):
    # Sign/stamp before volume assembly. Inventory the final APFS contents,
    # including recipe overlays, instead of guessing a list of staging binaries.
    import trust_gate
    scanner = trust_gate.prepare_scanner(work)
    inventory = trust_gate.scan(work / 'root.img', work / 'scratch-data.img', work, scanner,
                                project_image=work / 'scratch-project.img')
    (work / 'graphics.trustcache').write_bytes(
        trust_gate.make_trust(inventory['records'], (work / 'apple.trustcache').read_bytes()))


def _recipe_volume_digests(profile_path):
    cfg = tomllib.loads(profile_path.read_text())
    hashes = {}
    for vol in ('Data', 'SystemOS', 'Project'):
        h = hashlib.sha256()
        if vol == 'Project':
            h.update(json.dumps(cfg.get('project_mounts', [])).encode() + b'\0')
        if vol == 'Data':
            h.update(json.dumps(cfg.get('settings', {}), sort_keys=True).encode() + b'\0')
            # Everything that decides the seed's contents: a change to any of them rebuilds it.
            for script in ('image/seed_settings.py', 'image/data-template.sh', 'image/build_volumes.py'):
                h.update((PROJECT / script).read_bytes())
        for item in sorted((f for f in cfg.get('file', []) if f['volume'] == vol), key=lambda x: x['path']):
            h.update(item['path'].encode() + b'\0' + str(item.get('mode', 0o644)).encode() + b'\0')
            h.update(hashlib.file_digest(Path(item['source']).open('rb'), 'sha256').digest())
        hashes[vol] = h.hexdigest()
    return hashes


def drop_stale(directory, digests, root_identity):
    """Remove the volumes whose inputs changed since they were built; the volume build makes them again. The
    system volume follows root_inputs, the same identity the install bundle carries."""
    work = directory / 'volumes'
    if not work.is_dir():
        return
    for volume, names in (('Data', ('data.img', 'scratch-data.img')), ('Project', ('project.img', 'scratch-project.img'))):
        stamp = directory / f'{volume.lower()}-recipe.sha256'
        if not stamp.is_file() or stamp.read_text() != digests[volume]:
            for stale in names:
                (work / stale).unlink(missing_ok=True)
    if (root_inputs.recorded(work / root_inputs.STAMP) or {}).get('root_inputs_sha256') != root_identity:
        for stale in ('systemos.img', 'root.img', 'root.json', root_inputs.STAMP):
            (work / stale).unlink(missing_ok=True)


def build(output, inputs, recipe, size):
    directory = output / 'desktop'
    directory.mkdir(exist_ok=True)
    profile = desktop_recipe(output, recipe, directory)
    digests = _recipe_volume_digests(profile)
    root_identity = root_inputs.identity(digests['SystemOS'])
    drop_stale(directory, digests, root_identity)
    work = directory / 'volumes'
    volumes = runpy.run_path(str(SUPPORT / 'volumes.py'))
    volumes['build'](directory, inputs, profile, size)
    (directory / 'data-recipe.sha256').write_text(digests['Data'])
    (directory / 'project-recipe.sha256').write_text(digests['Project'])
    # root.img now holds what these inputs make: kept only when they had not changed, built from them otherwise.
    root_inputs.record(work, root_identity)
    final_trustcache(work)
    return work
