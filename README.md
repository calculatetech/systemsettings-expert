# Plasma System Extensions

**Manage swap, hibernation and encrypted drives from KDE System Settings.** See what your computer supports, change settings and check whether your drives are ready for automatic unlock.

<p>
  <a href="docs/screenshots/virtual-memory.png"><img src="docs/screenshots/virtual-memory.png" width="49%" alt="Virtual Memory showing available RAM and an active 18 GiB swap file"></a>
  <a href="docs/screenshots/hibernation.png"><img src="docs/screenshots/hibernation.png" width="49%" alt="Hibernation showing a matching resume target and a two-hour delay after suspend"></a>
  <a href="docs/screenshots/disk-encryption.png"><img src="docs/screenshots/disk-encryption.png" width="49%" alt="Disk Encryption showing an unlocked system drive and a locked backup drive"></a>
  <a href="docs/screenshots/tpm.png"><img src="docs/screenshots/tpm.png" width="49%" alt="Trusted Platform Module showing why TPM unlock is available only for the backup drive"></a>
</p>

*Plasma 6 with example drives. Select a screenshot to see it at full size.*

## Explore the settings

When memory runs low, Linux can move less-used data out of RAM. Open **Virtual Memory**, turn on **Enable swap** in the upper right, review the suggested storage and size, then choose **Apply**.

- **Overview** reuses an eligible swap area or offers a new file. You can adjust the file size and allow room for hibernation.
- **Swap Methods** shows which options are available. Expand a row to find out why. A fully partitioned disk can still have space for a file.
- **Advanced** lets you edit a proposed file straight away and set separate priorities for now and startup. You can also choose when Linux uses zswap to compress data in memory before writing it to disk.
- **Hibernation** shows whether you can hibernate now. Use the switch in the header to set up storage, repair the resume location after a swap file moves or choose how long to suspend before hibernating.
- **Disk Encryption** shows where each encrypted drive is mounted. Add a security key, make a recovery key or set a data drive to unlock when Linux starts.
- **Trusted Platform Module** can unlock a supported system drive at startup or open a data drive. Leave the PIN option on to require a PIN you choose.

