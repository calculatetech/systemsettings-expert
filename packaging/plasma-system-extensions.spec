# SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
# SPDX-License-Identifier: LGPL-2.1-or-later

Name:           plasma-system-extensions
Version:        1.0.0~rc1
Release:        1%{?dist}
Summary:        Plasma 6 settings for swap, hibernation and encrypted drives
License:        LGPL-2.1-or-later
URL:            https://github.com/calculatetech/systemsettings-expert
Source0:        %{name}-1.0.0-rc.1.tar.gz
%if 0%{?mdvver}
Group:          System/Configuration/KDE
%endif

BuildRequires:  cmake gcc-c++ extra-cmake-modules /usr/bin/ninja /usr/bin/msgfmt /usr/bin/pkg-config
BuildRequires:  cmake(Qt6Quick) cmake(Qt6PrintSupport)
BuildRequires:  cmake(KF6CoreAddons) cmake(KF6KCMUtils) cmake(KF6I18n) cmake(KF6Kirigami)
BuildRequires:  pkgconfig(libarchive) pkgconfig(libcryptsetup) pkgconfig(libfido2)
BuildRequires:  pkgconfig(tss2-sys) pkgconfig(tss2-tcti-device)
Requires:       /usr/bin/kcmshell6 /usr/bin/lsblk util-linux polkit systemd
%if 0%{?suse_version}
Requires:       kf6-kcmutils-imports kf6-kirigami-imports qt6-declarative-imports
%elif 0%{?mdvver}
Requires:       qml(QtCore) qml(org.kde.kcmutils) qml(org.kde.kirigami)
%else
Requires:       kf6-kcmutils kf6-kirigami qt6-qtdeclarative
%endif
Recommends:     /usr/bin/systemd-cryptenroll btrfs-progs

%description
Manage swap, hibernation, LUKS encryption and TPM unlock in Plasma System
Settings. A system service authorizes changes through Polkit.

%prep
%setup -q -n %{name}-1.0.0-rc.1

%build
%{?set_build_flags}
cmake -S . -B build -G Ninja -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DKDE_INSTALL_USE_QT_SYS_PATHS=ON -DKDE_INSTALL_LIBEXECDIR=libexec \
    -DKDE_INSTALL_LIBDIR=%{_libdir}/%{name} -DCMAKE_INSTALL_RPATH=%{_libdir}/%{name} \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build --parallel %{?_smp_build_ncpus}

%install
DESTDIR=%{buildroot} cmake --install build

%files
%license LICENSES/LGPL-2.1-or-later.txt
%{_libdir}/%{name}/
%{_libdir}/qt6/plugins/plasma/kcms/systemsettings/kcm_*.so
%{_prefix}/libexec/pse-swap
%{_datadir}/applications/kcm_*.desktop
%{_datadir}/dbus-1/system-services/org.kde.PlasmaSwap.service
%{_datadir}/dbus-1/system.d/org.kde.PlasmaSwap.conf
%{_datadir}/polkit-1/actions/org.kde.plasmaswap.policy
%lang(de) %{_datadir}/locale/de/LC_MESSAGES/plasma-system-extensions.mo
