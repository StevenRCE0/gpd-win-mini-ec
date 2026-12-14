# gpd-win-mini-ec

Linux kernel driver for the **GPD Win Mini** (2024 `G1617-01` / 2025 `G1617-02`) ITE **IT5570E** Embedded Controller.

It replaces `gpd_fan` as the single mutex-serialized owner of EC I/O ports `0x4E–0x4F`, keeping the standard `gpdfan` hwmon interface while exposing the keyboard backlight natively to Linux and GNOME:

- **`/sys/class/leds/gpd::kbd_backlight`** (`0..255`, `LED_BRIGHT_HW_CHANGED`) — picked up automatically by UPower, GNOME Shell Quick Settings (smooth 0–100% brightness slider + toggle), `gsd-power` (idle blank / screen lock / wake), and `brightnessctl`.
- **No more 30-second EC cutoff** — the IT5570E firmware hardcodes a 30-second countdown in EC SRAM (`0x03E1`) that only resets on physical matrix keypresses. While the backlight is enabled (`0x03E2 != 0`), this driver tops up `0x03E1` so the OS/desktop controls idle blanking instead.
- **Live `Fn+Space` sync** — physical `Fn+Space` toggles still work and sync back to UPower/GNOME OSD within 500 ms.
- **Hardware safety intact** — lid-close and suspend/S0 gating stay enforced by the EC firmware itself; no EC flash is modified.

## Quick Start (Fedora COPR)

> **Secure Boot:**
> - On **Fedora Workstation**, generate and enroll an `akmods` MOK key once per machine, then reboot through **Enroll MOK** in MokManager:
>   ```bash
>   sudo kmodgenca -a
>   sudo mokutil --import /etc/pki/akmods/certs/public_key.der
>   ```
> - On **Fedora Silverblue / Kinoite**, `rpm-ostree` runs `akmods-ostree-post` in an isolated sandbox that cannot read host `/etc/pki/akmods/`. Package your local MOK key into a local `akmods-keys` RPM (for example using [silverblue-akmods-keys](https://github.com/CheariX/silverblue-akmods-keys)) and layer it alongside `akmod-gpd-win-mini-ec` so every kernel upgrade signs automatically.

### Fedora Silverblue / Kinoite (Atomic)

```bash
VER="$(rpm -E %fedora)"
sudo curl -fsSL "https://copr.fedorainfracloud.org/coprs/stevenrce0/gpd-win-mini-ec/repo/fedora-${VER}/stevenrce0-gpd-win-mini-ec-fedora-${VER}.repo" \
  -o /etc/yum.repos.d/_copr:copr.fedorainfracloud.org:stevenrce0:gpd-win-mini-ec.repo
sudo rpm-ostree install akmod-gpd-win-mini-ec
systemctl reboot
```

### Fedora Workstation

```bash
sudo dnf copr enable stevenrce0/gpd-win-mini-ec
sudo dnf install akmod-gpd-win-mini-ec
sudo akmods --force
systemctl reboot
```

After reboot, open **GNOME Quick Settings** for the native **Keyboard** backlight slider, or check `cat /sys/bus/platform/devices/gpd_win_mini_ec/kbd_status`.

## Verified EC Register Map (ITE IT5570E)

Accessed via the ITE SuperIO/EC indirect RAM sequence on I/O ports `0x4E` / `0x4F` (same protocol as mainline `drivers/hwmon/gpd-fan.c`):

| EC Address | Function | Notes |
| --- | --- | --- |
| `0x2000..0x2002` | ITE Chip ID & version | `0x55`, `0x70` (IT5570E) |
| `0x03E1` | Keyboard backlight countdown timer | Seconds (`0..255`); EC resets to `0x1E` (30) on matrix key press, decrements 1/s |
| `0x03E2` | Keyboard backlight target brightness | `0x00` off, `0x7F` dim, `0xFF` bright (accepts any `0..255`) |
| `0x1803` | Hardware PWM `DCR1` | Active duty cycle when `GPCRA1 == 0x00` |
| `0x1611` | Pin control `GPCRA1` | `0x00` = PWM1 output, `0x40` = GPIO output (off) |
| `0x0478..0x0479` | Fan RPM | Big-endian `u16` |
| `0x047A` | Fan PWM | `0x00` = auto, `1..244` = manual |

Verified against IT5570E firmware disassembly and live hardware on GPD Win Mini 2024 (`G1617-01`, Ryzen 7 8840U, BIOS `1.06`, EC `2.15`).

## Building from Source (Local akmod)

Packaging as a Fedora `akmod` RPM lets `akmods` automatically rebuild and MOK-sign the module on every kernel update as a single Silverblue layer.

### 1. Build the akmod RPMs

```bash
./packaging/build-akmod.sh
```

This produces `dist/akmod-gpd-win-mini-ec-*.rpm`, `dist/gpd-win-mini-ec-kmod-common-*.rpm`, and `dist/gpd-win-mini-ec-kmod-*.src.rpm` inside a Fedora container without polluting the host.

### 2. Install local RPMs

On **Fedora Silverblue / Kinoite** (or run `./packaging/install-silverblue.sh`):
```bash
rpm-ostree install ./dist/gpd-win-mini-ec-kmod-common-*.rpm ./dist/akmod-gpd-win-mini-ec-*.rpm
systemctl reboot
```

On **Fedora Workstation**:
```bash
sudo dnf install ./dist/gpd-win-mini-ec-kmod-common-*.rpm ./dist/akmod-gpd-win-mini-ec-*.rpm
sudo akmods --force
sudo systemctl reboot
```

## Sysfs & Module Parameters

- `/sys/class/leds/gpd::kbd_backlight/brightness` (`0..255`)
- `/sys/bus/platform/devices/gpd_win_mini_ec/kbd_status` (read-only chip, backlight, and fan summary)
- `/sys/bus/platform/devices/gpd_win_mini_ec/kbd_timer` (read/write EC countdown `0..255`s)
- `/sys/bus/platform/devices/gpd_win_mini_ec/kbd_keepalive` (`1` = keep EC timer topped up, `0` = stock 30s EC timeout)

Module parameters:
- `keepalive=1` (default `1`)
- `write_enable=1` (default `1`; set `0` for strictly read-only inspection)
- `timer_reg=0x03E1`, `bright_reg=0x03E2`
- `force=0` (set `1` to bypass the `G1617-01`/`G1617-02` DMI check)

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).
