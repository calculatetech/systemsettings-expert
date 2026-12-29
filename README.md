# Plasma System Extensions

**Why does Linux have working swap but nowhere to hibernate?** Open Virtual Memory in KDE System Settings. If the only active swap is zram, it lives in compressed RAM. That helps when memory runs low, but the data disappears when power goes off. Open Hibernation to see what persistent storage the system can use instead.

Plasma System Extensions brings four searchable pages to Plasma 6. You can follow a swap file from current use to startup settings and see where Linux expects to find a saved session. Each page works on its own.

## When a swap file moves

Suppose you recreate a swap file at the same path. Linux can use the new file right away, even if the boot settings still point to its old location on disk.

In the [ext4 test case](docs/testing.md#what-the-checks-showed), Virtual Memory and Hibernation both find the same file. Hibernation shows that the boot settings point to page **32** and the file now starts at page **64**. It previews `resume_offset=64` so you can see exactly what changed.

**Version 0.1 is read-only.** It never edits boot settings or puts your computer to sleep. If Linux restricts access to a swap file, the page explains what it could not verify. A matching offset alone cannot guarantee a successful resume.

## Find a page

| Search in System Settings | Open | What you can check | Debian package |
| --- | --- | --- | --- |
| swap, zram | System → Virtual Memory | Which swap areas are active, how much they use and which should start at boot | `kcm-virtualmemory` |
| resume, hibernate | System → Hibernation | Whether the resume device and file location agree with active swap | `kcm-hibernation` |
| LUKS, disk | Security & Privacy → Disk Encryption | Which volumes are encrypted, unlocked or mounted | `kcm-disk-encryption` |
| TPM, PIN | Security & Privacy → Trusted Platform Module | Which TPM device Linux sees, its version and whether you can access it | `kcm-tpm` |

Press **F5** to refresh or **Page Up** and **Page Down** to scroll. The pages are available in English and German.

## Try 0.1 without installing it

On a Debian 13 Plasma desktop, run these commands from the repository root. Only the dependencies need administrator access.

```sh
sudo apt-get update
sudo apt-get install --no-install-recommends build-essential libkf6kcmutils-bin
sudo apt-get build-dep --no-install-recommends .
cmake -S . -B build -G Ninja -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
ctest --test-dir build -R inventory --output-on-failure
```

Open the first page as your regular desktop user. Close it before opening the next one.

```sh
export QT_PLUGIN_PATH="$PWD/build/bin${QT_PLUGIN_PATH:+:$QT_PLUGIN_PATH}"
export LD_LIBRARY_PATH="$PWD/build/bin${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
kcmshell6 kcm_virtualmemory
kcmshell6 kcm_hibernation
kcmshell6 kcm_diskencryption
kcmshell6 kcm_tpm
```

The [testing guide](docs/testing.md) covers standalone tools, package installation, desktop checks and hardware limits. The [roadmap](docs/roadmap.md) starts with controls for existing swap in 0.2 and shows when to expect repairs, disk unlock and TPM enrollment.

## License

[GNU Lesser General Public License 2.1 or later](LICENSES/LGPL-2.1-or-later.txt). This lets KDE reuse the shared inventory and individual pages under its [licensing policy](https://community.kde.org/Policies/Licensing_Policy).
