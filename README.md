<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo System Monitor

Processes with search and End Task, and live graphs of the processor, memory, graphics card (NVIDIA through NVML), disks and network. It opens from the Resource Monitor in Stillo's top bar and also runs on its own.

![System Monitor](docs/readme/st-monitor.webp)

![Processor graphs](docs/readme/monitor-cpu.webp)

## Build and install

    meson setup build && meson compile -C build && meson test -C build
    makepkg -fi        # Arch and Manjaro: the stillo-monitor package

Needs GTK 3. `nvidia-utils` adds GPU load, video memory and temperatures.

Part of [Stillo](https://github.com/0xhashit/stillo-desktop). The sources sit at `src/monitor`, the same path as in the desktop tree.
