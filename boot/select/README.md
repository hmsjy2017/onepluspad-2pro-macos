<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Ubuntu 和 macOS 的开机与一次性选择

[English](README.en.md)

合体镜像默认启动带 RPMh 电压交接修复的 Ubuntu 内核及发行版原始 initramfs。若现有 pmsg 环中有有效的一次性 macOS 请求，选择器先清除并读回请求区域，零延时直接进入内嵌的 Erhai BootShim 和板级 UEFI；否则在继承的 ABL 启动帧缓冲上显示 5 秒交互式启动菜单（默认选中 Ubuntu，按音量加/减键切换 Ubuntu 与 macOS，按电源键立即确认，倒计时结束自动进入所选系统；关机充电、Recovery 与安装器启动模式自动跳过菜单）。无效 pmsg 记录、冲突记录或清除失败均不会误入一次性请求分支。

在项目根目录打包，输入目录沿用项目构建入口的固定下载缓存。工具从锁定的 Erhai 内核 deb 读取设备树、initramfs 和内核配置，并自动从固定源码构建匹配的 Linux Image。macOS 输入应为小型 ESP 加载器 v2 镜像；使用只读 UFS 探针作输入时，请求分支执行探针。

```sh
tools/build desktop --inputs /path/to/inputs --output /path/to/build \
  --esp --persistent-data --reset-after 0
python3 tools/boot-build-coexist.py --inputs /path/to/inputs \
  --macos-image /path/to/build/boot-esp-persistent.img --output /path/to/combined.img
```

