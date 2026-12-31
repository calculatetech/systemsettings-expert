# Plasma System Extensions Roadmap

The goal is to manage swap, hibernation, disk encryption and TPM enrollment from four independent Plasma 6 System Settings pages. Start on Debian 13 with Plasma 6.3 on Wayland. Verify Kubuntu 26.04 separately. Versions describe delivery order and may change.

Task IDs are permanent. Only one task can be active. [Testing notes](testing.md) distinguish fixture results from desktop and hardware checks.

## Active

No task is active.

## Planned next

No further tasks are planned for this release.

## Planned later

Consider in-place encryption of existing system volumes only after 1.0.

## Accepted residual risk

No residual risk is accepted.

## Declined

No task is declined.

## Completed

- ✅ **PSE-014 · Show when a data drive is already unlocked.** Disable TPM unlock for open data drives on both pages. Keep their mount points and encryption controls visible.
- ✅ **PSE-013 · Keep encryption management open.** Reuse administrator approval for related actions, refresh the drive after each operation and explain when hibernation blocks TPM startup unlock.
- ✅ **PSE-012 · Make encryption easier to manage.** Choose Recovery, Passphrase or Backup in Manage Encryption. Open help for each section to see what changes and when to use it.
- ✅ **PSE-011 · Simplify storage settings and keep zswap preferences across restarts.** Compare swap methods, edit a new swap file and [set zswap now or at startup](testing.md#test-zswap-at-startup). See hibernation availability at a glance and find each TPM unlock action beside its mount point.
- ✅ **PSE-010 · 1.0.0-rc.1 · Prepare a release candidate.** [Choose an installation method](installation.md) for a Plasma 6 desktop. The [test results](testing.md#what-the-checks-showed) cover independent Debian pages, package upgrades, removal and image-based deployment.
- ✅ **PSE-009 · 0.9 · Broaden support.** Keep the main controls visible and move details out of the way. Use FIDO2 keys or a firmware check for TPM unlock on a data drive. Manage swap on writable storage under `/var`, detect automatic EFI resume and recognize patched kernels that offer hibernation under lockdown. [Tests](testing.md#what-the-checks-showed) cover recovery, external settings and Kubuntu 26.04.
- ✅ **PSE-008 · 0.8 · Unlock boot volumes.** Set up TPM unlock for a LUKS2 system drive on supported systemd-boot and dracut systems. [Guest tests](testing.md#system-drive-unlock) confirmed PIN and unattended startup, then passphrase recovery with a replacement TPM.
- ✅ **PSE-007 · 0.7 · Unlock secondary volumes with a TPM.** Open a locked LUKS2 data drive from either TPM or Disk Encryption, with an optional PIN. [Guest tests](testing.md#tpm-drive-unlock) verified passphrase recovery and fresh enrollment after a PCR change.
- ✅ **PSE-006 · 0.6 · Inspect trusted boot.** See TPM status, Secure Boot and boot log availability. Expand device details and platform configuration registers (PCRs) separately. [Test the read-only checks](testing.md#inspect-the-tpm) with and without administrator access.
- ✅ **PSE-005 · 0.5 · Recover and unlock secondary disks.** Disk Encryption keeps mount points and actions visible while technical details stay collapsed. Generate recovery keys, back up and restore LUKS headers, and configure optional startup mounts with protected keys. [Guest tests](testing.md#secondary-drives) covered interrupted setup, delayed unlock and a missing drive.
- ✅ **PSE-004 · 0.4 · Manage LUKS1 and LUKS2 credentials.** Verify, add, change and remove passphrases. Protect startup recovery slots and report automatic header repairs detected during [disk checks](testing.md#test-disk-passphrases). Filter device lists and offer a one-time administrator check on all four pages.
- ✅ **PSE-003 · 0.3 · Resize swap and repair resume.** Header switches reflect existing system settings. Virtual Memory supports priority repairs and managed swap resizing. Hibernation supports existing sleep settings and explains Secure Boot and lockdown. [Guest tests](testing.md#test-resizing-and-hibernation) verified resume on ext4 and Btrfs.
- ✅ **PSE-002 · 0.2 · Set up swap.** Virtual Memory shows available methods and reuses eligible swap or suggests an editable size for a new ext4 or Btrfs file. Advanced controls activation, startup, priorities and zswap. [Test in a disposable guest](testing.md#test-the-swap-controls).
- ✅ **PSE-001 · 0.1 · Read-only discovery.** Four searchable pages share a C++ inventory. Fixture tests show the same ext4 file on both pages, preview a stale offset correction and explain why active zram cannot hold a resume image. [Build and test](testing.md) without privileged writes.

## Rules for all four pages

Linux is the source of truth. Show the current settings regardless of which tool wrote them. Refresh from the system and recheck before saving. Explain invalid values and let users save corrections wherever the page can do so safely. Preserve unrelated settings and explain any specific change that cannot be made.

The sections below describe the design goals. For current capabilities, see the [testing guide](testing.md).

Keep each page searchable by common terms such as swap, resume, LUKS, TPM and PIN. Check category IDs against installed Plasma metadata. Use native Kirigami controls, keyboard navigation, accessible labels and translations. Use Apply, Reset and Defaults for preferences. Give irreversible actions a separate confirmation.

Use C++20, Qt 6, QML, Kirigami, KF6 KCMUtils, CMake and Extra CMake Modules. Keep hardware discovery and policy independent of QML. Prefer UDisks2 and libcryptsetup for storage, tpm2-tss for TPM queries, systemd-cryptenroll for supported enrollment and logind over D-Bus for sleep capabilities. Check tool support at runtime.

Each module must work without its siblings installed. Put all cross-module logic in shared services. Deep-link to an installed sibling when useful and provide a self-contained explanation otherwise. Use one inventory snapshot with stable identities and separate fields for observed, configured and pending state. Distinguish unsupported, unknown, permission denied, warning, blocked and ready. Never interpret missing evidence as success.

For changes, use a narrowly scoped system D-Bus helper with per-action Polkit checks. Keep the UI unprivileged. Validate the caller, current device identity, paths, ownership, configuration fingerprints and dependencies again immediately before execution. No arbitrary commands, shell interpolation, unrestricted file writes or secret-bearing logs, arguments or plan files. Use protected credential channels. Serialize conflicting operations across modules.

Every write follows a common sequence.

1. Discover current state and dependencies. Generate a reviewable plan including effects, redacted diffs, downtime, recovery steps and reboot requirements.
2. Authorize and revalidate. Stop on stale state or ambiguous configuration. Preserve comments, permissions, unrelated entries and administrator overrides.
3. Stage changes, retain protected backups, apply in dependency order and verify each step. Use atomic replacement where possible. Keep an operation journal without secrets.
4. Re-probe. Distinguish applied, pending reboot, verified after reboot and verified after actual resume. Roll back reversible failures. For irreversible steps identify the last safe stopping point and give specific recovery instructions. Reapplying a completed plan must produce no changes.

## Virtual Memory

Provide an overview of physical memory, available memory, total and used swap, and a per-device table. Show file, partition, logical volume or zram, stable ID, backing filesystem and device, capacity, usage, priority, encryption, active state, activation at boot, configuration owner and resume role. Reconcile /proc/swaps, /proc/meminfo, block metadata, fstab and systemd swap units. Detect dynamically managed devices and avoid competing with their managers.

- Create, activate, deactivate, resize and remove managed swapfiles. Offer automatic or explicit sizing in GiB with rationale, free-space reserve and hibernation impact. Use restrictive permissions and supported allocation methods. Reject holes and unsuitable filesystems.
- Support ext4 and Btrfs separately. Use supported Btrfs swapfile tooling, check filesystem layout, compression and CoW constraints, and keep active swapfiles outside snapshotted subvolumes. Explain snapshot and relocation implications.
- Discover and manage existing swap partitions and LVM swap volumes. Allow activation, deactivation, priority, persistence and removal from configuration. Support initializing an explicitly selected unused partition after identity, signature, mount, holder and data-loss checks. Never silently format an existing filesystem. Treat creating, resizing or deleting partition boundaries as a separate partition editor workflow for the first release. Refresh inventory after returning.
- Separate temporary runtime actions from boot persistence. Support multiple swap areas and explain priority. Report zram separately. Recognize encrypted swap and distinguish persistent unlock from a fresh random key each boot.
- Before swapoff, estimate memory pressure and remaining swap headroom. Refuse unsafe operations, handle allocation failure and preserve the working configuration. Prefer staging a replacement before retiring an old file. Never unlink active swap or delete an unmanaged file as a side effect of removing a configuration entry.

### Cross-module invariant

Virtual Memory alone implements swap provisioning. Hibernation requests a shared provisioning plan when storage is missing. Hibernation owns resume configuration. Encryption and TPM changes must also check whether the affected volume contains a resume target.

When resizing, moving, disabling, replacing or removing a resume target, show the impact first. Require a valid replacement or explicit disablement of hibernation before retiring it. Recompute the backing device, UUID and page offset after allocation. Update affected boot and initramfs configuration in the same coordinated operation. Preserve a recovery path if rebuilding fails. Never assume a reused filename implies unchanged disk extents.

## Hibernation

- Enable or disable hibernation without deleting swap. Select eligible persistent swap automatically or manually. Show the chosen device, UUID, offset, capacity and reason for selection. Offer validated advanced overrides. Never add swap areas together to claim a single image will fit.
- Detect swap partitions, ext4 and Btrfs swapfiles, encrypted mappings and LVM. For files identify the backing block device and map the physical start in kernel page units. Use Btrfs map-swapfile -r where supported. Reject zram and ephemeral-key encrypted swap as resume targets. Warn about exposing memory contents on plaintext storage.
- Detect GRUB, systemd-boot, initramfs-tools, dracut and UKIs independently. Identify the authoritative source of kernel arguments, including generated entries. Preserve unrelated parameters. Detect automatic resume mechanisms before adding static overrides. Rebuild only affected artifacts and verify generated output. Keep unsupported UKI or custom boot layouts diagnostic-only.
- Configure suspend-then-hibernate, delay, battery threshold where supported and supported hibernation modes. Use systemd drop-ins. Leave lid, idle and power-button triggers with PowerDevil. Explain when Plasma hides an action despite a successful direct test.
- Check kernel sleep states, Secure Boot, lockdown, effective sleep settings, logind capabilities, Polkit authorization, inhibitors, storage capacity, early unlock order, boot parameters and NVIDIA sleep services. Show evidence and recent relevant journal errors. Never silently weaken security settings.
- Provide Review repair, Apply repair, View details and Test hibernation. Require explicit interactive confirmation for a real sleep test, warn about unsaved work and running VMs, and verify actual resume against a fresh boot. Offer a redacted diagnostic export.

## Disk Encryption

- Inspect the full storage layout. Show encrypted containers, mappings and their dependent volumes. Hide loop devices and unrelated storage. Show LUKS version, cipher, key size, UUID, mount and unlock state, occupied and available keyslots, token associations and dependencies. Support passphrase management for both LUKS1 and LUKS2.
- Add, change, verify and remove passphrases. Generate recovery keys with explicit secure display, export and print actions. Warn about print spools and retained copies. Support protected keyfiles, FIDO2 and TPM enrollment. Back up and restore LUKS headers with device matching, explicit warnings and offline safeguards.
- Coordinate crypttab and fstab for automatic unlock and mounting. Cover a secondary encrypted NVMe unlocked through a keyfile protected by encrypted root. Explain missing-drive behavior and avoid introducing boot dependencies unexpectedly.
- Verify a working independent recovery credential before modifying boot-critical enrollment. Add and verify replacements before removing old credentials. Never remove the last usable unlock path. Treat header backups as sensitive. Defer in-place encryption of existing OS volumes beyond 1.0.

## Trusted Platform Module

- Display presence, readiness, specification, manufacturer, firmware, implementation when known, device path, Secure Boot, measured boot evidence, event log availability, PCR banks and enrolled volumes. Distinguish absent hardware from denied access.
- Provide PCR inspection and explanations, policy selection, TPM-only and TPM plus PIN enrollment, recovery status, firmware-change guidance and re-enrollment. Explain expected effects of updates and changes to boot state. Do not promise that TPM presence proves boot integrity.
- Share enrollment operations with Disk Encryption. Verify early userspace can consume the enrolled token before offering root auto-unlock. On Debian, explicitly probe initramfs-tools versus dracut, included hooks, token plugins and actual boot artifacts. Never automatically migrate initramfs generators, clear the TPM or disable Secure Boot. Start with secondary volumes.

## Debian packages

Keep the four [page packages](../README.md#find-a-page) independently installable with `plasma-system-extensions-common`. Offer all four through the `plasma-system-extensions` metapackage. Add `plasma-system-extensions-service` when writes need authorization. Removing a page must preserve user storage and boot configuration.

## Regression and release gates

Use synthetic fixtures for parser and plan tests, disposable loopback images for filesystem tests and snapshot-backed QEMU/KVM guests with OVMF and swtpm for privileged integration tests. Keep real hardware checks separate and opt-in.

- Cover no swap, zram only, multiple priorities, swap partition, ext4 file, Btrfs subvolume, encrypted LVM, ephemeral swap keys, missing secondary disk and stale offsets.
- Exercise GRUB and systemd-boot with each supported initramfs stack. Verify boot, unlock, actual hibernate/resume and recovery passphrase fallback. Confirm the same boot ID and a surviving in-memory test process after resume.
- Inject insufficient space, memory pressure, failed swapoff, stale device selection, authorization denial, conflicting edits, interrupted writes, failed initramfs rebuild, TPM policy mismatch and missing recovery credentials.
- Confirm no secrets in logs or diagnostics, no unrelated configuration changes, no duplicate entries and no writes initiated by read-only views. Report detected automatic header repairs by libcryptsetup, including when the requested operation fails. Test independent module installation and removal.
- Record supported combinations with evidence. Never label fixture-only or untested hardware configurations as production verified.

## Starting references

- [KDE KCM development](https://develop.kde.org/docs/features/configuration/kcm/) and [PowerDevil](https://invent.kde.org/plasma/powerdevil)
- [Debian Trixie KCMUtils](https://packages.debian.org/trixie/libkf6kcmutils-dev) and [systemd-cryptsetup](https://packages.debian.org/trixie/systemd-cryptsetup)
- [Debian installer discussion of TPM early unlock](https://lists.debian.org/debian-boot/2025/08/msg00107.html)
- [KDE Linux TPM discussion](https://discuss.kde.org/t/kde-linux-luks-auto-unlock-via-tpm/46589)
- [Btrfs swapfiles](https://btrfs.readthedocs.io/en/latest/Swapfile.html) and [kernel swsusp documentation](https://docs.kernel.org/power/swsusp.html)
- Consult target-host manuals for systemd-cryptenroll, crypttab, systemd-sleep.conf, systemd-hibernate-resume-generator, swapon, swapoff and mkswap before implementing version-sensitive behavior.
