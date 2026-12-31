# CCTV Lite (Blood Native)

Native multi-camera RTSP NVR viewer written in **Blood** (`blood 0.0.28`) with a Wayland/Vulkan GPU UI (`pkg/ui`) and hardware-accelerated GStreamer VA-API decoding (`c/gst_shim.c`).

## Features

- **Full-Viewport Multi-Camera Grid**: Edge-to-edge 4×4 (or custom `cols×rows`) grid with staggered RTSP connection startup, GPU tile scaling (`vapostproc`), and silent-freeze auto-reconnect watchdog.
- **H.264 & H.265 VA-API Decode**: Hardware decoding (`vah264dec` / `vah265dec` + automatic CPU fallback) with SIMD-friendly 32-bit BGRA→RGBA conversion and non-blocking teardown threads.
- **Detail View**: Click any camera for full-resolution main stream (`Esc` returns to grid, `←`/`→` step cameras) with live FPS/resolution overlay, **1-click PNG Snapshot** (`~/Pictures/CCTV-Lite/`), **lossless zero-transcode MP4 Recording** (`~/Videos/CCTV-Lite/`), optional **Live Audio**, and **100%–400% Digital Zoom & Pan**.
- **6-Tab Settings UI**: Connection (RTSP, ISAPI HTTP, Auto-VPN), Stream (latency, stagger, protocol, HW decode), Interface, Cameras (reorder ↑/↓, Sort 1–16 / A–Z, rename, enable/disable), **Custom Layouts Editor**, and Actions (ISAPI NVR name sync).
- **Omarchy Bar Plugin Compatible**: `cctv-lite --status` (~4 ms, zero secrets in output) and `cctv-lite --test-stream`.

## Requirements

- [Blood](https://blood-lang.org) `0.0.28`, `clang`, `lld`
- `wgpu-native` v29 in `/usr/local/include/webgpu/` and `/usr/local/lib/libwgpu_native.so`
- `gstreamer`, `gst-plugins-base`, `gst-plugins-good`, `gst-plugins-bad`, `gst-libav`, `gst-plugin-va`, `libpng`

## Build & Install

```bash
./install-local.sh
```

Or check/test/build manually:

```bash
blood check && blood lint && blood test
blood build cctv_lite.main --opt 1 -o ~/.local/share/blood-apps/bin/cctv-lite-blood
```
