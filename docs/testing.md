# Testing Plasma System Extensions 0.1

## Build and test on Debian 13

Follow the [build and launch instructions](../README.md#try-01-without-installing-it) in a disposable Plasma Wayland session. The tests load the four plugins offscreen and inspect their QML text with synthetic system data.

## Install local packages

Start a fresh shell in the disposable desktop. Build in a writable checkout with a writable parent directory.

```sh
dpkg-buildpackage -us -uc -b
```

As root, install the common library and one page. Substitute another package name from the [page list](../README.md) for a different page.

```sh
apt-get install ../plasma-system-extensions-common_*.deb ../kcm-virtualmemory_*.deb
```

For all four pages, install the metapackage and its local dependencies together.

```sh
apt-get install ../plasma-system-extensions-common_*.deb ../plasma-system-extensions_*.deb \
  ../kcm-virtualmemory_*.deb ../kcm-hibernation_*.deb ../kcm-disk-encryption_*.deb ../kcm-tpm_*.deb
```

Reopen System Settings as the desktop user. Search for the terms in the [page list](../README.md). The packages contain no privileged helper or configuration editor. Removing a page leaves swap, boot settings and credentials intact.

The local packages use a placeholder maintainer. Set a distribution contact before publishing.

## Debian 13 on amd64

Use the build instructions above or install the dependencies listed in [debian/control](../debian/control). These package queries identify the Qt 6 stack.

```sh
apt-cache policy extra-cmake-modules cmake ninja-build qt6-base-dev qt6-declarative-dev \
  libkf6kcmutils-dev libkf6i18n-dev kirigami2-dev libkirigami-dev libkf6coreaddons-dev \
  libkf6kcmutils-bin qml6-module-org-kde-kcmutils qml6-module-org-kde-kirigami \
  qml6-module-qtquick-controls qml6-module-qtquick-layouts qml6-module-qtqml-workerscript \
  systemsettings plasma-desktop kwin-wayland util-linux btrfs-progs
```

| Package | Trixie version checked |
| --- | --- |
| extra-cmake-modules, libkf6coreaddons-dev, libkf6i18n-dev | 6.13.0-1 |
| cmake, ninja-build | 3.31.6-2, 1.12.1-1 |
| gettext, debhelper | 0.23.1-2, 13.24.2 |
| qt6-base-dev | 6.8.2+dfsg-9+deb13u2 |
| qt6-declarative-dev, qml6-module-qtquick-controls, qml6-module-qtquick-layouts, qml6-module-qtqml-workerscript | 6.8.2+dfsg-7 |
| libkf6kcmutils-dev, libkf6kcmutils-bin, qml6-module-org-kde-kcmutils | 6.13.0-2 |
| libkirigami-dev, qml6-module-org-kde-kirigami | 6.13.0-2 |
| kirigami2-dev | 5.116.0-1, excluded because it targets Qt 5 |
| plasma-desktop, kwin-wayland, systemsettings | 4:6.3.6-1, 4:6.3.6-1+deb13u1, 4:6.3.4-2 |
| util-linux, btrfs-progs | 2.41.5-0+deb13u1, 6.14-1 |

For the launch checks, use a disposable Plasma desktop with System Settings and the standalone module host. Install missing runtime tools as root.

```sh
apt-get install systemsettings libkf6kcmutils-bin qt6-wayland util-linux btrfs-progs
```

After installation, run the following checks in the desktop session without build path overrides.

```sh
systemsettings --list | grep -E '^kcm_(virtualmemory|hibernation|diskencryption|tpm)\s'
kcmshell6 --list | grep -E '^kcm_(virtualmemory|hibernation|diskencryption|tpm)\s'
systemsettings kcm_virtualmemory
```

Press Ctrl+F. Search for swap, resume, LUKS, TPM and PIN separately. Select a result with the arrow keys and press Enter. Compare the installed category IDs with the plugin metadata.

```sh
grep -E '^(Name|X-KDE-System-Settings-Category)=' \
  /usr/share/systemsettings/categories/settings-system-administration.desktop \
  /usr/share/systemsettings/categories/settings-security-privacy.desktop
```

Plasma 6.3 uses `system-administration` for System and `security-privacy` for Security & Privacy. Power Management is a page within System. Hibernation appears in that same category.

## What the checks showed

A minimal Debian 13 container built the modules with the declared build dependencies and no recommended packages. All eight CTest cases passed. The offscreen Qt Fusion style reported a missing Kirigami platform plugin on Trixie. The tests still loaded the QML and checked the labels.

The desktop checks used two separate containers with Plasma Shell and KWin Wayland nested on Xvfb. One used Debian 13. The other used Ubuntu 26.04 with Kubuntu's Plasma 6.6.7, Frameworks 6.24 and Qt 6.10.2 packages. Neither environment ran a complete login or boot sequence.

Both builds produced the common library package, four module packages and the metapackage. Each page opened with `kcmshell6` alone and with all four installed. System Settings listed the expected modules and found the five search terms. The Trixie check also exercised keyboard scrolling and German labels. Minimal container images can exclude locale files during installation.

Disk Encryption also reopened after removal of the metapackage and TPM page. Each removal check ran `dpkg -r` with the individual package name. File checksums for the available fstab, crypttab, initramfs-tools, GRUB, systemd and boot files stayed unchanged. The sessions lacked a normal system bus. The pages reported unavailable logind data. System Settings emitted Polkit warnings in that environment.

| CTest case | Observable result |
| --- | --- |
| inventory_empty | Empty devices, absent TPM and no active swap stay distinct from unavailable data. |
| inventory_mixed | Aliases merge. Later devices, priorities, boot intent, missing disks and per-area capacities remain visible. |
| inventory_ext4 | Both pages identify the same file. The preview changes 32 to 64 pages. Refresh removes stale results after a match or denied access. |
| inventory_ambiguous | An exact offset identifies the second file. An uncertain mapping prevents a guessed correction. |
| inventory_volatileSwap | Active zram and random-key swap cannot retain a readable image. A persistent encrypted volume remains separate. |
| inventory_targets | Partition aliases, Btrfs page offsets, boot source conflicts, disabled resume and missing devices have distinct results. |
| inventory_devices | The pages distinguish nested encryption, mounts, TPM version and denied access. |
| inventory_inaccessible | Missing tools and malformed records show gaps. Unrelated synthetic secrets stay out of page text. |

A separate networkless QEMU/KVM guest ran the shared backend on Debian kernel 6.12.122 with RAM-backed loop devices. A temporary offscreen harness loaded all four plugins and read their QML labels through the real system probe. The guest used a synthetic initramfs-tools target and a deliberately stale offset of 998877. It did not boot through a configured resume stack.

* Active zram appeared as working swap and blocked resume storage.
* Removing a swap.target link changed the unit from wanted at startup to unknown. Missing tools and conflicting GRUB defaults produced warnings.
* With no virtual TPM the guest reported none. With swtpm, it reported version 2 and distinguished denied access from permitted access.
* For readable ext4 swap files, `filefrag -v -b4096` and the preview agreed on pages 35329 and 38912 with 1 KiB and 4 KiB filesystem blocks. An unaligned start produced no preview.
* A root-only ext4 file reported denied access. On Btrfs, the desktop user lacked permission for the mapping ioctl. A privileged diagnostic run inside the guest agreed with `btrfs inspect-internal map-swapfile -r` on page 25856. The modules never request elevation.
* After a second loop device joined the Btrfs filesystem, the file remained active. Both pages withheld the device identity and Hibernation suppressed the preview. The mount source alone cannot identify which member holds the swap file.

## Evidence and limits

The [shared probe](../core/probe.cpp) reads Linux procfs and sysfs, queries logind over D-Bus and calls `lsblk` for block relationships. This works without a UDisks service. The inventory reads fstab paths using the [getmntent escape rules](https://manpages.debian.org/trixie/manpages-dev/getmntent.3.en.html) used by systemd at startup.

Virtual Memory checks explicit `swap.target.wants` and `swap.target.requires` links in administrator and vendor unit directories. A link under `/run` alone cannot confirm the next startup. The page lists temporary and generated units separately from persistent settings. It cannot resolve every drop-in, generator or third-party manager.

The pages match configured file aliases to the active path when both resolve to the same file. They assume the active file and mounts stay unchanged during discovery. Refresh after moving files or changing mounts. For encrypted swap, the [crypttab options](https://manpages.debian.org/trixie/cryptsetup/crypttab.5.en.html) `swap` and `tmp` can request reformatting. The pages block resume on matching mappings. They cannot determine which boot stage will process the option.

Hibernation compares the running command line, kernel resume values, initramfs-tools' `conf.d/resume` and literal arguments in GRUB defaults and `/etc/kernel/cmdline`. It never evaluates shell expressions. If a command can affect a later assignment, the page can mark the setting as unverified. These files cannot establish which generated entry, firmware variable or unified kernel image will control the next boot.

An unmatched apostrophe can make a resume argument look like part of a credential. Hibernation still compares the argument, but it can hide the value unless the inventory confirms it.

The [kernel describes resume offsets in pages](https://docs.kernel.org/power/swsusp-and-swap-files.html). The backend checks the first [FIEMAP extent](https://docs.kernel.org/filesystems/fiemap.html) on ext4 and uses [Btrfs-specific mapping](https://btrfs.readthedocs.io/en/latest/Swapfile.html) on Btrfs. Never infer an offset from a reused path.

Disk Encryption reports visible metadata and mapping relationships. TPM access reflects device permissions only. No test verified credentials, early unlock, TPM commands, measured boot, real sleep or successful resume. Full Kubuntu installation, bootloader variants and physical hardware remain untested.
