# Bloodfin

Lightweight native **Jellyfin** client for **Movies & TV**, written in [Blood](https://blood-lang.org) (`blood-lang`) with Blood's native GPU UI (`pkg/ui` over Vulkan/Wayland) and embedded `libmpv` playback.

Designed for **Steam Frame** (Linux `aarch64`, Snapdragon 8 Gen 3 / Turnip Adreno 750 Vulkan, SteamOS) and Linux Wayland desktops to drastically cut memory usage compared to Electron/CEF web wrappers.

![Bloodfin Home](screenshots/bloodfin-home.png)

## Highlights

- **Low memory footprint:** ~141 MB total RSS (~75 MB private heap) vs ~810 MB for CEF-based Jellyfin clients, with a bounded 48-slot GPU poster LRU cache (~9.3 MB ceiling) and on-disk poster caching.
- **Native Blood UI (`blood-lang.org` aesthetic):** Ink-black ground (`#0a0a0a`), stepped charcoal surfaces, hairline borders, crimson `#dc1f3a` accents & ink stamps, and tabular monospace metadata rendered directly on Vulkan via `wgpu-native`.
- **Single-window in-app video playback:** Embedded `libmpv` (`vo=libmpv`, SW render API into an in-place Vulkan external texture) with Qualcomm `v4l2m2m-copy` hardware decoding (`/dev/video22`), PipeWire audio, and `libass` subtitles — never touches `/dev/dri/card0` or KMS modesetting (safe alongside SteamVR/`vrcompositor`).
- **Movies & TV features:**
  - HTTPS authentication (username/password + **Quick Connect** auto-polling) via a 4-thread `libcurl` worker pool (system OpenSSL TLS 1.2/1.3).
  - **Home:** Continue Watching (with progress bars), Next Up, Recently Added Movies & TV Shows.
  - **Movies & TV Shows libraries:** Sorting (`Recent`, `A–Z`, `Year`, `Rating`), filtering (`All`, `Unwatched`, `Favorites`), pagination, and live **Search**.
  - **Detail & Playback:** Movie details, TV series Season tabs & Episode list, Audio & Subtitle track selection, DirectPlay-first negotiation with transcoding fallback, **Intro Skipper** (`MediaSegments`), and live Jellyfin playback progress/watched sync.

## Architecture

```text
bloodfin/
├── app/              # Blood native GPU UI (theme, bounded poster cache, views, event loop)
├── pkg/jellyfin/     # Jellyfin REST API models (std.json.Cursor), URL builders, async libcurl FFI
├── pkg/player/       # In-app libmpv render engine (vo=libmpv, v4l2m2m-copy, PipeWire, libass)
└── vendor/ui*        # Blood v0.0.26 pkg/ui + Linux external Vulkan texture upload fast path
```

## Prerequisites (Linux ARM64 / x86_64)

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

## Keyboard Shortcuts (In-App Player)

| Key | Action |
|---|---|
| `Space` / Click video | Play / Pause |
| `Left` / `Right` | Seek `-10s` / `+10s` |
| `Esc` | Return to library (keeps mini-player bar) |

## License

MIT — see [LICENSE](LICENSE).
