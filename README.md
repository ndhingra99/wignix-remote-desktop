# wignix-remote-desktop

`wrd-view`, the viewer of the WigNix remote desktop. It shows a desktop that
`wrd-server` (repository `wignix-remote-desktop-server`) serves over the LAN,
and sends the keyboard and mouse back. The same viewer, with the same
settings, runs on every WigNix machine: branch `i586` for the ThinkPad 770,
branch `sandy` for the sandy and tiger machines.

```
wrd-view HOST [WIDTHxHEIGHT]
```

- Video: MPEG-1 from HOST port 5600. The decoder writes straight into shared
  memory Xv images as YV12 (no copy, no colour conversion) and the overlay
  scales them to the window. Only the newest frame is shown.
- Input: text lines to HOST port 5601. WIDTHxHEIGHT is the remote screen,
  1022x750 by default, for mouse coordinates.
- `WRD_DEBUG=1` prints every input line sent.

The display needs an Xv adaptor that takes YV12.

On the ThinkPad 770 (Pentium MMX, 233 MHz) the server's default stream
(512x376, 15 fps) takes about a third of the CPU in the viewer.

Build: `make`, needs libavcodec, libavutil, libX11, libXext and libXv.
