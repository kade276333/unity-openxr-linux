#!/bin/bash
# Removes unity-openxr-linux: restores editor binaries, removes the stub, units and store.
set -uo pipefail

store="$HOME/.local/share/unity-openxr-linux"
units="$HOME/.config/systemd/user"

systemctl --user disable --now unity-openxr-linux.path unity-openxr-linux.service 2>/dev/null
rm -f "$units/unity-openxr-linux.path" "$units/unity-openxr-linux.service"
systemctl --user daemon-reload

[[ -f "$store/uox.py" ]] && python3 -I "$store/uox.py" uninstall-editors

# Only undo the OpenXR runtime choice if this tool made it.
if [[ -f "$store/.set-active-runtime" && -L "$HOME/.config/openxr/1/active_runtime.json" ]]; then
    rm -f "$HOME/.config/openxr/1/active_runtime.json"
fi

rm -f "${XDG_DATA_HOME:-$HOME/.local/share}/vulkan/implicit_layer.d/unity_openxr_linux.json"
rm -rf "$store"
echo "unity-openxr-linux removed."
