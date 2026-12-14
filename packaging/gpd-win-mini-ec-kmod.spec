%global buildforkernels akmod
%global debug_package %{nil}

%global kmod_name gpd-win-mini-ec
%global mod_name gpd_win_mini_ec

Name:           %{kmod_name}-kmod
Version:        0.1.0
Release:        1%{?dist}
Summary:        GPD Win Mini ITE IT5570E EC kernel driver (fan + keyboard backlight)

License:        GPL-2.0-or-later
URL:            https://github.com/StevenRCE0/gpd-win-mini-ec
Source0:        %{kmod_name}-%{version}.tar.gz

BuildRequires:  %{_bindir}/kmodtool
BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  elfutils-libelf-devel
BuildRequires:  systemd-rpm-macros

# Expand kmodtool subpackages (akmod-gpd-win-mini-ec or kmod-gpd-win-mini-ec-<kver>)
%{expand:%(kmodtool --target %{_target_cpu} --repo fedora --kmodname %{kmod_name} %{?buildforkernels:--%{buildforkernels}} %{?kernels:--for-kernels "%{?kernels}"} 2>/dev/null)}

%description
Unified ITE IT5570E Embedded Controller driver for the GPD Win Mini
(2024 G1617-01 / 2025 G1617-02). Owns EC I/O ports 0x4E-0x4F under a single
mutex to provide both the gpdfan hwmon interface and native Linux/UPower/GNOME
keyboard backlight control (/sys/class/leds/gpd::kbd_backlight) without the
hardcoded 30-second EC timeout.

%if "%{?buildforkernels}" == "akmod"
%package -n %{kmod_name}-kmod-common
Summary:        Common configuration for %{kmod_name}-kmod
BuildArch:      noarch
Provides:       %{kmod_name}-kmod-common = %{version}-%{release}

%description -n %{kmod_name}-kmod-common
Modprobe and modules-load configuration files for the GPD Win Mini EC driver.

%files -n %{kmod_name}-kmod-common
%license LICENSE
%doc README.md
%{_modprobedir}/%{kmod_name}.conf
%{_modulesloaddir}/%{kmod_name}.conf
%endif

%prep
%{?kmodtool_check}
kmodtool --target %{_target_cpu} --repo fedora --kmodname %{kmod_name} %{?buildforkernels:--%{buildforkernels}} %{?kernels:--for-kernels "%{?kernels}"} 2>/dev/null

%autosetup -n %{kmod_name}-%{version}

for kernel_version in %{?kernel_versions}; do
    mkdir -p _kmod_build_${kernel_version%%___*}
    cp -a gpd_win_mini_ec.c Makefile _kmod_build_${kernel_version%%___*}/
done

%build
for kernel_version in %{?kernel_versions}; do
    make V=1 %{?_smp_mflags} \
        -C "${kernel_version##*___}" \
        M="${PWD}/_kmod_build_${kernel_version%%___*}" \
        modules
done

%install
for kernel_version in %{?kernel_versions}; do
    install -D -m 0755 \
        "_kmod_build_${kernel_version%%___*}/%{mod_name}.ko" \
        "%{buildroot}%{kmodinstdir_prefix}/${kernel_version%%___*}/%{kmodinstdir_postfix}/%{mod_name}.ko"
done

%if "%{?buildforkernels}" == "akmod"
install -D -m 0644 config/%{kmod_name}.modprobe.conf \
    %{buildroot}%{_modprobedir}/%{kmod_name}.conf
install -D -m 0644 config/%{kmod_name}.modules-load.conf \
    %{buildroot}%{_modulesloaddir}/%{kmod_name}.conf
%endif

%{?akmod_install}

%changelog
* Mon Dec 14 2026 GPD Win Mini EC Contributors - 0.1.0-1
- Initial akmod release for GPD Win Mini (G1617-01 / G1617-02) IT5570E EC
