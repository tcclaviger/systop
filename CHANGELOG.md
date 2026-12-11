# Changelog

All notable changes to this project are documented here.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- KDE Plasma 6 widget in `plasma/`, installed per user with
  `tools/install-plasmoid.sh`. It reads the collector socket and shows CPU,
  GPU, memory and network on the desktop or as a compact panel readout.
- `integrated` on each `gpu[]` entry of the socket schema. It marks a GPU that
  belongs to the CPU package, including a display iGPU that reports only its
  carve-out but allocates beyond it through GTT.

### Fixed

- GPU marketing names disappeared after the first periodic rescan, in both
  `systopd` and direct mode. They were applied to the device list only once,
  and every rescan rebuilds that list.
- `systopd` never had GPU names: `rocm-smi` cannot see the devices inside its
  sandboxed unit. Names now fall back to the PCI ID database.
- The schema documented `cpu.cores[]` as per thread. It is per physical core,
  with SMT siblings averaged.

## [1.1.0] - 2026-09-08

Initial public release of the rewritten monitor.

### Added

- `systopd`, a collector daemon that samples the system and publishes a
  read-only JSON snapshot on a unix socket. `systop` renders that snapshot and
  needs no privilege of its own.
- Unified-memory reporting. On parts that share system memory, such as the
  Ryzen AI Max series, the driver's VRAM figure is only the firmware carve-out.
  systop identifies these parts through KFD topology and reports the pool the
  GPU can actually use, labelled UMA.
- CPU package power from the powercap RAPL counter. No external package and no
  sudo rule. A shipped udev rule grants read access to the dedicated `systop`
  service account only.
- Sandboxed systemd unit running as an unprivileged account with no
  capabilities. `systemd-analyze security` scores it 1.1.
- Configuration file at `/etc/systop/systop.conf`, overridden by a per-user
  file, plus a full command line for both binaries with `--help`,
  `--version`, `--check-deps`, and `--dump-config`.
- Adaptive sampling. The collector follows the rate at which clients connect,
  bounded by `interval` and `idle_interval`.
- Optional JSON Lines metric log at an interval independent of sampling,
  rotated by logrotate via SIGHUP reopen.
- Man pages `systop(1)`, `systopd(8)`, `systop.conf(5)`.
- `tools/install-local.sh` and `tools/uninstall-local.sh` to install or remove
  the service on the local machine.
- `LICENSE` containing GPL-2.0-or-later, and an SPDX notice on every source
  file. The previous README advertised MIT but no licence text was shipped.

### Changed

- Licence corrected to GPL-2.0-or-later.
- Asynchronous GPU polling. A stalled card no longer delays the rest of a
  sample. `gpu_age_ms` in the snapshot reports how old the GPU block is.
- Steady-state cost reduced by roughly an order of magnitude, chiefly by not
  invoking `rocm-smi` on every cycle.
- Sensors the hardware does not provide are shown as `-` and named in the
  snapshot's `absent` list, never reported as zero.
- Network panel bounded by `net_max_rows`; excess interfaces fold into one
  summary row.

### Fixed

- Display iGPUs with a few compute units were credited with the entire host
  memory pool. The unified-memory check now also requires enough SIMDs to use
  it.
- `systopd --check-deps` always reported no GPUs because it enumerated devices
  without polling them.
- The unit's seccomp filter denied `@privileged`, which contains `@chown`, so
  the daemon could never hand the socket to `socket_group`. The socket stayed
  `systop:systop` and members of `adm` could not read it. `@chown` is now
  re-allowed; with no `CAP_CHOWN` the call remains bound by ordinary
  permissions.
- `systop` defaulted to `$XDG_RUNTIME_DIR/systop.sock`, a leftover from when
  it served its own socket, while `systopd` publishes at
  `/run/systop/systop.sock`. A plain `systop` therefore never found the
  collector and silently fell back to direct mode. Both now default to the
  same path. The daemon-only `--socket-mode`, `--socket-group` and
  `--no-socket` flags are no longer accepted by `systop`.

[1.1.0]: https://github.com/tcclaviger/systop/releases/tag/v1.1.0
