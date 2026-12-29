# Plasma System Extensions

Four read-only modules for Plasma 6 System Settings share one C++20 inventory. Each module works on its own.

| Page | System Settings category | Search | Debian package |
| --- | --- | --- | --- |
| Virtual Memory | System | swap, zram | `kcm-virtualmemory` |
| Hibernation | System | resume, hibernate | `kcm-hibernation` |
| Disk Encryption | Security & Privacy | LUKS, disk | `kcm-disk-encryption` |
| Trusted Platform Module | Security & Privacy | TPM, PIN | `kcm-tpm` |

Use Refresh or F5 to read a new snapshot. Use Page Up and Page Down to scroll. English and German are available.

Virtual Memory separates current use from startup settings. Hibernation compares the resume device and offset with active swap. An offset counts kernel pages from the start of the backing device. If a single file has a stale offset, the page previews corrected parameters. It never applies them. A match cannot prove that a machine will wake successfully.

Swap files usually restrict access to root. The desktop user can still see activity, but the physical offset can remain unverified. Keep the file permissions intact. Do not run System Settings as root.

## Build and test on Debian 13

Run the commands from the project root in a disposable Trixie environment. Use root only for package installation.

```sh
apt-get update
apt-get install --no-install-recommends build-essential
apt-get build-dep --no-install-recommends .
```

Use a regular user for the build. The tests load the four plugins offscreen and inspect their QML text with synthetic system data.

```sh
cmake -S . -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
ctest --test-dir build -R inventory --output-on-failure
```

In a disposable Plasma Wayland session, run the modules directly from the build directory. Close each window before the next command.

```sh
export QT_PLUGIN_PATH="$PWD/build/bin${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
export LD_LIBRARY_PATH="$PWD/build/bin${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
kcmshell6 kcm_virtualmemory
kcmshell6 kcm_hibernation
kcmshell6 kcm_diskencryption
kcmshell6 kcm_tpm
```

## Install local packages

Start a fresh shell in the disposable desktop. Build in a writable checkout with a writable parent directory.

```sh
dpkg-buildpackage -us -uc -b
```

As root, install the common library and one page. Substitute another package name from the table for a different page.

```sh
apt-get install ../plasma-system-extensions-common_*.deb ../kcm-virtualmemory_*.deb
```

For all four pages, install the metapackage and its local dependencies together.

```sh
apt-get install ../plasma-system-extensions-common_*.deb ../plasma-system-extensions_*.deb \
  ../kcm-virtualmemory_*.deb ../kcm-hibernation_*.deb ../kcm-disk-encryption_*.deb ../kcm-tpm_*.deb
```

Reopen System Settings as the desktop user. Search for the terms in the table. The packages contain no privileged helper or configuration editor. Removing a page leaves swap, boot settings and credentials intact.

See [dependencies, validation and limits](docs/testing.md) for versions, evidence and untested configurations. The packaging uses a placeholder maintainer for local builds. Set the maintainer and establish licensing before distribution.
