# wl-gamma-loader

**English** | [Русский](README.ru.md)

A lightweight Wayland daemon written in C++20 for loading `vcgt` calibration curves from `.icc` profiles into hardware monitor gamma LUTs via the `wlr-gamma-control-unstable-v1` protocol (works with `labwc`, `sway`, `river`, `wayfire`, and other wlroots-based compositors).

## Features
- Parses table-based (8/16-bit) and formula-based `vcgt` tags from `.icc` profiles with no external ICC library dependencies (only `libwayland-client` is required).
- Linearly interpolates calibration curves to match each output's hardware LUT size (`gamma_size`).
- Per-output profile assignment (`DP-1`, `eDP-1`, ...) plus `*` as a wildcard fallback.
- Hotplug support for connecting/disconnecting monitors on the fly.
- Automatically reapplies gamma tables after resuming from `suspend`/`hibernate` by subscribing to `logind`'s `PrepareForSleep` signal (optional, via `libsystemd`; can be disabled at runtime with `--no-sleep-watch`).
- Live config and profile reload on `SIGHUP` (`killall -HUP wl-gamma-loader`).
- Automatically restores original gamma tables on exit (`SIGINT`/`SIGTERM`).

## Build and Install
Dependencies: `g++`, `gcc`, `make`, `pkg-config`, `libwayland-dev` (`wayland-client` + `wayland-scanner`), and optionally `libsystemd-dev` (for automatic gamma reapplication after suspend/hibernate).

```bash
make                 # WITH_SYSTEMD=auto (enables libsystemd if installed)
make WITH_SYSTEMD=0  # build without libsystemd dependency
make install         # installs to ~/.local/bin/wl-gamma-loader
```

## Usage

List connected outputs and their hardware gamma LUT sizes:
```bash
wl-gamma-loader --list
```

Pass profiles via command-line arguments:
```bash
wl-gamma-loader DP-1="~/.local/share/icc/monitor.icc" eDP-1="~/.local/share/icc/laptop.icc"
```

Or use a configuration file (`~/.config/wl-gamma-loader.conf` by default when no arguments are given):
```ini
# Format: OUTPUT_NAME = PATH_TO_ICC (or "linear" to reset)
DP-1  = ~/.local/share/icc/monitor.icc
eDP-1 = ~/.local/share/icc/laptop.icc
```

```bash
wl-gamma-loader
wl-gamma-loader -c /path/to/custom.conf
```

Autostart in `~/.config/labwc/autostart` with logging to the systemd journal:
```sh
systemd-cat -t wl-gamma-loader --stderr-priority=warning wl-gamma-loader &
```

> **Note:** Per the `wlr-gamma-control-unstable-v1` specification, hardware gamma tables remain active only while `wl-gamma-loader` is running. It cannot be used simultaneously with `wlsunset` / `gammastep` on the same output.

## AI Disclosure
This project was written with AI assistance, reviewed, and tested on real hardware.
