# Bloodfin

Lightweight native **Jellyfin** client for **Movies & TV**, written in [Blood](https://blood-lang.org) (`blood-lang`) with Blood's native GPU UI (`pkg/ui` over Vulkan/Wayland) and embedded `libmpv` playback.

Designed for **Steam Frame** (Linux `aarch64`, Snapdragon 8 Gen 3 / Turnip Adreno 750 Vulkan, SteamOS) and Linux Wayland desktops to drastically cut memory usage compared to Electron/CEF web wrappers.

![Bloodfin Home](screenshots/bloodfin-home.png)

![Bloodfin In-App Player](screenshots/bloodfin-player.png)

## Highlights

- **Low memory footprint:** ~69 MB PSS (~55 MB private heap) vs ~810 MB for CEF-based Jellyfin clients, with a bounded 56-slot GPU artwork LRU cache, lazy video buffer allocation, and on-disk artwork caching.
- **Native Blood UI (`blood-lang.org` aesthetic):** Ink-black ground (`#0a0a0a`), stepped charcoal surfaces, hairline borders, crimson `#dc1f3a` accents & ink stamps, responsive grids, and tabular monospace metadata rendered directly on Vulkan via `wgpu-native`.
- **Single-window in-app video playback:** Embedded `libmpv` (`vo=libmpv`, SW render API into an in-place Vulkan external texture) with Qualcomm `v4l2m2m-copy` hardware decoding (`/dev/video22`), live **720P / 1080P sharpness toggle**, PipeWire audio, and `libass` subtitles — never touches `/dev/dri/card0` or KMS modesetting (safe alongside SteamVR/`vrcompositor`).
- **Movies & TV features:**
  - HTTPS authentication (username/password + **Quick Connect** auto-polling) via a 4-thread `libcurl` worker pool (system OpenSSL TLS 1.2/1.3).
  - **Home:** 16:9 landscape cards for **Continue Watching** (with progress bars) and **Next Up** (episode stills, thumbs, and backdrops) alongside 2:3 portrait shelves for **Recently Added** Movies & TV Shows.
  - **Movies & TV Shows libraries:** Responsive multi-column grids, sorting (`Recent`, `A–Z`, `Year`, `Rating`), filtering (`All`, `Unwatched`, `Favorites`), pagination, and 300ms debounced live **Search**.
  - **Cinema Player & QoL:** Auto-hiding translucent HUD, drag-to-scrub timeline with hover timecode preview, scrollable Audio & Subtitle **Track Picker** with persisted language preferences and subtitle sync (`±0.25s`), **Auto-Play Next Episode** with **Up-Next** countdown overlay, **Intro Skipper** (`MediaSegments`), playback speed (`1.0x`–`2.0x`), double-click fullscreen, scroll-wheel volume, and OSD toasts.

## Architecture

```text
bloodfin/
├── app/              # Blood native GPU UI (theme, bounded poster cache, views, event loop)
├── pkg/jellyfin/     # Jellyfin REST API models (std.json.Cursor), URL builders, async libcurl FFI
├── pkg/player/       # In-app libmpv render engine (vo=libmpv, v4l2m2m-copy, PipeWire, libass)
└── vendor/ui*        # Blood v0.0.26 pkg/ui + Linux external Vulkan texture upload fast path
```

## Install (Flatpak)

Install Bloodfin directly from the signed Bloodfin Flatpak repository (works on both **Steam Frame / ARM64** and **Linux x86_64**, with automatic updates via `flatpak update`):

```sh
flatpak install --user https://raw.githubusercontent.com/SeanKuipers/bloodfin/gh-pages/bloodfin.flatpakref
flatpak run io.github.seankuipers.Bloodfin
```

Or add the repository explicitly:

```sh
flatpak remote-add --user --if-not-exists bloodfin https://raw.githubusercontent.com/SeanKuipers/bloodfin/gh-pages/bloodfin.flatpakrepo
flatpak install --user bloodfin io.github.seankuipers.Bloodfin
```

Single-file `.flatpak` bundles (`aarch64` for Steam Frame and `x86_64` for Linux desktops) are also attached to each [GitHub Release](https://github.com/SeanKuipers/bloodfin/releases):

```sh
# Steam Frame / Linux ARM64 (aarch64)
flatpak install --user bloodfin-v0.1.0-aarch64.flatpak

# Linux Desktop (x86_64)
flatpak install --user bloodfin-v0.1.0-x86_64.flatpak
```

To build the Flatpak bundle locally from source:

```sh
flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.freedesktop.Platform//25.08 org.freedesktop.Sdk//25.08 org.freedesktop.Sdk.Extension.llvm21//25.08
flatpak-builder --user --force-clean --default-branch=stable --repo=repo build-dir flatpak/io.github.seankuipers.Bloodfin.yml
flatpak build-bundle repo bloodfin-$(uname -m).flatpak io.github.seankuipers.Bloodfin stable \
  --runtime-repo=https://dl.flathub.org/repo/flathub.flatpakrepo
```

## Prerequisites (Building from Source)

- [Blood](https://blood-lang.org) `0.0.26` and Clang 19+ (`lld`)
- `wgpu-native` v29 unpacked to `~/.local/wgpu-native`
- `libmpv` built with `vo=libmpv` (`-Dlibmpv=true -Ddrm=disabled`) installed to `~/.local/mpv`
- System dev packages: `wayland-client`, `xkbcommon`, `xcb`, `freetype2`, `harfbuzz`, `fontconfig`, `libcurl`, `openssl`, `vulkan`

Create a Clang wrapper at `~/.local/bin/wgpu-clang`:

```sh
#!/bin/sh
wgpu="$HOME/.local/wgpu-native"
mpv="$HOME/.local/mpv"
is_probe=0
has_input=0
for arg in "$@"; do
  case "$arg" in
    -v|--version) is_probe=1 ;;
    -c|-E|-S|-fsyntax-only|-###|*.c|*.o|*.ll|*.bc|*.s|*.a) has_input=1 ;;
  esac
done
if [ "$is_probe" = 1 ] && [ "$has_input" = 0 ]; then
  exec clang "$@"
fi
exec clang -DUI_LINUX_HAS_WGPU=1 \
  -I"$wgpu/include" -L"$wgpu/lib" -Wl,-rpath,"$wgpu/lib" \
  -I"$mpv/include" -L"$mpv/lib" -Wl,-rpath,"$mpv/lib" "$@"
```

## Build & Run

```sh
BLOOD_CC="$HOME/.local/bin/wgpu-clang" blood check app pkg/jellyfin pkg/player
BLOOD_CC="$HOME/.local/bin/wgpu-clang" blood lint app pkg/jellyfin pkg/player
BLOOD_CC="$HOME/.local/bin/wgpu-clang" blood test pkg/jellyfin pkg/player
BLOOD_CC="$HOME/.local/bin/wgpu-clang" blood build bloodfin.main -o ./bloodfin

./bloodfin          # Connect to your HTTPS Jellyfin server
./bloodfin --demo   # Offline UI preview
```

## Keyboard & Mouse Shortcuts (In-App Player)

| Input | Action |
|---|---|
| `Space` / Click video | Play / Pause |
| `F` / Double-click video | Toggle Fullscreen |
| `Left` / `Right` | Seek `-10s` / `+10s` |
| `Up` / `Down` / Scroll wheel | Volume `±5%` |
| `M` | Toggle Mute |
| `Esc` | Close track picker or return to library (keeps mini-player bar) |

## License

MIT — see [LICENSE](LICENSE).
