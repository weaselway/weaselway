# Viewer options and hotkeys

This page lists the options of the Weaselway viewer that are useful in daily
use, and its hotkeys. The viewer is a Windows build of FreeRDP with changes
for Weaselway. Most options below exist only in this build.

`ww-start-viewer` adds your options to the end of the viewer's command line,
so they apply to one run and override the defaults:

```sh
ww-start-viewer /f /mouse:relative
```

An option that starts with `/` turns something on. The same name with `-`
turns it off, for example `-sdl-vail`.

## Window size and fullscreen

`/f` starts the viewer in fullscreen. Right Shift+Right Ctrl+Enter switches
between fullscreen and a window at any time.

`/w:<width>` and `/h:<height>` set the window size at start, for example
`/w:1920 /h:1080`. Without them the window is 1280x768. The desktop always
takes the size of the window, also when you resize it later, so these only
choose where you start.

## Mouse

`/mouse:relative` is for games and 3D programs that turn the camera with the
mouse. It also lets you use the pointer acceleration of your desktop, for
example GNOME's, instead of Windows'. While the viewer window has the focus,
it captures the mouse and the keyboard and sends the mouse's motion as it is.
The mouse never stops at the edge of the screen. The cursor stays visible
where the desktop puts its pointer.

Right Shift+Right Ctrl+G releases the mouse and captures it again. Switching
to another window releases it too. While the mouse is released, a note at
the bottom of the window says so.

Windows applies no pointer speed or acceleration to the captured mouse. The
desktop applies its own, so set both in the desktop's mouse settings, for
example Settings → Mouse & Touchpad in GNOME.

## Several monitors

`/sdl-windows:<count>` shows the desktop as up to four monitors, each in a
window of its own. You can resize each window and move it to a different
Windows monitor, and the desktop treats each one as a monitor with its own
size. Use this to spread the Linux desktop over several screens without
fullscreen.

Right Shift+Right Ctrl+N adds a monitor window while the viewer runs, and
Right Shift+Right Ctrl+X closes the focused one, but never the last. Both
work without `/sdl-windows` too, but not in fullscreen.

## Touchpad

The viewer sends touchpad gestures with three or more fingers to the
desktop, so its swipe gestures work, such as the GNOME overview.
`ww-start-viewer` turns this on; `-sdl-touchpad-gestures` turns it off. If
Windows' own three- and four-finger gestures get in the way, run
`ww-disable-touchpad-gestures`.

`/sdl-touchpad-raw` (experimental) sends every finger on the touchpad to the
desktop, also one and two fingers. Pointer motion, taps and scrolling then
follow the desktop's touchpad settings instead of Windows' ones. Use it if
you prefer how Linux handles the touchpad, for example its acceleration or
scrolling speed. Right Shift+Right Ctrl+T switches between this and Windows
handling one and two fingers.

## Cursor

`/sdl-draw-cursor` (experimental) makes the viewer draw the desktop's cursor
itself, instead of handing the image to Windows. The cursor then shows
exactly where the compositor placed it. niri needs this: without it, the
cursor appears offset from where you click. The cost is a little latency,
because the cursor moves only after the desktop has moved it.

## HDR

`/hdr:<mode>` sets when the viewer offers HDR (high dynamic range) to the
desktop, and what it does with HDR frames:

| Mode | HDR offered | HDR frames |
|---|---|---|
| `auto` (default) | While Windows has HDR on | Shown as they are |
| `always` | Always | Tone mapped while Windows has HDR off |
| `tonemap` | Always | Always tone mapped |
| `off` | Never | None |

"Windows has HDR on" is about the monitor the viewer's window is on. The
viewer follows when you turn HDR on or off, or move the window to another
monitor. In each mode, HDR also needs to be turned on in the desktop's display
settings.

Tone mapping compresses the brightness range so that it fits into SDR. The
viewer uses the AgX curve, which Blender and three.js also offer. Bright areas
in HDR videos and games keep their detail instead of turning into plain white.

The rest of the desktop looks different too while its frames are tone mapped.
AgX leaves room for highlights, so white windows become light grey (202 of 255
with the desktop's SDR brightness at 203 nits, which is 100% on GNOME's
slider), and strong colours become paler. A higher SDR brightness in the
desktop makes them brighter. Tone mapping is therefore meant for watching or
playing something in HDR, not for everyday work.

All modes but `off` need the viewer's Direct3D 11 presenter, which is on by
default.

## Screen saver

`ww-start-viewer` lets Windows turn the monitor off and start the screen
saver as usual. `/sdl-allow-screensaver:off` keeps the monitor on while the
viewer runs, even when Windows is locked.

The desktop's own requests still apply: while a video player in the desktop
asks the system not to sleep, Windows does not sleep either.

## Hotkeys

`/hotkey-mod:<keys>` chooses the keys you hold for the hotkeys, instead of
Right Shift+Right Ctrl. Join the key names with `+`, for example
`/hotkey-mod:lctrl+lalt`. The names are `lctrl`, `rctrl`, `lshift`,
`rshift`, `lalt`, `ralt`, `lwin` and `rwin`. Each names only the left or the
right key, because the viewer waits for every listed key. Change them if
your keyboard has no right-hand keys, or if a program in the desktop needs
Right Shift+Right Ctrl.

While the viewer has the focus, hold the hotkey keys and press:

| Key | Action |
|---|---|
| Enter | Fullscreen on or off |
| G | Capture or release the keyboard, and the mouse with `/mouse:relative` |
| N | Add a monitor window |
| X | Close the focused monitor window |
| T | Switch the touchpad mode (`/sdl-touchpad-raw` only) |
| A | Stats overlay on or off |
| P | Outlines of changed regions on or off |
| M | Minimize the viewer |
| D | Disconnect and close the viewer |
| H | Show these keys in the window |

## Performance and troubleshooting

`/sdl-show-stats` shows an overlay with the way the frames take to the
screen, the frame rate, frame times, latency and late or dropped frames.
`/sdl-show-stats:<scale>` sets the text size: the default is 2, `:3` is
larger. Use it to check whether the desktop runs smoothly, or to compare
settings. Right Shift+Right Ctrl+A turns it on and off.

The upper graph shows when each frame was ready to be drawn. It has one
column per refresh of the monitor, the newest on the right. A point further
up was ready earlier. The dotted line is the refresh, and the dashed line is
the target 3 ms before it, which weaselway aims for.

- White: ready in time.
- Purple: ready in time, but the frame before was still waiting to be shown,
  so this one had to wait for the refresh and shows one refresh later.
- Red: ready after its refresh. A red column is a refresh without a frame,
  after refreshes that all had one.
- Cyan ring: never shown, because a newer frame replaced it.

An app that draws fewer frames than the monitor refreshes leaves empty
columns, which are not marked. Its points can lie anywhere, also below the
refresh line, if its frame rate does not divide the monitor's. The graph
stays empty with `/sdl-no-vsync`, because frames then do not wait for a refresh.

The lower graph has the same columns and shows how long the steps of each
frame took, in the colours of the table next to it. `refresh wait` is the
time a finished frame waited for the one before it.

`/sdl-show-damage` outlines the regions that change in each frame. It shows
how much of the screen each update redraws. Right Shift+Right Ctrl+P turns
it on and off.

`-sdl-vail` stops the viewer from sharing GPU textures with the WSL VM.
Frames then go through shared memory: each one is copied from the GPU to
memory and back, which costs more time per frame. Try it if the picture
stays black, flickers or shows stale areas. See
[How the frames reach the viewer](../README.md#how-the-frames-reach-the-viewer).
