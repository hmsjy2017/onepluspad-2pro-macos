<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Boot-time and one-time Ubuntu and macOS selection

[中文](README.md)

The combined image boots the Ubuntu kernel with the RPMh voltage handoff fix and the original release initramfs by default. When the existing pmsg ring holds a valid one-time macOS request, the selector clears and reads back the request region and enters the embedded Erhai BootShim and board UEFI immediately; otherwise it presents a 5-second interactive boot menu on the inherited ABL splash framebuffer (Ubuntu highlighted by default, Volume Up/Down switches between Ubuntu and macOS, Power confirms immediately, and countdown expiry boots the highlighted OS; off-mode charging, recovery and installer modes skip the menu automatically). Invalid or conflicting pmsg records and an unsuccessful clear never trigger the one-time request path.

Package from the project root, using the same pinned download cache as the project build. The builder reads the DT, initramfs and kernel configuration from the locked Erhai kernel deb and rebuilds Linux from pinned sources. Supply the small ESP-loader v2 image for macOS, or the read-only UFS probe to run a diagnostic on the requested branch.

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build \
  --esp --persistent-data --reset-after 0
python3 tools/boot-build-coexist.py --inputs /path/to/inputs \
  --macos-image /path/to/build/boot-esp-persistent.img --output /path/to/combined.img
```

The Linux build cache defaults to `linux/` beside the combined image. Use `--linux-output /path/to/linux` to select a cache, or `--linux-image /path/to/Image` to reuse a build matching the locked SHA-256. [Linux build instructions](../../docs/BUILD.en.md#ubuntu-kernel-for-coexistence)

The temporary Android v2 boot image keeps the release command line, complete vendor and generic initramfs, and an ABL device tree that preserves the display buffer. The reported `file_only_*` addresses estimate placement from the packaged ramdisk length. The bootloader can append data. The live device tree's `/chosen/linux,initrd-start` and `linux,initrd-end` give the actual range delivered to Linux.

For diagnostics, append Linux arguments to the release command line with `--linux-extra-cmdline 'loglevel=8 ignore_loglevel initcall_debug'`. To seal that file, pass the same option and exact value to `boot-seal-coexist.py`. Read the arguments Linux received in `/proc/cmdline` or its kernel boot log. The Ubuntu switching archive uses the original release command line.

When the next boot will use the combined image and the Darwin payload is available on the dedicated ESP, run `tools/reboot-macos` as root in Ubuntu on the tablet. It reads the ring size from the live DT, writes once to `/dev/pmsg0` and requests a normal reboot. The subsequent boot defaults to Ubuntu again.

On a Linux build host, run `python3 boot/select/check-request.py` to check pmsg ring phase, bit corruption and one-time consumption, FDT framebuffer discovery, SPMI key debouncing, HiDPI UI rendering and AArch64 freestanding ELF constraints in the compiled selector.

## Package the slot A boot image

Temporarily boot both Ubuntu and macOS with the same combined image. Keep a host recovery copy of the Ubuntu triplet (`boot.img`, `init_boot.img`, `vendor_boot.img`) that matches the current slot A byte for byte. Package the exact file used for the temporary boots on the build host.

```sh
python3 tools/boot-seal-coexist.py --inputs /path/to/inputs \
  --image /path/to/combined.img --output /path/to/sealed
```

The tool reads the manifest and reference image from the pinned Linux deb. It checks the locked SHA-256 of the rebuilt Ubuntu Image, release initramfs, command line, OS version and v2 ID, then uses the pinned Android avbtool to produce the 96 MiB `sealed/boot.img`. The original v2 bytes occupy the start of the file. The default uses AVB NONE. To sign with the release algorithm SHA256_RSA4096, append `--key /path/to/local-rsa4096.pem` to the command and keep the private key on the build host. The tool verifies the signature with the supplied key and records the AVB public key SHA-256 in `seal.json`. Both modes use the same payload, SHA-256 data descriptor, rollback metadata and footer position. Compare the input SHA-256 in the accompanying `seal.json` with the temporarily booted file. The report also contains the output SHA-256. An optional `--manifest /path/to/meta.json` must match the packaged manifest byte for byte. For an offline build, place the pinned `avbtool.py` and Linux deb in the `--inputs` directory.

## Preserve switching between Android, Ubuntu and macOS

For a dual-boot installation from a bundle, the steps to run in Ubuntu are in step 4 of [dual boot](../../docs/INSTALL.en.md#dual-boot) in the installation guide; the sealed image is the bundle's `boot-dual.img`. This section describes the tool itself.

`erhai-switch to-ubuntu` restores its triplet from `/var/lib/erhai/switch/ubuntu`. Update that archive when installing the combined image so returning from Android restores the selector. Check the current slot A against the original host recovery triplet first. After installing the combined `boot_a` using the verified procedure, read back the entire partition in Ubuntu and update the archive with the same sealed image.

```sh
live=$(sudo sha256sum /dev/disk/by-partlabel/boot_a)
sudo python3 tools/boot-update-switch-store.py --install /path/to/sealed/boot.img \
  --live-boot-sha256 "${live%% *}"
sudo erhai-switch verify --slot _a
```

Under the system switch lock, the tool checks all three archived Ubuntu digests, saves an independent copy of the original boot, atomically replaces the Ubuntu archive and updates `state.json`. The package's `kernel.json` retains the signed release identity. The `coexist_boot` field in `meta.json` records the rebuilt Linux Image digest, the deployed boot digest and the AVB algorithm read from the sealed image. Signed images also record the AVB public key SHA-256. Replacing a combined image preserves the original Ubuntu boot saved at first installation. If power is lost between replacing the archive and updating the state, rerun with the same file and actual readback digest to reconcile the state.

To roll back, recover the original boot from the host triplet or the tablet's `/var/lib/erhai/switch/ubuntu-coexist-original/boot.img` and restore it to the same slot A `boot_a`. Then restore the switching archive in Ubuntu.

```sh
live=$(sudo sha256sum /dev/disk/by-partlabel/boot_a)
sudo python3 tools/boot-update-switch-store.py --restore --live-boot-sha256 "${live%% *}"
sudo erhai-switch verify --slot _a
```

An `erhai-kernel` upgrade writes the plain Ubuntu triplet into the switching archive and `boot_a`, replacing the combined entry, after which macOS cannot be started. `launcher/install` therefore holds `erhai-kernel` at the installed version (`apt-mark` shows it as held) when it installs the restart-to-macOS entry, and releases it on uninstall. Until the kernel package can rebuild the combined entry itself, keep the hold; to change kernels, rebuild the combined image against the new kernel and verify both boot paths before installing it. The host installer's `update` writes `boot_a` only when it holds the combined entry for the bundle's kernel, never over a plain Ubuntu or Android boot image.

## Ubuntu application menu

Once the tablet boots through the combined entry and the dedicated ESP is ready, install the menu entry from the project root on the tablet's Ubuntu system.

```sh
sudo boot/select/launcher/install
```

An active local desktop user can choose **Restart into macOS**. Save your work before clicking as this immediately requests a reboot. Polkit grants this specific action and the helper accepts zero arguments. Remove it with `sudo boot/select/launcher/install --uninstall`. To stage the files in an Ubuntu root filesystem, use `make -C boot/select/launcher DESTDIR=/path/to/rootfs install`.
