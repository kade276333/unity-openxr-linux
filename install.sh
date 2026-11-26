#!/usr/bin/env bash
# unity-openxr-linux installer: OpenXR Play mode in the Linux Unity Editor (SteamVR, Monado, WiVRn...).
#
# Works on Debian/Ubuntu/Mint/Pop, Fedora/RHEL, Arch/Manjaro/SteamOS, openSUSE, Void, Alpine (x86_64).
# Everything goes in your home folder; no sudo except for installing packages.
#
# Usage:  ./install.sh             install / update
#         ./install.sh --no-deps   don't try to install packages
#         ./install.sh --uninstall
set -uo pipefail
cd "$(dirname "$(readlink -f "$0")")"
STORE="$HOME/.local/share/unity-openxr-linux"
UNITS="$HOME/.config/systemd/user"
NODEPS=0

say()  { printf '\033[1;36m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m!!\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31mxx\033[0m %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }
SUDO=""; [ "$(id -u)" -ne 0 ] && SUDO="sudo"

for a in "$@"; do case "$a" in
  --no-deps) NODEPS=1 ;;
  --uninstall)
    if [ -x "$STORE/uninstall.sh" ]; then exec "$STORE/uninstall.sh"; else exec ./uninstall.sh; fi ;;
  -h|--help) sed -n '2,10p' "$0"; exit 0 ;;
  *) die "unknown option $a" ;;
esac; done

[ "$(uname -m)" = "x86_64" ] || die "The Unity Editor on Linux is x86_64 only (this is $(uname -m))."
[ "$(id -u)" -eq 0 ] && die "Run this as your normal user, not root (it installs into your home folder)."

# ---------- 1. dependencies: python3, gcc, binutils (nm), OpenXR loader ----------
loader_present() { ldconfig -p 2>/dev/null | grep -q 'libopenxr_loader\.so\.1'; }
if [ $NODEPS -eq 0 ] && { ! have python3 || ! have gcc || ! have nm || ! loader_present; }; then
  say "Installing dependencies (python3, gcc, binutils, OpenXR loader)..."
  if   have apt-get; then $SUDO apt-get update -qq; $SUDO apt-get install -y python3 gcc binutils libc6-dev; $SUDO apt-get install -y libopenxr-loader1 || true
  elif have dnf;     then $SUDO dnf install -y python3 gcc binutils glibc-devel; $SUDO dnf install -y openxr-libs || true
  elif have yum;     then $SUDO yum install -y python3 gcc binutils glibc-devel; $SUDO yum install -y openxr-libs || true
  elif have pacman;  then $SUDO pacman -S --needed --noconfirm python gcc binutils; $SUDO pacman -S --needed --noconfirm openxr || true
  elif have zypper;  then $SUDO zypper -n install python3 gcc binutils glibc-devel; $SUDO zypper -n install libopenxr_loader1 || true
  elif have xbps-install; then $SUDO xbps-install -Sy python3 gcc binutils; $SUDO xbps-install -y OpenXR || true
  elif have apk;     then $SUDO apk add python3 gcc binutils musl-dev; $SUDO apk add openxr || true
  else warn "Unknown package manager: install python3, gcc and binutils yourself."
  fi
fi
for t in python3 gcc nm; do have $t || die "$t is required."; done

# ---------- 2. copy the tool into the store ----------
say "Installing to $STORE"
mkdir -p "$STORE/src" "$STORE/lib" "$STORE/v"
cp uox.py unity-wrapper.sh uninstall.sh "$STORE/"
chmod 755 "$STORE/uox.py" "$STORE/unity-wrapper.sh" "$STORE/uninstall.sh"
cp src/* "$STORE/src/"

# ---------- 3. build the native helpers ----------
say "Building native helpers..."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
echo 'void uox_link_placeholder(void){}' > "$T/d.c"
gcc -shared -fPIC -o "$T/libUnityOpenXR-real.so" -Wl,-soname,libUnityOpenXR-real.so "$T/d.c" || die "gcc failed"
build() { local out=$1; shift; gcc -shared -fPIC -O2 -w -o "$T/$out" "$@" && mv -f "$T/$out" "$STORE/lib/$out"; }  # mv: safe while a running editor maps the old one
build libUnityOpenXR.so   src/stub.c -L"$T" -Wl,--no-as-needed -lUnityOpenXR-real -ldl || die "building the plugin stub failed"
build libuox_vklayer.so   src/vk_layer.c                                                || die "building the Vulkan layer failed"
build libuox_cwdtrace.so  src/cwdtrace.c -ldl -lpthread                                 || die "building the cwd guard failed"

# OpenXR loader: the system one if installed, else the bundled copy (Ubuntu build + its jsoncpp)
if loader_present; then
  say "Using the system OpenXR loader."
  rm -f "$STORE/lib/libopenxr_loader.so.1" "$STORE/lib/libjsoncpp.so.25"
else
  warn "No system OpenXR loader found; using the bundled one."
  cp prebuilt/libopenxr_loader.so.1 "$STORE/lib/"
  ldconfig -p 2>/dev/null | grep -q 'libjsoncpp\.so\.25' || cp prebuilt/libjsoncpp.so.25 "$STORE/lib/"
fi
# Plugins built by an older install may carry a stale loader copy; they rebuild on next launch.
rm -rf "$STORE/v/"*/ 2>/dev/null || true

