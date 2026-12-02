# 0039. The viewer takes the compositor's GPU buffers over VAIL

Status: Accepted

## Context

Frames go through gfxredir's shared memory (0004). weaselwayd reads each
frame back from the GPU, with `glReadPixels` where the context has no
OpenGL ES 3.1, and the viewer copies the pixels onto the GPU again. At
2560x1440 on an Intel HD 630 the readback alone takes about 10 ms a frame.

dxgkrnl (the Windows GPU kernel driver behind WSL's `/dev/dxg`) can share a
guest's GPU object with the host. The guest calls `LX_DXSHAREOBJECTWITHHOST`,
and dxgkrnl puts an NT handle to the object into the VM's VAIL process.
A process becomes that process with `D3DKMTRegisterVailProcess()`. The call
checks the caller against the VM's VAIL object, which grants access only to
`NT VIRTUAL MACHINE\Virtual Machines`. Hyper-V widens that list for VMs that
use VAIL, such as Windows Sandbox; WSL never does. So a user process, even an
elevated one, gets `STATUS_ACCESS_DENIED`. A LocalSystem process can borrow
the token of the VM's worker process (`vmwp.exe`), which holds that SID, and
then the call succeeds.

## Decision

- A small Windows service, `weaselway-vail.exe` (service `WeaselwayVail`),
  runs as LocalSystem. It is built with the viewer, along with its
  installer `weaselway-vail.msi`, which `ww-install-vail` runs from the
  distro. The installer installs into `%ProgramFiles%\Weaselway`, or into
  the folder given as `INSTALLFOLDER`. Whoever can replace the exe runs
  code as LocalSystem, so before it copies the files, the installer runs
  `weaselway-vail.exe --secure-folder` as SYSTEM from a copy inside the
  MSI. That command refuses folders that users other than administrators
  can change, directly or through a folder above them, and lets only
  SYSTEM and Administrators change the folder. A newer MSI replaces an
  installed one. The service finds the WSL VM through HCS (the Host
  Compute Service API), impersonates `vmwp.exe` only for the registration
  call, and registers again when the VM has restarted.
- The viewer stays an unprivileged process. It claims each handle from the
  service over the pipe `\\.\pipe\weaselway-vail`, which moves the handle
  into the viewer with `DuplicateHandle`. The service hands out only
  dxgkrnl shared objects, and closes unclaimed ones when no viewer is
  connected.
- The `wwdisplay` channel (0029) gets four PDUs: `VAIL_CAPS` from the
  viewer, `VAIL_BUFFER` and `VAIL_PRESENT` from weaselwayd, and `VAIL_ACK`
  from the viewer. weaselwayd shares each scanout buffer once per
  connection and sends its handle; per frame it sends only the buffer id
  and the changed rectangle.
- The viewer's Direct3D 11 presenter opens each buffer with
  `ID3D12Device::OpenSharedHandle` and copies the changed rectangle into
  its own texture on the GPU, as it does with gfxredir buffers. It acks a
  present once that copy has finished, and weaselwayd paces the compositor
  on those acks as it does on gfxredir's.
- The compositor can render on another GPU than the one that drives the
  display, for example a laptop's NVIDIA GPU with
  `weaselway.adapter = "nvidia"`. Its buffers do not open on the
  presenter's device (`E_INVALIDARG`). The presenter then tries a Direct3D
  12 device on each other adapter. On the adapter that opens the buffer, a
  copy queue copies the changed rectangle into a buffer in a heap shared
  across adapters (it lives in system memory). The presenter's queue waits
  on a fence shared across adapters and copies from there into its texture.
- There is no fence between the guest and the viewer. dxgdrm waits for the compositor's render fences
  before it reports a commit, so a buffer is complete when weaselwayd
  shares and presents it. The readback path relies on the same order.
- gfxredir stays the default and the fallback. The viewer announces VAIL
  only when the service answers and is registered, and `-sdl-vail` turns it
  off. Dumb buffers, the placeholder screens (0026) and every failure (a
  claim or an open that fails) go through gfxredir; after a failure,
  weaselwayd uses gfxredir for the rest of the connection.

## Consequences

- With the service installed, weaselwayd reads no frames back. At
  2560x1440 fullscreen with `tests/egl-load` on the HD 630, weaselwayd
  spent 0 ms per frame on the readback instead of 10 ms, and the
  viewer's frame latency went from 4.9 ms to 3.7 ms on average. Both paths
  ran at 56-58 fps in the viewer.
- With the compositor on the same laptop's GeForce 940MX, the frames take
  the copy across adapters. weaselwayd spent 0 ms per frame on the readback
  instead of 6.6 ms. The viewer ran at 58 fps both ways, with an average
  latency of 4.0 ms against 3.7 ms with gfxredir, and `egl-load` ran at
  58 fps instead of 60.
- The service depends on undocumented Windows internals: the VAIL
  registration, the HCS listing and the impersonation of `vmwp.exe`. A
  Windows update can break any of them; the viewer then falls back to
  gfxredir.
- The service registers with the first running VM that HCS lists with the
  owner `WSL`. Every interactive user of the machine can claim the handles
  it holds. This assumes one person uses the machine.
- About every second `OpenSharedHandle` fails with `E_NOINTERFACE` on the
  HD 630 and the next one succeeds; the presenter retries up to 16 times.
- Installing the service is a manual, elevated step. The installer and the
  image do not do it.
- Tested with GNOME on one Intel HD 630 laptop. KWin and Hyprland are
  untested.
