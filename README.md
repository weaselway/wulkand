# wulkan

wulkan runs Mesa's Venus (Vulkan over virtio-gpu) and Zink (OpenGL on Vulkan) in a WSL2 distro and renders with the Windows Vulkan driver. It needs no Hyper-V device and no admin rights on Windows. In the guest it needs root to load a kernel module.

## How it works

`host/` builds `wulkan-host.exe`, a normal Windows process that contains the Venus part of [virglrenderer](https://github.com/weaselway/virglrenderer) (upstream plus the Windows port). It connects to the VM over a Hyper-V socket (vsock on the Linux side) and executes the Vulkan commands.

`kmod/` is a DRM driver that offers the virtio_gpu user space interface under the driver name `virtio_gpu`, so an unpatched Mesa uses it. It forwards commands over the socket, and implements fences and dma-buf.

`guest/wulkand` creates "the pool", one file on WSLg's shared memory mount. Windows sees the same memory as a named section. All memory that the CPU can map comes from the pool, and the host imports it into Vulkan with `VK_EXT_external_memory_host`. The daemon then waits for the host and hands the connection and the pool to the kernel module. When the host goes away, it starts over.

Buffers are shared between processes in three ways:

- **Linear** buffers live in the pool. They can be mapped by the CPU.
- **Tiled** buffers stay in GPU memory. The host shares them between its Vulkan devices with an opaque Win32 handle. In the guest they have a private format modifier (`0x70...01`) that means "optimal tiling of exactly this driver". It contains a hash of the driver's UUID.
- **Scanout** buffers are Direct3D 12 textures with the name `Local\wulkan-<id>` on Windows and the modifier `0x70...02` in the guest. Any program in the same Windows session can open them.

The module also is a display, so a compositor finds a virtual screen on the same device. A program in the guest, the presenter, takes the frames over the interface in `proto/wulkan_display.h`. In weaselway that is weaselwayd, which sends the id of each frame's texture to the viewer on Windows. `test/present.c` is a minimal presenter and `test/scanout.cpp` opens the textures on Windows.

## Requirements

- x86-64 Windows with WSL2 and WSLg, whose shared memory mount holds the pool.
- A Windows Vulkan driver with `VK_KHR_external_memory_win32` and `VK_EXT_external_memory_host`. If one is missing, `wulkan-host.exe` says so in its log. Scanout buffers also need the import of Direct3D 12 resources.
- Mesa in the distro with the `virtio` Vulkan driver and Zink. It has to be Mesa 26.3 or newer; the host no longer supports the way 26.2 submits work.

## Build

`nix build` builds all parts, the module for each supported WSL kernel. [Weaselway](https://github.com/weaselway/weaselway) uses that package.

The [releases](https://github.com/weaselway/wulkand/releases) have the same parts for distros without Nix: one tarball with the module per WSL kernel, a statically linked `wulkand` and `wulkan-host.exe`.

Without Nix, build in the distro. The Windows part uses mingw-w64, Python with mako, and checkouts of virglrenderer and venus-protocol next to this one (`host/Makefile` has their paths). The module needs a built kernel tree that matches `uname -r` and the compiler that built it. WSL's kernels lack `drm_kms_helper`, and some all of DRM, so the tree has to build those as modules first; `flake.nix` shows how.

```sh
make -C host -j8 all                    # build/host/wulkan-host.exe
make -C kmod KDIR=<kernel tree> CC=gcc  # wulkan.ko
make -C guest                           # wulkand
```

## Run

1. In the distro, as root: `insmod kmod/wulkan.ko`, then `guest/wulkand 1024` (the pool size in MiB). Keep a WSL session open, because WSL stops an idle distro.
2. In the interactive Windows session: `wulkan-host.exe <vm id>`, with the id that `wslinfo --vm-id` prints in the distro. A service or an SSH session cannot see the shared memory.
3. Set the environment for the programs:

```sh
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json
export MESA_LOADER_DRIVER_OVERRIDE=zink   # Mesa's default for virtio_gpu is virgl
export ZINK_DEBUG=flushsync               # faster OpenGL
export venus_implicit_fencing=true        # much faster Wayland clients, see "Limits"
export MESA_EXTENSION_OVERRIDE=+GL_ARB_vertex_type_10f_11f_11f_rev   # only for Intel: OpenGL 4.6 instead of 4.3, see "Intel"
```

## Tests

- `make -C test` runs a two-process dma-buf test. One process draws, the other imports the buffer and a sync file and compares every byte. It covers four formats, tiled and linear.
- `test/compositor.sh <vulkan|gles2> <name> <client>` runs headless sway with a client and takes a screenshot.
- `test/kms.sh <vulkan|gles2> <name> <client>` runs sway on the virtual display, with `test/present.c` as the presenter, and reads the texture of the frame on Windows. Build its programs with `make -C test kms`.
- `make -C test submit` builds a program that measures the time from a small submit until the CPU knows that the GPU has finished it. `submit hang` waits forever: kill it to test that the host cleans up after a dead client.
- `make -C host test` builds two Windows programs: `pool_test.exe` tests the pool's allocator, and `d3d12_test.exe` removes the D3D12 device, as a GPU reset does, and checks that the host gets a new one.

## Benchmarks

Measured on 2026-12-26 at 800x600 with the default suites and the environment above except `MESA_EXTENSION_OVERRIDE`, both in headless sway with the gles2 renderer on the same Arc 140V. Weaselway is the NixOS distro on the same machine, with Mesa's D3D12 driver for OpenGL and Dozen for Vulkan. Its vkmark was rebuilt with `wayland-scanner`, because the nixpkgs package lacks the Wayland plugin.

| Benchmark | wulkan | Weaselway |
| --- | --- | --- |
| glmark2-wayland 2023.01 | 2928 | 3157 |
| vkmark 2025.01 | 9121 | 5219 |

Each is the average of two interleaved runs. Mesa (26.2.4 and 26.2.8) and sway (1.11 and 1.12) differ between the distros. Do not sample Windows performance counters during a run: that slowed Weaselway much more than wulkan.

## Limits

- Only an Intel Arc 140V with driver 32.0.101.8991 and kernel 6.18.64.2 is tested. The code has no other requirement than the extensions above, but no other GPU has run it yet.
- A viewer of the scanout buffers has to use the GPU that rendered them.
- On a GPU with its own memory, the guest cannot map that memory, even if the driver has resizable BAR. Mappable memory is always system memory.
- Clients do not survive a host restart. They abort, and new ones work.
- The host trusts the guest. Do not use it with a VM you do not trust.
- With `venus_implicit_fencing=true`, Mesa does not wait until the compositor has finished reading a buffer before the client draws into it again, so frames can tear. None of 480 captures did. Leave the variable out to be safe; vkmark is then several times slower.
- The host polls for up to 300 µs for commands and finished GPU work before it sleeps, because Windows wakes a thread 200 to 500 µs late. This uses CPU time while a client draws: about a fifth of a core for a full-screen window at 120 fps on a Core Ultra 7 268V.
- All WSL distros share `/dev`. A distro with systemd re-applies its udev rules when it boots and gives the device nodes its own group numbers, which locks users of other distros out of the GPU. Run `systemctl mask systemd-udev-trigger.service` in the wulkan distro.

### Intel

The host works around two bugs of Intel's Windows driver, and only there:

- The driver keeps a pointer to the binding flags of a push descriptor layout and reads it again in `vkCreatePipelineLayout`. The host has freed that memory by then, so the driver crashes at random. The host removes the flags.
- The driver ignores `vkCmdSetDepthClipNegativeOneToOneEXT`. The host hides that feature.

The driver also lacks the packed vertex format R11G11B10, which OpenGL 4.4 requires, so Zink reports OpenGL 4.3. With the `MESA_EXTENSION_OVERRIDE` setting above, Zink reports 4.6, but a program that uses this vertex format can draw wrong output or crash. OpenGL 4.4 to 4.6 is untested.

## Licence

MIT, see `LICENSE`. The kernel module in `kmod/` is GPL-2.0 (`kmod/LICENSE`). `wulkan-host.exe` contains virglrenderer, which is MIT with its own notice (`COPYING` there).