Linux 构建缓存默认放在输出镜像旁的 `linux/`。可用 `--linux-output /path/to/linux` 指定缓存，或用 `--linux-image /path/to/Image` 复用满足锁定 SHA-256 的已构建内核。[Linux 构建说明](../../docs/BUILD.md#共存所用的-ubuntu-内核)

产物为临时启动用的 Android v2 镜像，保留发行版命令行、完整 vendor 和 generic initramfs，以及保留显示缓冲区的 ABL 设备树。打包输出的 `file_only_*` 地址按文件中的 ramdisk 字节估算。引导程序可以追加数据；Linux 收到的实际范围由 live DT 的 `/chosen/linux,initrd-start` 和 `linux,initrd-end` 给出。

诊断时可用 `--linux-extra-cmdline 'loglevel=8 ignore_loglevel initcall_debug'` 在发行版命令行末尾追加 Linux 参数。若要封装该文件，向 `boot-seal-coexist.py` 传入完全相同的选项和值。Linux 的 `/proc/cmdline` 和内核启动日志会显示收到的参数。Ubuntu 切换存档使用发行版原始命令行。

下一次启动已安排走合体镜像、并已在专用 ESP 上准备好 Darwin 载荷时，在这台平板的 Ubuntu 里以 root 运行 `tools/reboot-macos`。它读取 live DT 的环尺寸，对 `/dev/pmsg0` 做一次写入并发起普通重启。复位后的下一次启动仍默认进入 Ubuntu。

在 Linux 构建主机可运行 `python3 boot/select/check-request.py` 检查实际 C 选择器的 pmsg 环相位与位翻转消费、FDT 帧缓冲发现、SPMI 按键去抖、菜单渲染及 AArch64 独立二进制约束。

## 封装 A 槽 boot 镜像

先用同一个合体镜像临时启动 Ubuntu 和 macOS 两条路径，再保留一份与当前 A 槽逐字节匹配、可供主机恢复的 Ubuntu 三件套（`boot.img`、`init_boot.img`、`vendor_boot.img`）。在构建主机上封装刚才临时启动的文件。

```sh
python3 tools/boot-seal-coexist.py --inputs /path/to/inputs \
  --image /path/to/combined.img --output /path/to/sealed
```

工具从固定 Linux deb 读取清单和参考镜像，校验修后 Ubuntu Image 的锁定 SHA-256、发行版 initramfs、命令行、OS 版本和 v2 ID，再用固定版本的 Android avbtool 生成 96 MiB 的 `sealed/boot.img`。原始 v2 字节位于文件开头。默认使用 AVB NONE。要按发行版算法 SHA256_RSA4096 签名，在命令中追加 `--key /path/to/local-rsa4096.pem`，并将私钥保存在构建主机上。工具用所给密钥验证签名，将 AVB 公钥的 SHA-256 写入 `seal.json`。两种模式使用相同的载荷、SHA-256 数据描述符、rollback 元数据和页脚位置。输出目录中的 `seal.json` 记录输入和输出的 SHA-256，可与临时启动的文件核对。可选的 `--manifest /path/to/meta.json` 须与 deb 内清单逐字节相同。离线构建时将锁定版本的 `avbtool.py` 和 Linux deb 放入 `--inputs` 目录。

## 保留 Android、Ubuntu 与 macOS 的切换入口

用安装包装双系统时，用户在 Ubuntu 里要做的步骤见安装说明[双系统](../../docs/INSTALL.md#双系统)的第 4 步，已封装的镜像就是安装包里的 `boot-dual.img`。本节讲工具本身。

`erhai-switch to-ubuntu` 从 `/var/lib/erhai/switch/ubuntu` 恢复三件套。安装合体镜像的设备应同步这份存档，否则从 Android 切回时会恢复原 Ubuntu boot。先在 Ubuntu 核对当前 A 槽与主机的原版三件套备份。按已验收的安装流程写入合体 `boot_a` 后，从 Ubuntu 读回整分区，用同一份已封装镜像更新存档。

```sh
live=$(sudo sha256sum /dev/disk/by-partlabel/boot_a)
sudo python3 tools/boot-update-switch-store.py --install /path/to/sealed/boot.img \
  --live-boot-sha256 "${live%% *}"
sudo erhai-switch verify --slot _a
```

工具在系统切换共享锁内检查 Ubuntu 存档的三项 SHA-256，独立备份原始 boot，原子替换 Ubuntu 存档并更新 `state.json`。发行包的 `kernel.json` 保留原来的签名身份；工具从已封装的镜像读取 AVB 算法，将它、修后 Linux Image 的散列及当前 boot 的散列记录在 `meta.json` 的 `coexist_boot` 字段，签名件还记录 AVB 公钥 SHA-256。更换合体镜像时保留第一次保存的原 Ubuntu boot。若断电发生在存档替换和状态更新之间，用同一输入和实际读回值再运行一次即可补齐状态。

回退时，从主机的原版三件套或平板 `/var/lib/erhai/switch/ubuntu-coexist-original/boot.img` 取得原 boot，恢复到同一 A 槽的 `boot_a`。随后在 Ubuntu 恢复切换存档。

```sh
live=$(sudo sha256sum /dev/disk/by-partlabel/boot_a)
sudo python3 tools/boot-update-switch-store.py --restore --live-boot-sha256 "${live%% *}"
sudo erhai-switch verify --slot _a
```

Ubuntu 内核包 `erhai-kernel` 升级时，会把普通 Ubuntu 三件套写进切换存档和 `boot_a`，覆盖合体入口，之后就进不了 macOS。所以 `launcher/install` 安装“重启到 macOS”入口时，会把 `erhai-kernel` 固定在当前版本（`apt-mark` 显示为 hold），卸载入口时解除。内核包还不能自己重建合体入口，在那之前不要解除固定；要换内核，先基于新内核重新构建合体镜像，验证两条启动路径后再安装。主机安装器的 `update` 只在 `boot_a` 是本安装包内核的合体入口时才更新它，不会写入普通 Ubuntu 或 Android 的启动镜像。

## Ubuntu 应用菜单

当平板已通过合体入口启动、专用 ESP 已备妥时，在平板 Ubuntu 的项目根目录安装菜单入口。

```sh
sudo boot/select/launcher/install
```

当前本地桌面会话可以点击“重启到 macOS”。点击会立即请求重启，请先保存文件。Polkit 仅为此操作授权，helper 只接受零个参数。卸载使用 `sudo boot/select/launcher/install --uninstall`。制作 Ubuntu 根文件系统时，可用 `make -C boot/select/launcher DESTDIR=/path/to/rootfs install` 暂存这些文件。
