# LSWTM — Linux System & Workload Task Manager

LSWTM is a C++20 Linux system monitor with a dark Dear ImGui/ImPlot desktop interface inspired by the Windows Task Manager Performance view. Its collectors read procfs, sysfs, and driver telemetry directly; it can also emit a machine-readable JSON snapshot for debugging over SSH without starting a graphical session.

## Features

- **CPU:** live overall and per-logical-CPU usage history; model, topology, frequency ranges, cache geometry, and microcode.
- **Memory:** RAM and swap usage, cache, DIMM type, and available speed metadata.
- **Storage:** disk model, firmware and capacity where available, read/write rates, temperatures, and PCIe link details.
- **GPU:** model, driver, PCIe link, clocks, VRAM, utilization, temperatures, and other telemetry exposed by the driver.
- **Processes:** searchable and sortable process list with CPU, memory, user, and command information; context actions for ending a task, changing priority, and opening its file location. Protected system processes are not eligible for destructive actions.
- **Headless snapshot:** one-shot JSON output, suitable for SSH, shell pipelines, and support diagnostics.

The GUI is built with Dear ImGui, ImPlot, SDL2, and OpenGL 3.3. ImGui and ImPlot are fetched by CMake FetchContent and cached under `.deps/`. The first configure may need network access unless the pinned dependency sources are already available locally. Headless mode uses the same executable and collectors but does not initialize SDL or require a display server.

Hardware fields depend on the kernel, device, driver, and permissions. Unavailable values are left empty or represented as unavailable rather than fabricated. For example, RAM speed may require readable SMBIOS data or root access for `dmidecode`; integrated GPU utilization depends on driver telemetry support. NVIDIA telemetry uses NVML when available; AMD and Intel telemetry is read from driver-specific sysfs interfaces and optional tools.

## Dependencies

- CMake 3.20 or newer
- A C++20 compiler (GCC or Clang)
- SDL2 development package and an OpenGL runtime for the graphical UI
- FetchContent dependencies: Dear ImGui v1.91.5, ImPlot v0.16, and GoogleTest v1.15.2 for tests

Ubuntu/Debian example:

```sh
sudo apt install build-essential cmake libsdl2-dev libgl1-mesa-dev
```

The tests and ImGui/ImPlot sources are fetched by CMake when not already present. To build collectors and tests without the UI dependencies, configure with `-DLSWTM_BUILD_UI=OFF`.

## Build and test

From the repository root:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

First-party C and C++ targets compile with `-Wall -Wextra -Werror`; third-party FetchContent sources are not forced to use the project's warning policy.

To build without the graphical frontend:

```sh
cmake -S . -B build-headless -DLSWTM_BUILD_UI=OFF
cmake --build build-headless -j
ctest --test-dir build-headless --output-on-failure
```

The `lswtm` executable's `--headless` mode is available in the normal UI build; it does not create a window. (The UI-disabled build produces collector libraries and tests, not the `lswtm` executable.)

## Headless JSON snapshot

Run a snapshot locally or over SSH:

```sh
./build/lswtm --headless
./build/lswtm --headless --interval 0.5 > snapshot.json
ssh host.example /path/to/lswtm --headless
```

`--interval` controls the delay between the two samples used to calculate rates; it is specified in seconds and defaults to one second. The output is one JSON document on standard output, including CPU identity and utilization, GPU telemetry, memory, disk, network, and process data. Redirect it to a file or pipe it to a JSON-aware tool, for example:

```sh
./build/lswtm --headless | python3 -c 'import json,sys; s=json.load(sys.stdin); print(s.keys())'
```

Use `./build/lswtm --help` for the supported command-line options. A snapshot can contain host inventory and process information; treat captured output as potentially sensitive before sharing or storing it.

## Desktop launcher and keyboard shortcut

After building, install the executable and desktop entry (the default CMake prefix is `/usr/local`; use `--prefix "$HOME/.local"` for a user install):

```sh
cmake --install build --prefix "$HOME/.local"
```

The desktop entry is installed into the XDG applications directory. The repository also provides a shortcut installer for binding **Ctrl+Shift+Esc** to LSWTM:

```sh
./scripts/install-shortcut.sh --help
./scripts/install-shortcut.sh --install
./scripts/install-shortcut.sh --uninstall
```

The installer supports XFCE, KDE Plasma, and GNOME where their configuration tools are available. It is designed to leave unrelated shortcuts alone; desktop environment versions differ, so the installer may report that a shell reload, re-login, or manual confirmation is needed. `--dry-run` previews changes without applying them. The script is user-scoped and does not require root. Shortcut installation is optional; the desktop entry can be launched from the application menu.

## Running the GUI

```sh
./build/lswtm
```

Choose the initial Performance page with `LSWTM_PAGE=cpu`, `memory`, `disk`, `gpu`, or `processes`, for example:

```sh
LSWTM_PAGE=cpu ./build/lswtm
```

## Notes and limitations

- Ordinary CPU, memory, process, disk, and network collection runs in-process and does not require a privileged daemon.
- Process termination and priority changes remain subject to Linux permissions and collector protections.
- GPU metrics and hardware identity depend on the installed driver and the data exposed through procfs/sysfs or NVML; unsupported values are unavailable.
- Data is sampled from the local host. No telemetry is uploaded by LSWTM.
