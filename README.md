# unity-openxr-linux

> **Credits:** This tool was designed and written by **Claude** (Anthropic's AI model) using [Claude Code](https://claude.com/claude-code). [@kade276333](https://github.com/kade276333) requested it, tested it on their own setup, and published it here.

Makes **OpenXR Play mode work in the Linux Unity Editor** (SteamVR, Monado, WiVRn, ALVR…).

Unity's `com.unity.xr.openxr` package ships no Linux editor plugin. It does ship an Android x86_64 build
of `libUnityOpenXR.so`, and this tool turns that into something the Linux editor can load:

- **Plugin patch + bionic→glibc shim**: rewrites the Android plugin's dependencies and builds a small shim
  (`src/bionic_shim.c`) for the project's exact OpenXR package version, on first launch.
- **Editor wrapper**: wraps every editor in Unity Hub so OpenXR projects start on Vulkan with the plugin
  on `LD_LIBRARY_PATH`. Other projects are passed straight through.
- **Vulkan layer** (`src/vk_layer.c`): turns on the timeline semaphores SteamVR needs, only for wrapped editors.
- **XR settings fixes**: patches the project's *cached* XR Management / OpenXR packages (in `Library/`, never
  your `Assets/` or manifest) so they stop creating `XR/Settings 2` duplicates or overwriting settings.
- **Working-directory guard** (`src/cwdtrace.c`): stops the editor's cwd being moved away from the project,
  which corrupts the asset database (logged to `cwd.log`).

## Install

```bash
git clone https://github.com/kade276333/unity-openxr-linux
cd unity-openxr-linux
./install.sh
```

It installs `python3`, `gcc`, `binutils` and the OpenXR loader with your package manager (apt, dnf, yum,
pacman, zypper, xbps, apk), builds the helpers, installs into `~/.local/share/unity-openxr-linux`, wraps
your Unity Hub editors, picks SteamVR as the OpenXR runtime if none is set, and adds a systemd user
watcher so editors you install later get wrapped too. Only the package install uses sudo.

Then open an OpenXR project from Unity Hub, start your runtime, and press Play.

## Options

| Env var | Effect |
|---|---|
| `UOX_DISABLE=1` | bypass the wrapper for this launch |
| `UOX_NO_FORCE_VULKAN=1` | keep the project's graphics API |
| `UOX_NO_CWD_TRACE=1` / `UOX_CWD_GUARD=0` | turn off / log-only the cwd guard |
| `UOX_VK_TIMELINE_DISABLE=1` | turn off the Vulkan layer |

`./install.sh --no-deps` skips package installs. `./install.sh --uninstall` restores the editors and removes everything.

**Notes:** x86_64 only (like the Unity Editor). If you use Unity Version Control in the editor and see the
asset database break, the `com.unity.collab-proxy` package walks folders with `fts` and moves the whole
editor's working directory; remove it from the project and use the standalone Version Control app instead.

## Credits

Written by Claude (Anthropic) with Claude Code, at the request of kade276333, who tested and published it. Not affiliated with or endorsed by Meta, Unity, or Valve.