# ---------- 4. Vulkan layer manifest (timeline semaphores for SteamVR) ----------
LAYERDIR="${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d"
mkdir -p "$LAYERDIR"
cat > "$LAYERDIR/unity_openxr_linux.json" <<EOF
{
    "file_format_version": "1.1.2",
    "layer": {
        "name": "VK_LAYER_UOX_timeline_semaphore",
        "type": "GLOBAL",
        "library_path": "$STORE/lib/libuox_vklayer.so",
        "api_version": "1.3.0",
        "implementation_version": "1",
        "description": "unity-openxr-linux: enables timeline semaphores for SteamVR in the Unity editor",
        "functions": { "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion" },
        "enable_environment": { "UOX_VK_TIMELINE": "1" },
        "disable_environment": { "UOX_VK_TIMELINE_DISABLE": "1" }
    }
}
EOF

# ---------- 5. OpenXR runtime (only if none is set) ----------
XRCFG="${XDG_CONFIG_HOME:-$HOME/.config}/openxr/1"
if [ -e "$XRCFG/active_runtime.json" ] || [ -e /etc/xdg/openxr/1/active_runtime.json ]; then
  say "OpenXR runtime already set: $(readlink -f "$XRCFG/active_runtime.json" 2>/dev/null || echo /etc/xdg/openxr/1/active_runtime.json)"
else
  found=""
  for s in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root" \
           "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"; do
    [ -f "$s/steamapps/common/SteamVR/steamxr_linux64.json" ] && { found="$s/steamapps/common/SteamVR/steamxr_linux64.json"; break; }
  done
  if [ -n "$found" ]; then
    mkdir -p "$XRCFG"; ln -sf "$found" "$XRCFG/active_runtime.json"; touch "$STORE/.set-active-runtime"
    say "Set SteamVR as the OpenXR runtime."
  else
    warn "No OpenXR runtime set and SteamVR not found. Install SteamVR (or Monado/WiVRn/ALVR) and set it as the OpenXR runtime."
  fi
fi

# ---------- 6. wrap installed editors + watch for new ones ----------
say "Applying to installed Unity editors..."
python3 -I "$STORE/uox.py" install-editors || warn "install-editors reported an error."
if have systemctl && systemctl --user show-environment >/dev/null 2>&1; then
  mkdir -p "$UNITS"
  cat > "$UNITS/unity-openxr-linux.path" <<'EOF'
[Unit]
Description=Watch for Unity editor installs (unity-openxr-linux)

[Path]
PathChanged=%h/Unity/Hub/Editor
MakeDirectory=yes
Unit=unity-openxr-linux.service

[Install]
WantedBy=default.target
EOF
  cat > "$UNITS/unity-openxr-linux.service" <<'EOF'
[Unit]
Description=Apply unity-openxr-linux to installed Unity editors

[Service]
Type=oneshot
ExecStart=/usr/bin/env python3 -I %h/.local/share/unity-openxr-linux/uox.py install-editors --settle 60

[Install]
WantedBy=default.target
EOF
  systemctl --user daemon-reload
  systemctl --user enable --now unity-openxr-linux.path >/dev/null 2>&1 && say "New editors from Unity Hub will be wrapped automatically."
else
  warn "No systemd user session: after installing a new Unity editor, re-run ./install.sh"
fi

echo
say "Done. Open an OpenXR project from Unity Hub, start your OpenXR runtime (e.g. SteamVR), press Play."
echo "    Bypass for one launch:  UOX_DISABLE=1      Keep project graphics API:  UOX_NO_FORCE_VULKAN=1"
echo "    Logs: $STORE/wrapper.log, cwd.log        Uninstall: ./install.sh --uninstall"
