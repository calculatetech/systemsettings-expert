# Install Plasma System Extensions

Use these instructions for **1.0.0-rc.1**. Start with a disposable Plasma 6 system and a snapshot you can restore. For a read-only preview, [run the pages from a build directory](../README.md#try-the-pages-without-installing-them). Close System Settings and standalone pages before installing or upgrading.

## Choose a build

Build on the target distribution and release. These checks used x86-64. A package test covers discovery, startup and removal of the pages. It does not establish that the computer can wake from hibernation or unlock at startup.

| Plasma system | Build | Qt / KDE Frameworks | Checks |
| --- | --- | --- | --- |
| Debian 13 | [DEB](#debian-and-ubuntu) | 6.8 / 6.13 | Separate pages and optional service |
| Ubuntu 26.04 and Kubuntu | [DEB](#debian-and-ubuntu) | 6.10 / 6.24 | Separate pages and optional service |
| Fedora 44 | [RPM](#fedora-opensuse-and-openmandriva) | 6.11 / 6.33 | All four pages and service |
| Fedora Kinoite 44 | [Fedora RPM](#image-based-desktops) | Fedora 44 | Booted RPM layer and separate bootc image build |
| openSUSE Tumbleweed | [RPM](#fedora-opensuse-and-openmandriva) | 6.12 / 6.33 | Writable and [transactional](#image-based-desktops) installations |
| OpenMandriva ROME | [RPM](#fedora-opensuse-and-openmandriva) | 6.12 / 6.31 | All four pages and service. The tested systemd build supports TPM2 and lacks FIDO2. |
| Arch Linux and CachyOS | [PKGBUILD](#arch-linux-and-cachyos) | 6.12 / 6.33 | All four pages and service |
| Alpine 3.22 | [Source](#other-plasma-6-systems) | 6.8 / 6.13 | CMake installation on musl |

## What works on this computer?

Open the page and choose **Refresh** after an external change. The pages inspect the active kernel, storage, boot settings and available tools. Two machines running the same distribution can offer different actions.

| To do this | Check these conditions |
| --- | --- |
| Add swap | Use an existing swap area or create a private file on ext4, XFS or single-device Btrfs. On read-only roots and OSTree, file creation needs a writable mount at `/var`. Install btrfs-progs for Btrfs. With SELinux active, new Btrfs files also need `restorecon` from policycoreutils and `mkswap` with SELinux support from util-linux. A partition editor can prepare a new partition. |
| Hibernate | Use persistent swap. [Automatic EFI resume](testing.md#automatic-resume) needs a compatible systemd startup image. You can keep an existing working target. Rebuilding boot settings requires a supported GRUB and initramfs-tools setup. |
| Check a locked kernel | Look for `disk` in `/sys/power/state` and a usable mode in `/sys/power/disk`. [Secure Boot and lockdown](testing.md#secure-boot-and-kernel-lockdown) are separate checks. The app cannot enable a missing kernel capability. |
| Manage encryption | Use an existing LUKS1 or LUKS2 volume. For a FIDO2 key or TPM unlock, use a compatible LUKS2 drive and install the distribution's systemd-cryptsetup tools and token plugins. Keep an independent passphrase. |
| Unlock the system drive with a TPM | Check the [boot requirements](testing.md#system-drive-unlock) first. The service checks the actual startup image. Other boot stacks can still show TPM details and offer supported data drives. |

## Debian and Ubuntu

Build from the repository root as a regular user. The parent directory must be writable. The package builder puts seven runtime packages there. You can ignore the extra `-dbgsym` packages unless you need debugging symbols.

```sh
sudo apt-get update
sudo apt-get install build-essential
sudo apt-get build-dep .
dpkg-buildpackage -b -us -uc
```

To try just **Virtual Memory** on a Plasma desktop, install the common files and one [page package](../README.md#find-a-page). The service is optional. Leave it out for inspection.

```sh
sudo apt-get install --no-install-recommends \
  ../plasma-system-extensions-common_1.0.0~rc1_*.deb ../kcm-virtualmemory_1.0.0~rc1_*.deb
```

To install all four pages and the authorized service, use the following command instead. Supply every matching package together when upgrading from 0.8.

```sh
sudo apt-get install ../plasma-system-extensions_1.0.0~rc1_all.deb \
  ../plasma-system-extensions-common_1.0.0~rc1_*.deb \
  ../plasma-system-extensions-service_1.0.0~rc1_*.deb \
  ../kcm-virtualmemory_1.0.0~rc1_*.deb ../kcm-hibernation_1.0.0~rc1_*.deb \
  ../kcm-disk-encryption_1.0.0~rc1_*.deb ../kcm-tpm_1.0.0~rc1_*.deb
```

Removing one page can also remove the metapackage that selects all four. The other installed pages still work. Removing `plasma-system-extensions-service` leaves them available for inspection. To remove the full set, review the package manager's proposed changes before confirming.

```sh
sudo apt-get remove plasma-system-extensions plasma-system-extensions-service \
  kcm-virtualmemory kcm-hibernation kcm-disk-encryption kcm-tpm plasma-system-extensions-common
```

## Fedora, openSUSE and OpenMandriva

The [spec file](../packaging/plasma-system-extensions.spec) builds a single RPM with all pages and the service. On Fedora and OpenMandriva, install `rpm-build` and use `sudo dnf builddep packaging/plasma-system-extensions.spec` with the builddep plugin. On Tumbleweed, install the build requirements with Zypper.

```sh
sudo zypper install rpm-build gcc-c++ cmake ninja extra-cmake-modules gettext-tools pkgconf-pkg-config \
  qt6-quick-devel qt6-printsupport-devel kf6-kcoreaddons-devel kf6-kcmutils-devel \
  kf6-ki18n-devel kf6-kirigami-devel libarchive-devel libcryptsetup-devel libfido2-devel tpm2-0-tss-devel
```

Run [rpmbuild](https://rpm.org/docs/6.0.x/man/rpmbuild.1) as a regular user in a clean Git checkout of the candidate. The archive includes the current commit. It excludes uncommitted files. If you already have the candidate source archive, copy it into `"$top/SOURCES"` under the same name and skip the `git archive` step.

```sh
top=$(mktemp -d)
mkdir -p "$top/SOURCES"
name=plasma-system-extensions-1.0.0-rc.1
git archive --format=tar.gz --prefix="$name/" -o "$top/SOURCES/$name.tar.gz" HEAD
rpmbuild -bb --define "_topdir $top" packaging/plasma-system-extensions.spec
rpmfile=$(find "$top/RPMS" -name 'plasma-system-extensions-1*.rpm' -print -quit)
rpm -qip "$rpmfile"
```

On a writable system use `sudo dnf install "$rpmfile"` or `sudo zypper install "$rpmfile"`. Use the same package manager's `remove plasma-system-extensions` command to uninstall. Only accept local packages from a trusted build. Image-based hosts need a new deployment.

## Arch Linux and CachyOS

Install `base-devel` and inspect the [PKGBUILD](../packaging/PKGBUILD). Use a build path without spaces so Arch's default debug flags work. Choose which source to build.

- **Release candidate** — Save the [raw PKGBUILD](https://raw.githubusercontent.com/calculatetech/systemsettings-expert/main/packaging/PKGBUILD) as `PKGBUILD` in an empty directory outside the checkout. Open a terminal there. The recipe downloads the release named in the file and checks its SHA-256 checksum.
- **Local source** — From the repository root, run `cd packaging`. The recipe uses the surrounding checkout, including your local changes.

Run [makepkg](https://man.archlinux.org/man/makepkg.8.en) as a regular user. The `-C` option clears the previous build's source directory. The `-f` option rebuilds the package even if the version is unchanged.

```sh
makepkg -Cfsi
```

To upgrade, download the new recipe or update your checkout and repeat the build. Remove the package with `sudo pacman -R plasma-system-extensions`.

## Image-based desktops

On **Fedora Kinoite**, build the Fedora RPM against the matching release. Copy it to the host. [Layer the local RPM](https://coreos.github.io/rpm-ostree/administrator-handbook/) and restart into the new deployment.

```sh
sudo rpm-ostree install ./plasma-system-extensions-1*.rpm
rpm-ostree status
```

After restarting, check `rpm -q plasma-system-extensions` and run the [desktop checks](#check-the-installation). To remove the layer, use `sudo rpm-ostree uninstall plasma-system-extensions` and restart again. Keep a working deployment available in the boot menu.

On **[transactional openSUSE](https://manpages.opensuse.org/Tumbleweed/transactional-update/transactional-update.8.en.html)**, copy the matching RPM to the host. Use its full path under `/var/tmp` and check the package source before accepting it. These steps were tested on Tumbleweed with a read-only Btrfs root.

```sh
sudo transactional-update pkg install /var/tmp/plasma-system-extensions-1.0.0~rc1-1.x86_64.rpm
```

Restart into the new snapshot and run the [desktop checks](#check-the-installation). To remove the package, use `sudo transactional-update pkg remove plasma-system-extensions` and restart. The running snapshot keeps its pages and service until you restart.

A toolbox can build a package. The running desktop and system bus need the installed files on the host.

If you maintain a [bootc image](https://bootc.dev/bootc/building/bootc-building-images.7.html), include the package when building the image. On a Fedora Kinoite 44 base with all dependencies installed, place your trusted Fedora 44 RPM in the build context as `pse.rpm`. Add the following after `FROM` in your Containerfile. The temporary mounts keep package manager logs and caches out of the image.

```dockerfile
RUN --mount=type=bind,source=pse.rpm,target=/tmp/pse.rpm \
    --mount=type=tmpfs,target=/run \
    --mount=type=tmpfs,target=/var/log \
    --mount=type=tmpfs,target=/var/cache \
    dnf -y --disable-repo='*' --setopt=install_weak_deps=False install /tmp/pse.rpm && \
    rpm -V plasma-system-extensions
RUN bootc container lint
```

The candidate image passed [bootc's static checks](https://bootc.dev/bootc/man/bootc-container-lint.8.html) and all four pages opened in a container. Test the actual deployment in a guest before rolling it out.

## Other Plasma 6 systems

Use a Linux toolchain with C++20, CMake 3.22 or newer, Ninja, gettext, pkg-config and Extra CMake Modules 6. Provide Qt 6.6 or newer with Quick, Concurrent, D-Bus, Widgets and Print Support. Install KDE Frameworks 6 CoreAddons, KCMUtils, I18n and Kirigami plus their QML modules. The native libraries are libarchive, libcryptsetup, libfido2, tss2-sys and tss2-tcti-device.

Stage a package as a regular user. [Use the Qt installation paths](https://api.kde.org/ecm/kde-module/KDEInstallDirs6.html) so Plasma can find the plugins. On Alpine 3.22 add `-DKDE_INSTALL_LIBDIR=lib -DKDE_INSTALL_LIBEXECDIR=libexec` to the first command so the loader finds the shared library. Use a new, empty staging directory. Review the files before packaging them for your distribution.

```sh
cmake -S . -B build-package -G Ninja -DCMAKE_INSTALL_PREFIX=/usr \
  -DKDE_INSTALL_USE_QT_SYS_PATHS=ON -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-package
stage=$(mktemp -d)
DESTDIR="$stage" cmake --install build-package
find "$stage" -type f
```

Package all four plugins, desktop entries, the shared library and translations. For writes, include the helper, its system bus service and policy, and the Polkit actions. The activation file's `Exec=` path must match the helper on the installed system. Run the [test suite](../README.md#try-the-pages-without-installing-them) separately with testing enabled.

Systems with other init software can still load the pages. Features that depend on systemd require the corresponding services and tools. The sleep policy tests use `systemd-analyze` to read time intervals.

## Check the installation

Open System Settings as your regular user. Search for **swap**, **hibernate**, **LUKS** and **TPM**. If a page is missing, close System Settings, run `kbuildsycoca6 --noincremental` and try again. For standalone checks install the distribution's `kcmshell6` tool.

```sh
kcmshell6 --list | grep -E '^kcm_(virtualmemory|hibernation|diskencryption|tpm)[[:space:]]'
kcmshell6 kcm_virtualmemory
```

Use **Check as Administrator…** for a protected read. A working system D-Bus, Polkit and a session authentication agent are required for privileged actions. Check `/usr/share/dbus-1/system-services/org.kde.PlasmaSwap.service` if activation fails. The helper starts on demand and exits when idle.

**Removing the software preserves the changes you made.** Swap files, startup entries, sleep settings and enrolled keys can remain active. Before changing any of them, confirm the right volume and verify an independent recovery passphrase. Use the [recovery guide](testing.md#supported-changes-and-recovery) if a write stopped partway through. Changing system deployments does not roll back LUKS headers or files on shared storage.
