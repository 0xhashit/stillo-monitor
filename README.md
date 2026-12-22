<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo System Monitor

Processes with search and End Task, and live graphs of the processor, memory, graphics card (NVIDIA through NVML), disks and network. It opens from the Resource Monitor in Stillo's top bar and also runs on its own.

![System Monitor](docs/readme/st-monitor.webp)

![Processor graphs](docs/readme/monitor-cpu.webp)

## Install

Add Stillo's signed package repository once ([steps on stillo.org](https://stillo.org/packages.html)), then install the package. On Arch Linux or Manjaro:

    sudo pacman -S stillo-monitor

On Ubuntu 24.04, Ubuntu 26.04 or Debian 13 (64-bit PCs):

    sudo apt install stillo-monitor

[Stillo Linux](https://github.com/0xhashit/stillo-linux) comes with it.

## Build from source

    meson setup build && meson compile -C build && meson test -C build
    makepkg -fi

Needs GTK 3. `nvidia-utils` adds GPU load, video memory and temperatures.

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE).

Part of [Stillo](https://github.com/0xhashit/stillo-desktop). The sources sit at `src/monitor`, the same path as in the full Stillo tree, so `stillo-linux/tools/assemble-tree` can lay every repository back into one tree.
