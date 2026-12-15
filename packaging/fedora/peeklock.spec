# CI rewrites Version and passes the tarball via _sourcedir.
Name:           peeklock
Version:        0.1.0
Release:        1%{?dist}
Summary:        xtrlock-style input locker for Wayland
License:        LicenseRef-TODO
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
Suggests:       swayidle

%description
Blocks every keyboard and mouse at the kernel level while the screen keeps
updating. Type your login password (checked via PAM) to unlock.

%prep
%autosetup

%build
%make_build PREFIX=%{_prefix}

%install
%make_install PREFIX=%{_prefix}
install -Dm644 packaging/peeklock.pam %{buildroot}%{_sysconfdir}/pam.d/peeklock
install -Dm755 kde/setup.sh %{buildroot}%{_datadir}/%{name}/kde-setup.sh

%files
%doc README.md
%{_bindir}/peeklock
%config(noreplace) %{_sysconfdir}/pam.d/peeklock
%{_datadir}/%{name}/
