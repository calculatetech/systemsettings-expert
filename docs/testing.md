# Testing Plasma System Extensions 0.8

## Build and test on Debian 13

Follow the [build and launch instructions](../README.md#try-07-without-installing-it) in a disposable Plasma Wayland session. The tests load the four plugins offscreen and inspect their QML text with synthetic system data.

## Inspect the TPM

Run the focused checks as a regular user so the permission tests exercise restricted files.

```sh
ctest --test-dir build -R 'inventory_(tpmEvidence|empty|devices|inaccessible|disclosure)$' --output-on-failure
```

1. Open **Trusted Platform Module**. With no device, check for **No TPM detected**. A permission error must give a different result.
2. With a TPM 2.0 device, choose **Check as Administrator…**. Compare **Show details** with `tpm2_getcap -T device:/dev/tpmrm0 properties-fixed` from tpm2-tools. Use the device path on the page. The firmware value combines the two raw version words.
3. Choose **Show registers**. Compare SHA256 PCR 7 with `cat /sys/class/tpm/tpm0/pcr-sha256/7` for the first device. Close and reopen details. The register values stay hidden until you request them again.
4. Choose **Refresh**. Check that the page shows the current permissions and values for your account.

The [Linux TPM interface](https://github.com/torvalds/linux/blob/v6.12/drivers/char/tpm/tpm-sysfs.c) exposes measurement registers by bank. A readable, nonempty firmware event log counts as available. The page does not replay the log or verify the measurements. See the [Linux PCR registry](https://uapi-group.org/specifications/specs/linux_tpm_pcr_registry/) for common uses.

## TPM drive unlock

Use a disposable Debian 13 guest with a fresh software TPM 2.0, systemd-cryptsetup, the Plasma service and a spare LUKS2 drive. Put a test file on it and keep its passphrase. Unmount and lock it. Use a simple disk or partition without startup or resume dependencies. The service checks for the systemd token plugin and /dev/tpmrm0.

1. In Trusted Platform Module, check that **Drive unlock** lists the drive immediately. Select its unlock button. In Disk Encryption, use **TPM unlock…** for the same drive. Cancel once. Compare the header with `cryptsetup luksDump DEVICE` before and after.
2. Set up TPM unlock with your passphrase. Try mismatched PIN entries first. Confirm a PIN and check the new systemd-tpm2 token, its PIN flag and SHA-256 PCR 7. This register usually measures Secure Boot policy. It cannot establish that all boot software is safe.
3. Choose **Unlock with TPM**. Mount the reported mapping, read the test file, unmount and lock it. Repeat after changing register 7 **only in the disposable guest** with `tpm2_pcrextend 7:sha256=$(printf %064d 1)`. Expect TPM unlock to fail. Choose **Unlock with passphrase** and read the same file.
4. Check why the measurement changed before trusting the new state. Unmount and lock the drive, then refresh. **Remove TPM method** revokes the selected method immediately after confirmation and passphrase verification. Shared slots stay protected. Refresh and set up TPM unlock again. Try without a PIN and confirm that both unlock methods work.
5. Repeat with an external systemd enrollment. A missing TPM should leave passphrase unlock available. An interrupted header edit can leave a protected backup under /var/lib. Check the slots before retrying. Restoring an old header can restore revoked access.

## System drive unlock

Use a disposable Debian 13 amd64 guest with OVMF, swtpm, systemd-boot, bootctl and systemd-cryptsetup. Take a powered-off snapshot including the TPM state. Keep the recovery passphrase outside the guest.

* Use one LUKS2 disk or partition mapped directly to ext4 at `/`. Keep the EFI partition mounted at `/boot`. Use a single entry such as `cryptroot UUID=<LUKS-UUID> none tpm2-device=auto` in both the live and embedded crypttab. Avoid fixed slots and resume devices.
* Check `bootctl list --json=short`. The selected and default Type 1 entry must match. Use `/vmlinuz-$(uname -r)` and one `/initrd.img-$(uname -r)` on that partition. Start with `root=/dev/mapper/cryptroot rw`. Additional supported arguments are `ro`, `quiet`, `console=ttyS0` and `rd.luks.uuid=luks-<LUKS-UUID>`.
* Check `lsinitrd /boot/initrd.img-$(uname -r)`. Use a single dracut archive with systemd, crypt, systemd-cryptsetup, tpm2-tss and a console password prompt without Plymouth. Check that /etc/initrd-release resolves and that initrd.target, basic.target and sysinit.target are available. Use the kernel’s newc or crc archive format. The service checks the embedded generator, TPM plugin, runtime libraries, udev services and storage rules against installed files. Use the matching Debian kernel modules for dm-crypt, ext4 and the disk controller. Keep the stock Debian module configuration in the image. The service compares read-only modprobe lookups using the installed and embedded indexes. Test an omitted disk driver, a missing alias index and an override that disables dm-crypt. Try a mismatched module tree, a stale dependency index, missing device notification rules or a disabled udev socket. Each must block setup. Repeat the inspection with a missing libdevmapper, a service-wide drop-in that blocks startup and an old odc archive. Each must block changes. A separate microcode archive or a pending package update can block setup. The service leaves image generation and the boot loader alone.

1. Open the drive from each page. Compare the token IDs and PIN flags with `cryptsetup luksDump DEVICE`. Try a conflicting boot entry, missing TPM plugin, duplicate crypttab entry and disabled password prompt separately. Existing methods must remain visible. Restore the snapshot before booting.
2. Cancel setup, deny authorization, enter a wrong passphrase and change the boot entry after opening the dialog. Expect the same header each time. Use a recovery passphrase you can type with the startup keyboard layout.
3. Enroll with a PIN. Cold boot with the same TPM and enter only the PIN. Check `findmnt /` and the test file. Remove the method using the passphrase. Check that the passphrase still works and repeat without a PIN. Expect unattended startup.
4. Power off and replace only the guest's TPM state with a fresh instance. Expect a passphrase prompt. Enter the original passphrase, check the same filesystem and confirm the failed token in `journalctl -b -u systemd-cryptsetup@cryptroot.service`. Never clear a physical TPM for this test.

## Install local packages

Start a fresh shell in the disposable desktop. Build in a writable checkout with a writable parent directory.

```sh
dpkg-buildpackage -us -uc -b
```

As root, install the common library and one page. Substitute another package name from the [page list](../README.md) for a different page.

```sh
apt-get install --no-install-recommends ../plasma-system-extensions-common_0.8.0_*.deb ../kcm-virtualmemory_0.8.0_*.deb
```

For a preview, leave the service uninstalled. For write tests, use a disposable guest with a snapshot and a working Polkit authentication agent. Install the service on that guest only. Install btrfs-progs for Btrfs.

```sh
apt-get install ../plasma-system-extensions-service_0.8.0_*.deb
```

For all four pages and the service, install the metapackage and its local dependencies together.

```sh
apt-get install ../plasma-system-extensions-common_0.8.0_*.deb ../plasma-system-extensions_0.8.0_*.deb ../plasma-system-extensions-service_0.8.0_*.deb \
  ../kcm-virtualmemory_0.8.0_*.deb ../kcm-hibernation_0.8.0_*.deb ../kcm-disk-encryption_0.8.0_*.deb ../kcm-tpm_0.8.0_*.deb
```

Reopen System Settings as the desktop user. Search for the terms in the [page list](../README.md). Removing a page or the service keeps the files and startup entries you applied.

The local packages use a placeholder maintainer. Set a distribution contact before publishing.

## Check device visibility and permissions

1. Compare Disk Encryption with `lsblk -f`. Check a LUKS partition and its open mapping. Ordinary partitions and loop images should be absent. A loop device lets Linux use a file as a disk. Virtual Memory summarizes any swap on these devices under **Other swap**. Check its current priority and startup settings.
2. Use an account that cannot read a swap file. Check the reason beside its physical offset. Choose **Check as Administrator…** and cancel. The previous results should remain. Authorize a second check. Confirm the administrator notice appears on all four pages and compare the offset with the privileged reading. The service uses the system language.
3. Choose **Refresh** on another page. Check that your original access limits return. Compare the files and active swap before and after the check.

## Test the swap controls

1. In a disposable guest, record `swapon --show --bytes`, `cat /sys/module/zswap/parameters/enabled` if present, and the swap lines in `/etc/fstab`. Keep any backup of that file private.
2. Open Virtual Memory. Compare the Overview with Swap Methods. New partition detection estimates gaps of 1 GiB or more on GPT disks. A partition editor must confirm the layout. This module never creates partition boundaries or formats existing partitions.
3. With no swap, select Enable swap. New files default to one quarter of rounded-up RAM, rounded up to a whole GiB and limited to 2–8 GiB. Allowing for hibernation suggests rounded-up RAM plus 1 GiB. These are editable starting points. The maximum leaves the greater of 2 GiB and 10% of available space free. If the suggestion exceeds that limit, reduce it before applying. Actual resume also needs a valid target and boot configuration.
4. Switch to Advanced and back. Check the preview. Reset discards edits. Defaults proposes enabling an eligible area with zswap when available. Apply and authorize. Compare active swap, the requested priority and the startup entry. The two priorities start linked unless the running and startup values already differ. Clear **Use the same priority at startup** to edit them separately. Setting startup to the running value must change only the startup entry. A value of −1 requests automatic priority. Change the startup checkbox separately and check that it does not stop the area. Verify startup after a guest reboot.
5. Disable the area. Confirm the file remains. If the service refuses, check available RAM, the resume target and the configuration owner. Test denied authorization and stale settings by cancelling the prompt or changing the guest’s startup file between refresh and Apply.

A failed save displays a warning before the shell can close. If you used **Apply** and declined authorization, your edits remain available. If you used **OK**, the standalone shell can close after you acknowledge the warning. When the outcome is uncertain, check the refreshed state before trying again.

### Test resizing and hibernation

Use a disposable Debian 13 guest with GRUB, initramfs-tools and systemd. Keep a bootable snapshot. Install both pages or try Hibernation alone. In each page, the switch at the top right unlocks the controls. You can still inspect storage when it is off. Virtual Memory also lets you select another area. Enable Hibernation to choose its resume target.

1. With no swap, open Hibernation and enable it. Look for the proposed file and size. With existing swap, choose a single active startup area at least as large as physical RAM. Use **Review repair** to check its UUID and page offset. A new file gets its position during Apply.
2. Choose a supported mode. To use suspend-then-hibernate, enable it and set a delay of 1–1440 minutes. Select that action separately in Plasma. PowerDevil still handles lid and power events. Debian 13 systemd manages low-battery wakeups automatically.
3. Apply and check the generated Linux entries in `/boot/grub/grub.cfg`. Compare them to `/etc/default/grub.d/99-plasma-resume.cfg`, `/etc/initramfs-tools/conf.d/zz-plasma-resume` and `systemd-analyze cat-config systemd/sleep.conf`. The service owns `/etc/systemd/sleep.conf.d/90-plasma.conf`. Keep administrator overrides intact. If this page reports a conflict, inspect those settings separately.
4. In Virtual Memory select just a size change. Leave enough space for both files during replacement. Confirm only if you intend to replace that specific file. Files from 0.2 carry no ownership marker. Check the reserved path yourself before confirming. Verify the new size with `stat` and the priority with `swapon --show`. For Btrfs compare `btrfs inspect-internal map-swapfile -r /pse-swap/swapfile` with the new page offset. A dedicated subvolume keeps the file out of root snapshots. Active swap can restrict snapshots and relocation.
5. Restart. Compare `/proc/cmdline` with the selected settings. Save your work. Record `cat /proc/sys/kernel/random/boot_id` and keep a terminal open with a random value stored only in a shell variable. **Test hibernation** asks before calling logind. After waking, verify both the boot ID and the value. A new boot ID means a cold boot. Disabling managed hibernation keeps swap.

If a rebuild fails, check that the original file and settings are back. If recovery is incomplete, do not restart. Have an administrator inspect `pending` in the recovery directory below. It lists boot configuration paths and their backup copies. A dash records a previously absent file. The sibling file ending in `.replacement` can hold the original swap. Check both files against active swap and the configured offset before recovery.

### Existing system settings

Use **Refresh** after making a change outside System Settings. Compare the overview switch with `swapon --show`, including zram. Switch to Advanced to see the selected area. For a single supported swap entry in `/etc/fstab` with an invalid or repeated priority, select the replacement checkbox and set the priority. Apply and check that comments and unrelated entries survive.

On a machine with an existing static resume device, compare the Hibernation switch and selected storage with `/sys/power/resume`, `/sys/power/resume_offset`, the active swap areas and [systemd sleep settings](https://manpages.debian.org/trixie/systemd/systemd-sleep.conf.5.en.html). A delay of 7200 seconds should show 120 minutes. Check Reset before applying changes. A protected swap file may need administrator authorization for its physical offset check.

For an existing target configured outside the page, Apply uses a systemd sleep override. It leaves the boot loader, initial RAM disk and swap in place. Disabling hibernation this way keeps the resume arguments for later use. Confirm the effective settings with `systemd-analyze cat-config systemd/sleep.conf`. If a later file overrides a change, the helper restores the previous settings. Changing targets or repairing the boot files in this case requires a separate boot configuration change. An offset alone cannot identify a target.

Trusted Platform Module still provides inspection only. Check that refreshing picks up a changed device access permission.

### Test disk passphrases

Use a snapshot of a disposable guest. Install the common package, Disk Encryption and the matching system service. Prepare separate test disks with LUKS1 and LUKS2 and known test passphrases. Keep a separate backup. Leave each disk attached and avoid other writers throughout an operation.

1. Open **Disk Encryption**. Compare the mapping and mount information with `lsblk -f`. Choose **Manage encryption…**, expand **Technical details** and compare the UUID, cipher, key size, token associations and slots with `cryptsetup luksDump` for that disk. Verify the original passphrase and try a wrong one. Neither should open a mapping.
2. Add a second passphrase. Verify it independently with `cryptsetup open --test-passphrase --key-slot N DEVICE` using the slot number and the disposable device path. Always enter secrets at the prompt.
3. Change the original using the second as recovery. Check the new slot, the recovery slot and the retired slot independently. Cancel a removal and check again. Remove one passphrase and confirm the last one remains protected.
4. Open the dialog, add a passphrase externally and try the old selection. The service should refuse it. Reopen the dialog and confirm the new slot appears. Check that denied authorization leaves the header intact.

The service supports ordinary passphrases on uniquely identified block devices with attached headers. You need a free slot to add or change a passphrase. Token slots, ignored slots and unbound keys are unavailable. A fixed startup slot can block retirement. A slot alone cannot tell you whether a startup script uses its credential. Verify your boot and recovery arrangements separately.

#### Secondary drives

Use a disposable guest with an ext4 root directly on LUKS and /etc on that filesystem. Attach a second encrypted drive. On both LUKS versions, try **Back up header**, add a recovery key and verify both keys separately. Test cancellation and denied access. Check that export refuses existing files. Cancel at the print warning. Close the secondary disk and restore the earlier header. Only the original key should work. Backups under /var/lib/pse-header-* and pre-restore copies under /var/lib/pse-luks-* are sensitive. Keep a separate offline backup for a lost or unreadable header.

Open a secondary ext4 volume directly on LUKS. Check that **Enable automatic mounting** adds a private key under /etc and optional entries in crypttab and fstab. Verify the key independently. Check the original passphrase again. Reboot with the drive attached and check the proposed folder under /mnt. Repeat without the drive. Linux should start without prompting for the missing drive.

On a snapshot, block the fstab write after enrollment. Restore write access, reopen the dialog and confirm reuse. Check that the header and key stay identical and each table gains one entry. Repeat with a full header and a working key enrolled outside the app. A wrong key, a replacement after inspection or a key mounted from unprotected storage must leave both tables unchanged.

Disable and re-enable the pair. Check that unrelated lines survive and no new slots appear. Changes take effect at the next boot. An administrator can compare the tables with the protected copies in /var/lib/pse-startup-* after an interrupted write. Keep the key until an independent passphrase works and you know which slot it uses. Disabling startup does not revoke a key.

#### Automatic LUKS2 header repairs

The [cryptsetup library](https://github.com/mbroz/cryptsetup/blob/v2.7.5/lib/luks2/luks2_disk_metadata.c) can restore one damaged or outdated copy from its peer during a normal header load. This can happen even if you only inspect the slots. The page leaves recovery to the library. It reports a confirmed repair separately from the result of your request. A repair that changes the reviewed header invalidates that review.

Run `build/bin/luks_test automaticRepair` on disposable images. Check the repair notice on the first inspection and its absence on the second. A successful load alone does not prove a repair. Detection checks for one rewritten copy, an unchanged peer, matching metadata and valid SHA-256 or SHA-512 checksums. An unreadable copy or an unfamiliar format can prevent confirmation.

The Debian guest test used a 64 KiB metadata area and 13 reserved slots. Page Down reached the last slot, Tab left the list and reopening the volume showed no second repair notice. With every slot reserved the details and Close button remained accessible.

#### Encrypted boot files

The helper follows the devices behind `/boot`, or `/` if boot files share the root filesystem. It also follows a separate `/boot/grub`. A missing or mismatched boot mount can prevent removal and replacement. Check `findmnt -T /boot`, `lsblk -f` and `/etc/fstab`, correct the mount and reopen the dialog.

[GRUB 2.12](https://www.gnu.org/software/grub/manual/grub/grub.pdf#page=92) requires PBKDF2 for LUKS2. The supported profile uses AES-XTS with plain64 and SHA-256 or SHA-512. The helper checks the recovery slot's settings and verifies its passphrase. On a boot volume with a matching slot it uses libcryptsetup's PBKDF2 benchmark for new passphrases. Ordinary data volumes keep the library defaults. For the [GRUB keyboard prompt](https://github.com/rhboot/grub2/blob/grub-2.12/grub-core/lib/crypto.c#L454), use at most 254 printable ASCII characters. Check your startup keyboard layout.

Use a disposable guest with encrypted boot storage. Try to remove the only PBKDF2 slot using an Argon2 recovery passphrase. Verify that the header is unchanged. Add a spare, test it at the GRUB prompt, then use it to change the original. Test the replacement at the same prompt before removing the spare. The helper cannot verify the modules in your firmware's boot image or custom unlock scripts.

If a write cannot be confirmed, keep the volume open and check each credential before restarting. The service can leave a private directory under `/var/lib/pse-luks-*` with the original header and an operation record. An old header can restore access with an old password. Keep it protected and ask an administrator to reconcile the slots. Restoring it blindly could discard later changes.

### Secure Boot and kernel lockdown

Compare the page with `mokutil --sb-state` if available, `cat /sys/kernel/security/lockdown` and `cat /sys/power/state`. Brackets identify the active lockdown mode. Firmware status can be unknown when the machine did not boot with UEFI or the variables are inaccessible. The page uses the kernel’s actual `disk` capability to decide whether to offer hibernation.

On Debian 13 [kernel lockdown](https://manpages.debian.org/trixie/manpages/kernel_lockdown.7.en.html) can prevent the kernel from trusting a restored memory image. Disk encryption alone cannot turn this capability on. Keep Secure Boot enabled. Check with your distribution for a supported way to protect and verify hibernation images. For a short break, use **Open Power Management** when Sleep is available. Sleep needs power.

A Debian guest booted with `lockdown=integrity` retained `mem` and lost `disk`. The service refused enablement and coordinated resize. Disabling managed hibernation preserved active swap. Fixtures independently varied firmware and lockdown status. The guest test did not change firmware keys.

### Supported changes and recovery

The [service](../helper/main.cpp) uses a fixed new path of `/pse.swap` on ext4 or `/pse-swap/swapfile` in a separate subvolume on single-device Btrfs. Only an active private file in one of those locations can be replaced. The service checks the signature, owner, size, startup settings and available space. An inactive file without a startup entry has no verified swap identity. After disabling a temporary file, an administrator must verify it before reuse. It accepts private root-owned files directly under the root directory and the managed Btrfs file, plus existing swap partitions and LVM volumes with unique UUIDs. It checks the swap signature again before use. When adding an inactive file to startup, activate it now as well so Linux can check its allocation. Unsupported startup options, ambiguous labels, duplicate entries and external swap units can prevent changes. If a systemd swap drop-in is present, the service blocks edits because the effective settings may differ from fstab.

The [zswap cache](https://docs.kernel.org/admin-guide/mm/zswap.html) affects the whole system until reboot. The default follows [Chris Down’s guidance](https://chrisdown.name/2026/03/24/zswap-vs-zram-when-to-use-what.html) for disk swap. It leaves active and configured zram alone. Even with no active zram, an enabled zramswap or zram-config service or a device section in systemd-zram-generator configuration moves disk setup to Advanced. This conservative check can also flag a generator section that is disabled by a size expression. If you explicitly add disk swap alongside zram, check for memory pressure. Immediately before stopping swap, including during rollback, the service reads the current target usage and available RAM again. It requires enough available RAM for the used swap plus 512 MiB, without counting other swap as free RAM. Possible resume settings conservatively block swapoff or disabling startup, even when the exact target cannot be identified.

A change that affects startup backs up `/etc/fstab` in `/var/lib/plasma-system-extensions/fstab.before`. The service tries to undo a failed operation. If the protected `pending` file remains, it blocks further requests. Before rebooting, have an administrator compare the recorded target, prior active flag, priority and zswap state with current settings. Check the backup belongs to that change before restoring individual entries. Preserve later administrator edits. Never unlink active swap. Clear the journal only after verifying recovery.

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

The 0.8 Debian 13 guest booted with a PIN and then, after removing that method and enrolling again, without input. With a fresh virtual TPM the journal recorded an unseal failure. The original passphrase opened the same filesystem and marker file. Both pages also recognized a method created by systemd-cryptenroll. These checks used offscreen Plasma modules, the service on a private D-Bus, a substitute authorization prompt and a software TPM.


For 0.4, `ctest --test-dir build -R '^luks$' --output-on-failure` exercised both header formats on disposable files in Debian 13 and Ubuntu 26.04. It used cryptsetup to check the resulting slots independently, including after interruption between adding and retiring a passphrase.

A networkless Debian 13 KVM guest loaded the Disk Encryption page offscreen as an unprivileged user. A guest-only Polkit rule denied and then allowed addition. Keyboard input added a passphrase on each format. Cryptsetup verified both additions. A wrong device number, duplicate UUID, stale crypttab, denied authorization and canceled removal left the test disk unchanged. A separate guest test mounted encrypted `/boot`. Direct requests to retire the only PBKDF2 slot using an Argon2 survivor failed without changing the test disk. A GRUB 2.12 CD image used `cryptomount` and read a marker from the encrypted filesystem after replacement. These checks do not exercise a desktop authentication agent, the installed bootloader or a complete firmware-to-desktop boot.

In 0.3 the Debian 13 KVM guest loaded Hibernation as a normal user without Virtual Memory installed. A guest-only Polkit rule authorized a new file, a stale offset repair and a resize from 2 to 3 GiB on ext4 and Btrfs. Repeating the plan left both generated boot files unchanged. On ext4 a forced GRUB failure restored the previous active inode, fstab, GRUB configuration and initial RAM disk. Both guests powered off and resumed with the same boot ID and a surviving process holding an in-memory random value. QEMU used the generated resume arguments and rebuilt initial RAM disk directly. This tests the kernel path separately from firmware boot and the desktop logind prompt.

For 0.2, the swapStopSafety, swapSetupControls, swapOwnership and swapStartup fixtures cover recommendations, navigation, reset, capacity limits, unallocated space, startup edits and stale state. The other eight cases below continue to exercise the read-only inventory.

In a networkless Debian 13 QEMU guest, the service created 1 GiB files on ext4 and Btrfs, changed priority and startup behavior, deactivated and reactivated swap, and enabled zswap. A preformatted GPT swap partition worked with udev running. A test-only Polkit rule allowed the offscreen KCM to apply settings as a desktop user. Separate checks covered denied authorization, an occupied path, changed fstab, a failed allocation or activation, a possible resume target and a 448 MiB guest with insufficient headroom. A guest test changed the reported RAM after initial validation and confirmed both stop paths kept swap active. Other tests checked that an enabled but stopped manager invalidated an older proposal, that changing startup priority left the running priority alone, and that denial kept the warning visible until acknowledgment. This did not test an interactive password prompt, LVM changes, a full reboot or real hibernation.

### Earlier 0.1 baseline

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

Hibernation compares the running command line, kernel resume values, initramfs-tools' `conf.d/resume` and literal arguments in GRUB defaults and `/etc/kernel/cmdline`. It never evaluates shell expressions. If a command can affect a later assignment, the page can show **Unknown** for that setting. These files cannot establish which generated entry, firmware variable or unified kernel image will control the next boot.

An unmatched apostrophe can make a resume argument look like part of a credential. Hibernation still compares the argument, but it can hide the value unless the inventory confirms it.

The [kernel describes resume offsets in pages](https://docs.kernel.org/power/swsusp-and-swap-files.html). The backend checks the first [FIEMAP extent](https://docs.kernel.org/filesystems/fiemap.html) on ext4 and uses [Btrfs-specific mapping](https://btrfs.readthedocs.io/en/latest/Swapfile.html) on Btrfs. Never infer an offset from a reused path.

Disk Encryption reports visible metadata and mapping relationships. The 0.6 tests used a disposable Debian guest with and without a virtual TPM. The tests used a substitute for the authorization prompt. They did not test physical TPM commands, early unlock or sleep on hardware. Full Kubuntu installation, bootloader variants and physical hardware remain untested.
