# CI rewrites Version and passes the tarball via _sourcedir.
Name:           peeklock
Version:        0.1.0
Release:        1%{?dist}
Summary:        xtrlock-style input locker for Wayland
License:        GPL-3.0-or-later AND LGPL-2.1-or-later AND MIT
URL:            https://github.com/does1tmatter/peeklock
Source0:        %{url}/archive/v%{version}/%{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  pkgconfig(gtk+-3.0)
BuildRequires:  pkgconfig(gtk-layer-shell-0)
BuildRequires:  pkgconfig(xkbcommon)
BuildRequires:  pkgconfig(wayland-client)
BuildRequires:  wayland-devel
BuildRequires:  pam-devel
Requires:       swayidle

%description
Blocks every keyboard and mouse at the kernel level while the screen keeps
updating. Type your login password (checked via PAM) to unlock.

%prep
%autosetup

%build
%make_build PREFIX=%{_prefix} VERSION=%{version}

%install
%make_install PREFIX=%{_prefix}
install -Dm644 packaging/peeklock.pam %{buildroot}%{_sysconfdir}/pam.d/peeklock
install -Dm644 packaging/70-peeklock.rules %{buildroot}%{_prefix}/lib/udev/rules.d/70-peeklock.rules
install -Dm644 packaging/peeklock-setup.desktop %{buildroot}%{_sysconfdir}/xdg/autostart/peeklock-setup.desktop

%post
# Give the seat user access to the input devices now, not at the next boot.
udevadm control --reload >/dev/null 2>&1 || :
udevadm trigger --subsystem-match=input --action=change >/dev/null 2>&1 || :
# Fresh install: make peeklock the lock screen now for everyone logged in to a desktop.
[ $1 -eq 1 ] && %{_prefix}/lib/%{name}/peeklock-setup --sessions >/dev/null 2>&1 || :

%preun
# Removal (not upgrade): put the desktop's own lock screen back for everyone logged in.
[ $1 -eq 0 ] && %{_prefix}/lib/%{name}/peeklock-setup --sessions-undo >/dev/null 2>&1 || :

%files
%license LICENSE protocol/blur.xml protocol/ext-background-effect-v1.xml
%doc README.md
%{_bindir}/peeklock
%{_prefix}/lib/%{name}/
%config(noreplace) %{_sysconfdir}/pam.d/peeklock
%{_prefix}/lib/udev/rules.d/70-peeklock.rules
%config(noreplace) %{_sysconfdir}/xdg/autostart/peeklock-setup.desktop
