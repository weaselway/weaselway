# D3D12 device creation on the AMD test machine — what we learned

Notes from [PR #15](https://github.com/weaselway/weaselway/pull/15),
testing on one machine: AMD Ryzen 5 7430U with Radeon Graphics (Vega iGPU),
Windows driver 31.0.21925.1001, WSL 3.0.5.0, kernel 6.18.58.1-1,
WSLg 1.0.79, DXCore 10.0.26100.1.

## Short version

Our first guess was wrong. The Windows AMD driver does not refuse D3D12
device creation from WSL on this machine. D3D12 works here with stock
Ubuntu and with the Ubuntu weaselway install. What fails is D3D12
screen creation under the Fedora 45 weaselway Mesa build. Whether the
fault is upstream Mesa 26.2.8, the weaselway Mesa fork commits on top of
it (`mesa-26.2.8-wsl`, 152d007f) or the Fedora packaging is still open.

That is why install.py's probe tests an outcome, not a cause: it tries
`gbm_create_device` with `GALLIUM_DRIVER=d3d12` on the dxgdrm node and
only writes the llvmpipe fallback when that fails.

## Test matrix

All runs on the machine above. "GBM probe" is install.py's probe:
`gbm_create_device` on a render node with `GALLIUM_DRIVER` set.

- Plain WSLg, fresh Ubuntu 24.04.5, stock Mesa 25.2.8, no dxgdrm loaded:
  default `glxinfo -B` reports llvmpipe, but `GALLIUM_DRIVER=d3d12
  glxinfo -B` reports `D3D12 (AMD Radeon(TM) Graphics)`, accelerated,
  OpenGL 4.2. Surfaceless EGL with d3d12 works too. GBM probe with d3d12
  works on the vgem node, and on `/dev/dri/renderD129` (dxgdrm) when the
  module is loaded in the shared VM.
- Fedora 45, weaselway Mesa 26.2.8-1.fc45.weaselway1: GBM probe with
  d3d12 fails on both render nodes (vgem and dxgdrm), surfaceless EGL
  with d3d12 fails with "failed to create dri2 screen", llvmpipe works.
  `MESA_D3D12_DEFAULT_ADAPTER_NAME=AMD` or `Radeon` makes no difference.
- Ubuntu 26.04, weaselway install (Mesa 26.2.4+weaselway1 packages built
  by install.py): installer's probe passes, no fallback is written, and
  weaselwayd runs on `D3D12 (AMD Radeon(TM) Graphics)` with a GNOME
  session at 1920x1080.

## Learnings

- The dxgkrnl `Ioctl failed: -22` / `-2` lines for adapter-info queries
  appear in working runs too. They are noise here, not the cause.
- `amdxc64.so` links cleanly in Fedora (zlib, libstdc++, libgcc_s,
  glibc), so this is not the "missing library" failure seen with other
  vendor drivers. Check with `ldd /usr/lib/wsl/drivers/*/amdxc64.so`.
- Use one-variable-at-a-time tests. Same machine, same shared kernel:
  swapping only the distro's Mesa build flips the result. That clears
  the Windows driver, libdxcore/libd3d12core and dxgdrm first.
- Force the driver when testing. Stock Ubuntu's default `glxinfo -B`
  picks llvmpipe on this machine even when d3d12 is fine; only
  `GALLIUM_DRIVER=d3d12` shows the GPU path.
- `wsl --shutdown` between A/B runs. All distros share one kernel, so a
  dxgdrm module loaded by one distro is still there for the next test.
- A fallback probe should run where the failure happens (GBM on the
  dxgdrm node), as root, so node permissions do not decide it. And the
  fallback must stay removable: delete the lines from
  `/etc/environment.d/11-weaselway-distro.conf` or re-run the installer
  to re-probe after any Mesa or GPU driver update.

## Still open

- Split upstream Mesa 26.2.8 vs the Mesa fork commits vs Fedora
  packaging, e.g. with a stock Fedora 26.2.8 build or `strace` / Mesa
  debug output under the failing probe.
- The one-off first-boot render-node permissions problem (0660 instead
  of the udev rules) never reproduced again on Fedora. Needs
  `ls -l /dev/dri` and `id` from a failing boot if it ever returns.