**Try 1.0.0-rc.1** on a spare machine. [Choose a package for your Plasma 6 desktop](docs/installation.md) or [preview the pages from a build](#try-the-pages-without-installing-them). With the system service installed, **Apply** requests administrator authorization and can change storage and startup settings.

Build a DEB for Debian or Ubuntu, an RPM for Fedora, openSUSE or OpenMandriva, or a native package for Arch and CachyOS. On Kinoite, install the matching Fedora RPM as a layer. The [support matrix](docs/installation.md#choose-a-build) also covers source builds and other image-based desktops.

Four searchable Plasma 6 pages share the same inventory. Each works independently. If your computer has working swap but cannot hibernate, check whether it uses only zram. That keeps data in compressed RAM, which loses its contents when power goes off.

## Already set up your computer?

Choose **Refresh** to see changes made by your distribution, another tool or a terminal. Virtual Memory shows whether any swap is active. Advanced shows the selected area. If a startup priority is invalid, you can replace it without recreating the swap area.

In **Virtual Memory → Advanced**, **Use zswap now** changes the running system. For the next boot, set **Zswap at startup** to **On** or **Off**. Choose **System default** to let Linux decide. You can change either setting without creating a swap file. The [startup option](docs/testing.md#test-zswap-at-startup) uses systemd and leaves your bootloader settings alone.

Hibernation recognizes a running system with a matching resume device and active disk swap. You can change the switch, delay and mode while keeping an existing boot target. The page checks the current file location before enabling hibernation. If it cannot identify the target safely, check the details below the controls.

On some UEFI systems, Linux picks the swap area when you hibernate. If the page finds a single suitable disk target and evidence of automatic resume, it can change the sleep settings without editing boot files. Check that your startup image supports resume before relying on it. [Test a complete power-off and restore](docs/testing.md#automatic-resume) on a spare machine.

## Why is hibernation unavailable?

Open **Hibernation** to check Secure Boot, kernel lockdown and the sleep states your kernel offers. Secure Boot alone does not tell you whether hibernation works. If lockdown blocks it, a larger swap file will not help. Open **Power Management** to choose Sleep for short breaks. Save your work and shut down before the battery runs out.

A patched kernel can offer hibernation even under lockdown. The page checks for disk sleep and a usable hibernation mode. [A guest with Secure Boot and lockdown enabled resumed successfully](docs/testing.md#secure-boot-and-kernel-lockdown). Leave Secure Boot on and check with your distribution about protection for saved memory.

## When a swap file moves

Suppose you recreate a swap file at the same path. Linux can use the new file right away, even if the boot settings still point to its old location on disk.

In the [ext4 test case](docs/testing.md#what-the-checks-showed), Virtual Memory and Hibernation both find the same file. Hibernation shows that the boot settings point to page **32** and the file now starts at page **64**. It previews `resume_offset=64` so you can see exactly what changed.

On Debian 13 with GRUB and initramfs-tools, **Review repair** can verify a private file after authorization. When you resize a managed resume file, the service calculates its new position and rebuilds the boot files. Restart before hibernating. If Linux restricts access to a swap file, the page explains what it could not verify. A matching offset alone cannot guarantee a successful resume.

## Check protected settings

**Unknown** means the page needs more information. If you see **Permission denied**, choose **Check as Administrator…** in the toolbar or its overflow menu. The service reads all four pages once. The results show what the administrator can access. Choose **Refresh** to return to your own permissions. Saving changes still requires separate authorization.

## Check the security chip

Open **Security & Privacy → Trusted Platform Module**. If access is restricted, choose **Check as Administrator…**. A response confirms that the chip answered a read-only request. It cannot tell you whether the computer started with trusted software.

**Show details** reveals the manufacturer ID, firmware version, Linux driver and measurement banks. **Show registers** reveals the individual measurements.

## Unlock your system drive at startup

Open **Trusted Platform Module → Drive unlock** and select your system drive. You can also choose **TPM unlock…** beside the drive mounted at `/` in Disk Encryption. Both pages disable TPM startup unlock when the hibernation settings conflict with it. You can still manage the drive’s passphrases and use TPM unlock on eligible data drives.

If your startup image supports unlock, enter an existing passphrase and choose a PIN. The service tests both methods. Restart with your passphrase handy. If the chip cannot release the key, enter that passphrase at the startup prompt.

**Choosing no PIN lets the computer release the key on its own.** The TPM checks Secure Boot policy through PCR 7. That check alone cannot detect a replaced startup image. Only try this on a disposable machine.

The first supported setup uses a LUKS2 system drive, systemd-boot and dracut on Debian 13 amd64. Other systems show what prevents setup. Inspecting the drive leaves your boot files and firmware settings alone. [Check the requirements and test recovery](docs/testing.md#system-drive-unlock).

## Unlock a data drive with the TPM

On the TPM page, select your drive under **Drive unlock**. In Disk Encryption, choose **TPM unlock…** beside the drive. Use a locked LUKS2 data drive without startup dependencies. If the drive is already unlocked, both pages disable the button. Unmounting alone leaves the drive unlocked. Refresh the page after locking it. The dialog reads its current TPM methods, including those set up elsewhere.

Use your existing passphrase to set up unlock. The default asks for a PIN. Without a PIN, someone with your computer may be able to unlock the drive. Choose **Unlock with TPM** to open it, then mount it in your file manager. This leaves startup settings alone.

**Keep your passphrase.** Firmware or Secure Boot changes can prevent the chip from releasing the key. Choose **Unlock with passphrase** to recover your files. [Test recovery in a disposable VM](docs/testing.md#tpm-drive-unlock).

Under **Advanced**, you can also require the current firmware measurement for a data drive. After a firmware update, you may need your passphrase to set up TPM unlock again.

## Unlock a data drive with a security key

Connect one FIDO2 key that supports touch and `hmac-secret`. In **Disk Encryption**, choose **Security key…** beside a locked LUKS2 data drive. Keep a working passphrase. Enter the key’s PIN if it has one and touch the key each time it flashes, including during verification. Once unlocked, open the drive in your file manager.

Setup needs [systemd-cryptenroll](https://manpages.debian.org/trixie/systemd-cryptsetup/systemd-cryptenroll.1.en.html) 257 or newer and the systemd FIDO2 plugin for cryptsetup. This leaves startup settings alone. [Check recovery before removing a key](docs/testing.md#security-keys).

## Manage an encrypted drive

Go to **Security & Privacy → Disk Encryption**. Find your drive by its label, size and mount points. **Show details** reveals the devices behind it. Choose **Manage encryption…** and authorize management. The help icon beside the tabs explains the selected section. Open **Technical details** to see the UUID and key slots. A slot is a numbered place where LUKS stores an unlock method. Under **Passphrase**, **Verify passphrase** checks the selected slot, including credentials you set up elsewhere.

The window stays open after each action. It clears the passphrase fields and reads the drive again. You can verify a new passphrase as soon as its slot appears. **Close** leaves completed changes in place.

[Polkit](https://polkit.pages.freedesktop.org/polkit/polkit.8.html) normally remembers administrator approval for this application for a few minutes. It can cover other encrypted drives even after you close the window. Each action still checks permissions and requires the relevant disk passphrase. The toolbar check, TPM and security keys have separate permissions.

LUKS2 keeps two copies of its header. When you open **Manage encryption…** or check a passphrase, cryptsetup may automatically repair a damaged copy. Disk Encryption tells you when it confirms a repair. If a repair changed the settings, review the refreshed slots before trying again.

If you have only one passphrase, add a spare or create a recovery key first. To change or remove a passphrase, enter it and a different working passphrase for a second slot. A change puts the new passphrase in a free slot and verifies it before removing the old one. Slots linked to hardware tokens stay protected.

If boot files are encrypted, check **Startup** in the dialog. On a standard GRUB setup, pick a recovery slot that GRUB can use. Try the spare at the boot prompt before retiring the original. GRUB can take longer than Linux to check a passphrase.

**Passphrase actions take effect immediately after authorization.** Check any automatic unlock setup before removing a credential. [Try this on a disposable drive](docs/testing.md#test-disk-passphrases).

### Prepare for recovery

If your passphrase is your only way in, we recommend a recovery key. Choose **Recovery → Generate recovery key…**. This adds a spare and keeps your current passphrase. If you forget it or automatic unlock fails, type the key at the disk passphrase prompt.

Anyone with the key can unlock the drive. Keep a private copy away from it. After the service confirms the addition, use **Passphrase → Verify passphrase** to test the saved copy. A printer or print queue may retain it.

**Backup → Back up header** saves the information LUKS needs to unlock the disk. It does not copy your files. Protect the backup because old passphrases may still work with it. **Restore header…** replaces the current keys with the saved ones. It requires a closed secondary disk, a readable matching header and a working passphrase from the backup.

### Mount a data drive at startup

Unlock the secondary ext4 drive first. Choose **Passphrase → Enable automatic mounting** and review the proposed mount point. Linux keeps a separate key on your encrypted system drive and can start without the data drive attached. If setup stops after adding the key, reopen the dialog and confirm reuse. The service checks the saved key before trying again. Disabling automatic mounting keeps the key and leaves current mounts alone. See the [supported layouts and recovery steps](docs/testing.md#secondary-drives).

## Find a page

| Search in System Settings | Open | What you can check | Debian package |
| --- | --- | --- | --- |
| swap, zram | System → Virtual Memory | Which swap areas are active, how much they use and which should start at boot | `kcm-virtualmemory` |
| resume, hibernate | System → Hibernation | Whether the resume device and file location agree with active swap | `kcm-hibernation` |
| LUKS, disk | Security & Privacy → Disk Encryption | Passphrases, recovery and automatic mounting | `kcm-disk-encryption` |
| TPM, PIN | Security & Privacy → Trusted Platform Module | Drive unlock, Secure Boot, boot log and register values | `kcm-tpm` |

Press **F5** to refresh or **Page Up** and **Page Down** to scroll. The pages are available in English and German.

## Try the pages without installing them

On Debian 13 or Kubuntu 26.04, run these commands from the repository root. Only the dependencies need administrator access. Leave the service uninstalled for a preview without administrator actions.

```sh
sudo apt-get update
sudo apt-get install --no-install-recommends build-essential libkf6kcmutils-bin
sudo apt-get build-dep --no-install-recommends .
cmake -S . -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
ctest --test-dir build --output-on-failure
```

Open the first page as your regular desktop user. Close it before opening the next one.

```sh
export QML_DISABLE_DISK_CACHE=1
export QT_PLUGIN_PATH="$PWD/build/bin${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
export LD_LIBRARY_PATH="$PWD/build/bin${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
kcmshell6 kcm_virtualmemory
kcmshell6 kcm_hibernation
kcmshell6 kcm_diskencryption
kcmshell6 kcm_tpm
```

The [testing guide](docs/testing.md) covers standalone tools, package installation, desktop checks and hardware limits. The [roadmap](docs/roadmap.md) covers resizing, resume repair, disk unlock and TPM enrollment.

## License

[GNU Lesser General Public License 2.1 or later](LICENSES/LGPL-2.1-or-later.txt). This lets KDE reuse the shared inventory and individual pages under its [licensing policy](https://community.kde.org/Policies/Licensing_Policy).
