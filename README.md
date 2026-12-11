# systop

A lightweight C++17 system monitor for Linux. Reads GPU, CPU, memory and
network statistics directly from sysfs and procfs — no build-time library
dependencies, and no external tooling required at runtime.

![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)
![License](https://img.shields.io/badge/license-GPL--2.0--or--later-green)
![Platform](https://img.shields.io/badge/platform-Linux-lightgrey)

<img width="1374" height="1121" alt="image" src="https://github.com/user-attachments/assets/d1e93944-b041-4ff7-83c2-dd4d68bcdddc" />

Two programs:

- **`systopd`** — a collector that samples the system and publishes a
  read-only JSON snapshot on a unix socket.
- **`systop`** — a terminal display that renders that snapshot.

The split is the point. `systopd` is the only component that touches the
hardware, so `systop` needs no privilege at all, and anything able to read the
socket can consume the metrics.

## What it monitors

| Section | Metrics |
|---------|---------|
| **GPU** | Utilisation, memory used/total, clocks, edge/junction/memory temperature, power draw and cap, fan speed, performance level, marketing name |
| **CPU** | Per-core utilisation and frequency, package temperature, per-zone temperatures using the driver's own labels, package power |
| **RAM** | Total, used, available, cached, swap |
| **NET** | Per-interface RX/TX throughput, packets/s, link utilisation, peak rates |

Sensors the hardware does not provide are shown as `-`, never as `0`, so a card
with no fan fitted is not mistaken for a fan that has stopped.

## Unified memory

On GPUs that share system memory — Ryzen AI Max ("Strix Halo"), Radeon iGPUs —
`mem_info_vram_total` reports only the firmware carve-out, which is often a
tiny fraction of what the GPU can actually address. Most tools report that
number as if it were the whole of GPU memory.

Measured on a Ryzen AI MAX+ 395:

| | Reported |
|---|---|
| `mem_info_vram_total` | 512 MiB |
| Actually addressable | **120 GiB** |

systop identifies these parts through the KFD topology (`amdkfd`). It compares
the framebuffer size KFD attributes to the card against the driver's VRAM
figure; a large disagreement means the sysfs value is a carve-out. It then
checks the card's SIMD count, so a small display-only iGPU that also lacks
dedicated memory is not credited with the whole host pool. Such GPUs are
labelled **UMA** rather than **VRAM** and report the pool they can genuinely
use.

Without `amdkfd` there is no way to tell an APU from a display iGPU, so every
card is reported at the driver's VRAM figure. On a unified-memory part that is
the carve-out, which matches what other tools show. Load `amdkfd` to get the
real pool.

## CPU package power

Power is read from the powercap RAPL energy counter, so no `turbostat`, no
`linux-tools` package, and no sudo rule is needed. Despite the `intel-rapl`
naming, `intel_rapl_msr` binds AMD Zen and later, so this works on both
vendors.

The kernel ships `energy_uj` as mode `0400` owned by root, deliberately:
unrestricted access enables the PLATYPUS side channel (CVE-2020-8694 on Intel,
CVE-2020-12912 on AMD). The shipped udev rule grants group read on that one
file to the dedicated `systop` service account, which has no login shell and
runs nothing but the read-only collector.

**Do not add human users to the `systop` group.** Reading metrics never
requires it — clients read the socket, which is group-owned by `adm` precisely
so that metric readers and counter readers are different sets of accounts.

Without the rule everything else still works and power reports as unavailable.

## Installing

To build: a C++17 compiler and CMake 3.16+. No libraries.

To run the service: Linux with systemd and udev. For GPU data, the `amdgpu`
driver. For CPU package power, the `intel_rapl_msr` driver, which also covers
AMD. Anything missing degrades to a dash, never a failure.

### 1. Build

```bash
git clone https://github.com/tcclaviger/systop.git
cd systop
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

This produces `build/systop` and `build/systopd`. You can run `./build/systop`
right away. Without the service it reads sysfs directly, shows **direct** in
the status bar, and has no CPU package power.

### 2. Install the service

```bash
sudo ./tools/install-local.sh
```

It expects the `build/` directory from step 1 and does everything the service
needs:

- creates the unprivileged `systop` system account
- installs both binaries to `/usr/bin`, the unit, the config to
  `/etc/systop/systop.conf`, the udev rule, and the man pages
- applies the RAPL udev rule so the collector can read CPU package power
- creates `/run/systop` and `/var/log/systop`
- enables and starts `systopd`, then prints the socket path and the account it
  runs as

Everything it replaces is backed up under `/var/backups/systop-<timestamp>`
first.

### 3. Check it

```bash
systemctl status systopd
systop
```

The status bar should now say **systopd**. To read the socket from your own
user, see [Access](#access) below: you need to be in the `adm` group.

### Prebuilt binaries

Each [release](https://github.com/tcclaviger/systop/releases) ships
`systop-<version>-linux-x86_64.tar.gz`: the two stripped binaries plus the
unit, udev rule, config, and man pages, laid out as `usr/` and `etc/`. They
need glibc 2.38 or newer (Ubuntu 24.04, Debian 13, Fedora 39, or later). On
anything older, build from source instead.

```bash
tar xzf systop-1.1.0-linux-x86_64.tar.gz
cd systop-1.1.0-linux-x86_64
sudo cp -a usr etc /
sudo systemd-sysusers systop.conf
sudo udevadm control --reload && sudo udevadm trigger --subsystem-match=powercap
sudo systemctl daemon-reload
sudo systemctl enable --now systopd
```

That is the same end state as the install script. To remove, stop the unit
and delete the files listed in the tarball.

### Uninstall

```bash
sudo ./tools/uninstall-local.sh /var/backups/systop-<timestamp>
```

Stops the service, removes the installed files, reverts the RAPL permission,
and restores whatever the install replaced. `/etc/systop/` and
`/var/log/systop/` are left alone.

### Build options

| Option | Default | Effect |
|---|---|---|
| `SYSTOP_LTO` | `ON` | Link-time optimisation |
| `SYSTOP_STRIP` | `ON` | Strip symbols at link time |
| `SYSTOP_MINIMAL_BINARY` | `ON` | Size-oriented codegen and section GC |

## Using it

Run `systop` for the display. Keys:

| Key | Action |
|-----|--------|
| `G` `C` `R` `N` | Toggle the GPU, CPU, RAM and NET panels |
| `V` | GPU selector |
| `T` | Cycle colour themes |
| `S` | Cycle refresh: 0.1, 0.25, 0.5, 1, 2, 5, 10 seconds |
| `Q` | Quit |

Read the socket from anything (see [Consuming the data](#consuming-the-data)):

```bash
socat - UNIX-CONNECT:/run/systop/systop.sock | jq .
```

Check what optional facilities are available, and how to get the missing ones:

```bash
systopd --check-deps
```

## Configuration

`/etc/systop/systop.conf`, overridden by
`$XDG_CONFIG_HOME/systop/systop.conf`, overridden by command-line options.
`systopd --dump-config` prints the effective configuration in the same syntax.

Commonly adjusted:

```ini
interval = 1.0              # 0.05 to 3600 seconds
interfaces = physical       # physical, all, or a comma-separated list
net_max_rows = 8            # cap NET rows; the rest fold into a summary
temp_warn = 70              # colour thresholds, for parts that idle hot
temp_crit = 85
log = no                    # JSON Lines metric log
log_interval = 1.0          # 0.1 to 60 seconds, independent of interval
```

See `systop.conf(5)` for every setting.

## Consuming the data

Everything `systop` shows is available to your own programs through the
collector's socket at `/run/systop/systop.sock`.

### Access

The socket is mode `0660`, owned by `systop:adm`. A reader must be in the
`adm` group:

```bash
sudo usermod -aG adm "$USER"   # then log out and back in
```

`adm` is the conventional group for reading logs and monitoring data and
carries no other privilege. Do **not** use the `systop` group for this: it
exists only so the collector can read the RAPL energy counter, and membership
would re-open that side channel to a human account.

### Protocol

Connect, read until EOF, close. That is the whole protocol.

- Each connection returns **one** minified JSON object followed by a newline,
  then the collector closes the connection. There is no stream.
- The socket is **strictly unidirectional**. Nothing you send is read, parsed,
  or acted on. There is no request format because there are no requests.
- It is `AF_UNIX`, so it is reachable only from the local host. There is no
  network listener.

### Polling

Open a new connection for every sample you want. Do not hold one open.

- **Rate.** Connect as often as you want data. With `adaptive_sampling` on,
  which is the default, the collector times incoming connections and samples
  at the rate it is being read, bounded by `interval` (floor, default 1.0 s)
  and `idle_interval` (ceiling, default 2.0 s). Polling faster than `interval`
  returns the same sample more than once.
- **Deduplicate on `timestamp_ms`.** If two reads return the same
  `timestamp_ms`, they are the same sample.
- **Watch `gpu_age_ms`.** GPU collection runs on its own thread so one stalled
  card cannot delay a sample, which means the `gpu` block can be marginally
  older than the rest. Under normal conditions it is a few milliseconds.
- **Time out.** `systop` itself waits 1 s for a response. Treat a connection
  refusal as "collector not running" and a timeout as "collector stalled".

### Minimal reader

Python, standard library only. Reads one sample per second and prints GPU 0
utilisation and CPU package power:

```python
#!/usr/bin/env python3
import json, socket, time

SOCK = "/run/systop/systop.sock"

def sample():
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(1.0)
        s.connect(SOCK)
        buf = b""
        while chunk := s.recv(65536):
            buf += chunk
    return json.loads(buf)

last = None
while True:
    d = sample()
    if d["timestamp_ms"] != last:          # skip repeats when polling faster than the collector
        last = d["timestamp_ms"]
        gpu = d["gpu"][0] if d["gpu"] else None
        print(f'{d["timestamp_ms"]}  gpu0 {gpu["usage"] if gpu else "-"}%  '
              f'cpu {d["power"]["pkg_watt"] if d["power"]["available"] else "-"} W')
    time.sleep(1.0)
```

From the shell, either of these returns one sample:

```bash
socat - UNIX-CONNECT:/run/systop/systop.sock
python3 -c 'import socket;s=socket.socket(socket.AF_UNIX);s.connect("/run/systop/systop.sock");print(s.makefile().read())'
```

Pipe into `jq` to pick fields, for example `jq '.gpu[].mem_percent'`.

### Schema

The schema is **append-only**. Keys present in earlier releases keep their name
and meaning, so existing readers continue to work. New readers should prefer
the byte-accurate fields where both exist.

A sensor the hardware does not provide is reported as `0` **and** named in the
card's `absent` list. Check `absent` before treating a zero as a reading.

**Top level**

| Key | Type | Meaning |
|---|---|---|
| `timestamp` | int | Sample time, unix seconds |
| `timestamp_ms` | int | Sample time, unix milliseconds. Use this to deduplicate |
| `gpu_age_ms` | int | How much older the `gpu` block is than the rest of the sample |
| `gpu` | array | One object per detected GPU; empty if none |
| `cpu` | object | CPU summary and per-core detail |
| `memory` | object | System RAM and swap |
| `network` | array | One object per reported interface |
| `power` | object | CPU package power |

**`gpu[]`**

| Key | Type | Meaning |
|---|---|---|
| `index` | int | Position in the collector's device order, stable across samples |
| `usage` | int | Utilisation, percent |
| `mem_used_mb`, `mem_total_mb`, `mem_percent` | int | Memory pool in MiB and percent. On unified-memory parts this is the shared pool, not the carve-out |
| `temp_edge`, `temp_junction`, `temp_mem` | int | Temperatures, °C |
| `sclk_mhz`, `mclk_mhz` | int | Core and memory clock, MHz |
| `power_avg_w`, `power_cap_w` | int | Draw and cap, watts |
| `fan_rpm`, `fan_percent` | int | Fan speed |
| `name` | string | Marketing name from `rocm-smi`, else the product name from the PCI ID database (`pci.ids`); empty if neither has it |
| `power_level` | string | amdgpu performance level, e.g. `auto`; empty if unavailable |
| `vendor` | string | `amd` |
| `mem_model` | string | `discrete` or `unified` |
| `mem_label` | string | `VRAM` or `UMA`, the label the display uses |
| `pool_used_bytes`, `pool_total_bytes` | int | The pool the GPU can actually use, exact bytes. Same as `mem_*_mb` without rounding |
| `vram_used_bytes`, `vram_total_bytes` | int | What the driver calls VRAM. On unified parts this is only the firmware carve-out |
| `gtt_used_bytes`, `gtt_total_bytes` | int | System memory the GPU can address through GTT |
| `integrated` | bool | Part of the CPU package rather than a card with its own memory. True for every `unified` GPU, and also for a display iGPU, which keeps `mem_model` `discrete` and reports only its carve-out but allocates beyond it through GTT |
| `absent` | array of string | Names of sensor keys this card does not have. Their numeric fields read `0` |

**`cpu`**

| Key | Type | Meaning |
|---|---|---|
| `avg_busy` | int | Utilisation across all threads, percent |
| `avg_mhz` | int | Mean frequency across all threads |
| `pkg_temp` | int | Package temperature, °C; `0` if not exposed |
| `ccd1_temp`, `ccd2_temp` | int | First two CCD sensors on AMD parts. Kept for compatibility; `zones` is the general form |
| `core_count`, `thread_count` | int | Physical cores and hardware threads |
| `zones[]` | array | Every temperature zone the driver labels: `{"label": "Tccd1", "celsius": 70}` |
| `cores[]` | array | Per physical core, SMT siblings combined: `core_id` (the kernel's numbering, which may have gaps between CCDs), `busy_percent`, `freq_mhz` |

**`memory`**

| Key | Type | Meaning |
|---|---|---|
| `total_kb`, `used_kb`, `avail_kb`, `cached_kb` | int | From `/proc/meminfo`, KiB |
| `percent` | int | Used, percent |
| `swap_total_kb`, `swap_used_kb` | int | Swap, KiB |

**`network[]`**

| Key | Type | Meaning |
|---|---|---|
| `name` | string | Interface name |
| `link_speed_mbps` | int | Negotiated link speed; `0` if the driver does not report one |
| `rx_bps`, `tx_bps` | int | Current throughput, bits per second |
| `rx_pps`, `tx_pps` | int | Packets per second |
| `rx_pct`, `tx_pct` | int | Throughput as percent of link speed; `0` when link speed is unknown |
| `rx_max_bps`, `rx_min_bps`, `tx_max_bps`, `tx_min_bps` | int | Peak and trough since the collector started, bits per second |
| `rx_max_mbps`, `rx_min_mbps`, `tx_max_mbps`, `tx_min_mbps` | int | The same in whole megabits. Kept for compatibility |

**`power`**

| Key | Type | Meaning |
|---|---|---|
| `available` | bool | Whether a CPU package power reading exists |
| `pkg_watt` | float | Package power, one decimal; `0.0` when unavailable |
| `source` | string | `rapl`, `turbostat`, or `none` |

### Metric log

If polling does not suit, set `log = yes` in the configuration and the
collector appends the same object to `/var/log/systop/metrics.log`, one line
per record, at `log_interval` seconds. The file is `systop:adm` mode `0640`
and rotated by logrotate. See `systop.conf(5)`.

### KDE Plasma widget

`plasma/org.kde.plasma.systop` is a Plasma 6 widget that reads the socket
with the access rules above. On the desktop it shows bars for CPU load (one per
physical core), temperature zones and package power, plus utilisation, memory,
temperatures, power and fan for each GPU, then RAM, swap and per-interface
throughput. A display iGPU is shown with everything it holds, carve-out plus
GTT, against the GTT aperture, since a full carve-out only means it has started
using system RAM. In a panel it shows a compact `C 4%  M 53%  G 98%` readout that
expands on click.

```bash
./tools/install-plasmoid.sh      # per user, no root; reruns upgrade it
```

Then right-click the desktop → **Add Widgets…** → **systop**. The socket
path, refresh interval, per-core bars and the interface filter are in the
widget's settings. It needs `python3`, which it uses to connect to the socket,
because QML has no unix-socket client. If `systopd` is down or your user is not
in `adm`, the widget says which.

## Design notes

**GPU polling is asynchronous.** `amdgpu` reads stall unpredictably when a card
is busy, and the cost scales with the number of cards. The sample loop takes
whatever the worker last published and never waits, so one slow card cannot
delay every other metric.

**The collector defers.** Both binaries drop to nice 19, and the unit adds
`IOSchedulingClass=idle`, so the monitor never competes with the work it is
measuring.

**The daemon is unprivileged.** It runs as a dedicated account with an empty
capability set under a sandboxed unit (`systemd-analyze security`: 1.1 OK,
against 9.6 for the stock `ssh`, `cron` and `docker` units on the same
machine).

**Cost.** Measured against btop at a 1 s refresh on a 16-core machine with five
GPUs: `systop` in direct mode is at parity, and the two-process stack is
roughly 2× — the difference being a second process and polling five GPUs.

## GPU support

AMD GPUs via the `amdgpu` sysfs interface, discrete and integrated. Any GPU
exposing `gpu_busy_percent` is detected. `rocm-smi` is optional and used only
once at startup for marketing names. It cannot reach the GPU devices inside the
shipped `systopd` unit, so there names come from the PCI ID database
(`hwdata`/`pciutils`) instead, which gives the product name, for example
`Radeon AI PRO R9700`.

GPU collection sits behind a vendor backend interface, so an NVIDIA backend can
be added without touching the rest. It is not implemented yet.

## Licence

GPL-2.0-or-later. See [LICENSE](LICENSE).

Copyright (C) 2026 Robert P. Smith &lt;tcclaviger@gmail.com&gt;
