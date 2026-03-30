# systop

A lightweight C++17 system monitor for Linux with AMD GPU support. No build-time library dependencies — reads directly from sysfs and procfs. Uses `rocm-smi` for GPU product names and power levels, and `turbostat` for CPU power draw.

Two binaries:
- **systop** — interactive TUI with themed ANSI rendering
- **systopd** — headless daemon serving JSON over a unix socket

![C++17](https://img.shields.io/badge/C%2B%2B-17-blue) ![License](https://img.shields.io/badge/license-MIT-green) ![Platform](https://img.shields.io/badge/platform-Linux-lightgrey)

## What it monitors

| Section | Metrics |
|---------|---------|
| **GPU** | Usage %, VRAM %, clocks (SCLK/MCLK), temps (edge/junction/mem), power draw/cap, fan RPM/%, marketing name, power level |
| **CPU** | Per-core busy %, frequency, package/CCD temps, power draw (via turbostat) |
| **RAM** | Total, used, available, cached, utilization bar |
| **NET** | Per-interface RX/TX bandwidth, packets/s, utilization %, min/max tracking |

## Building

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

**Build requirements:** C++17 compiler, CMake 3.16+. No library dependencies.

**Runtime requirements:**
- `rocm-smi` — GPU marketing names and power level reporting (optional, degrades gracefully)
- `turbostat` + passwordless sudo — CPU package/core power draw (optional)

## Running

### TUI mode

```bash
./systop
```

**Keyboard controls:**

| Key | Action |
|-----|--------|
| `G` | Toggle GPU panel |
| `C` | Toggle CPU panel |
| `R` | Toggle RAM panel |
| `N` | Toggle NET panel |
| `V` | GPU visibility selector |
| `T` | Cycle color themes |
| `S` | Cycle update speed (0.25s–10s) |
| `Q` | Quit |

In the GPU selector (`V`): arrow keys or `j`/`k` to navigate, `Space` to toggle, `A` all on, `N` all off.

### Daemon mode

```bash
./systopd
```

Serves JSON on `/tmp/systop.sock`. Query with:

```bash
socat - UNIX-CONNECT:/tmp/systop.sock | jq .
```

### systemd service

```bash
sudo cp systop systopd /usr/local/bin/
sudo cp systopd.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now systopd
```

## Deploying to another system

### Quick deploy (copy binaries)

Build on the source machine, then copy the two binaries:

```bash
scp build/systop build/systopd user@target:/usr/local/bin/
scp systopd.service user@target:/etc/systemd/system/
ssh user@target 'sudo systemctl daemon-reload && sudo systemctl enable --now systopd'
```

Binaries are statically linked to libstdc++ — no C++ runtime needed on the target. Only needs a Linux kernel with sysfs/procfs (any distro).

### Build on target

```bash
# Install build tools (Ubuntu/Debian)
sudo apt install build-essential cmake

# Clone and build
git clone <repo-url> && cd robaimonitor
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)

# Install
sudo cp systop systopd /usr/local/bin/
sudo cp ../systopd.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now systopd
```

### Runtime dependencies on target

**For GPU monitoring (AMD only):**
```bash
# Ubuntu/Debian with ROCm
sudo apt install rocm-smi-lib
# Or install full ROCm: https://rocm.docs.amd.com/

# Verify
rocm-smi --showproductname
```

Without `rocm-smi`: GPU utilization, VRAM, temps, clocks, power, and fans still work (read from sysfs). Marketing name and power level fields will be blank.

**For CPU power monitoring:**
```bash
# turbostat is part of linux-tools
sudo apt install linux-tools-$(uname -r)

# Enable passwordless sudo for turbostat
echo "$USER ALL=(ALL) NOPASSWD: /usr/sbin/turbostat" | sudo tee /etc/sudoers.d/turbostat
```

Without `turbostat`: CPU load, frequencies, and temps still work. Power columns show N/A.

**Minimum (no optional deps):**

Everything except GPU names, GPU power levels, and CPU power works out of the box on any Linux system with amdgpu. No packages required.

## Architecture

```
┌────────────────────────────────────────────────┐
│                    systop                       │
│  main.cpp → Renderer (ANSI frame buffer)       │
│           → ThemeManager (10 color themes)     │
├────────────────────────────────────────────────┤
│                    systopd                      │
│  daemon.cpp → SocketApi (unix socket JSON)     │
├────────────────────────────────────────────────┤
│               Shared modules                    │
│  GpuMonitor      /sys/class/drm/*/device/*     │
│  CpuMonitor      /proc/stat + sysfs freq/temp  │
│  MemoryMonitor   /proc/meminfo                 │
│  NetworkMonitor  /sys/class/net/*/statistics/*  │
│  PowerMonitor    turbostat pipe (async)         │
│  sysfs::CachedReader  fd-cached lseek+read     │
└────────────────────────────────────────────────┘
```

All hot-path reads use persistent file descriptors with `lseek(0)` + `read()` — no `open()`/`close()` per poll cycle. GPU marketing names come from `rocm-smi --showproductname` (one-time), power levels from async `rocm-smi --showperflevel` polling.

## Themes

10 built-in 256-color themes: Default, Vivid, Mono, Ocean, Lava, Pastel, Matrix, Indigo, Warm, Neon. Cycle with `T`.

## GPU support

Targets AMD GPUs via the amdgpu sysfs interface. Tested with:
- Radeon AI PRO R9700 (gfx1201, RDNA4)
- Integrated Radeon Graphics (Ryzen APU)

Any GPU exposing `/sys/class/drm/cardN/device/gpu_busy_percent` will be detected.

## Snap package

```bash
cd snap
snapcraft
sudo snap install systop_*.snap --dangerous
```
