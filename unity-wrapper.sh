#!/bin/bash
# unity-openxr-linux editor wrapper (installed as Editor/Unity; the real binary is Unity.uox-real).
#
# For projects that use com.unity.xr.openxr it puts the matching patched OpenXR plugin on
# LD_LIBRARY_PATH and starts the editor on Vulkan (the plugin's OpenGL path is GLES/EGL only).
# Everything else is passed through untouched. Set UOX_DISABLE=1 to bypass it entirely,
# UOX_NO_FORCE_VULKAN=1 to keep the project's own graphics API.
#
# UOX_VK_TIMELINE=1 turns on the Vulkan layer that gives the editor's device the timeline
# semaphores SteamVR needs. UOX_SESSION_LIBDIR tells the editor-side restart prompt which plugin build this session
# loaded, so it can offer a restart when the project needs a different one.

real="$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/Unity.uox-real"
store="$HOME/.local/share/unity-openxr-linux"
args=("$@")

# An editor started from another editor (File > Open Project) inherits that one's setup.
unset UOX_SESSION_LIBDIR UOX_VK_TIMELINE
if [[ -n "$LD_LIBRARY_PATH" ]]; then
    kept=()
    IFS=: read -ra entries <<<"$LD_LIBRARY_PATH"
    for entry in "${entries[@]}"; do
        [[ -n "$entry" && "$entry" != "$store/v/"* ]] && kept+=("$entry")
    done
    LD_LIBRARY_PATH="$(IFS=:; echo "${kept[*]}")"
    [[ -n "$LD_LIBRARY_PATH" ]] && export LD_LIBRARY_PATH || unset LD_LIBRARY_PATH
fi

project=""
for ((i = 0; i < ${#args[@]}; i++)); do
    case "${args[i],,}" in
        -projectpath | -createproject) project="${args[i + 1]}" ;;
    esac
done

if [[ -n "$project" && -z "$UOX_DISABLE" && -f "$store/uox.py" ]]; then
    libdir="$(timeout 300 python3 -I "$store/uox.py" prepare "$project" 2>>"$store/wrapper.log")"
    if [[ $? -eq 0 && -d "$libdir" ]]; then
        export LD_LIBRARY_PATH="$libdir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        export UOX_SESSION_LIBDIR="$libdir"
        export UOX_VK_TIMELINE=1  # enables the Vulkan layer (src/vk_layer.c) for this editor
        echo "$(date -Is) $project -> $libdir" >>"$store/wrapper.log"
        graphics_flag=' -force-(vulkan|gl|opengl)'
        if [[ -z "$UOX_NO_FORCE_VULKAN" && ! " ${args[*],,} " =~ $graphics_flag ]]; then
            args+=(-force-vulkan)
        fi
        # Working-directory guard (src/cwdtrace.c). Once the editor is in its project root, anything that
        # tries to move it elsewhere is refused and logged with a backtrace to cwd.log: a moved cwd makes
        # asset refreshes scan the wrong folder and wipes the asset DB's folder tree. Forked children are
        # untouched. UOX_CWD_GUARD=0 = log only, UOX_NO_CWD_TRACE=1 = off entirely.
        # It also hooks mkdir/mkdirat: any Temp/ADB-Refresh* dir that would land outside <project>/Temp is logged
        # as STRAY (with backtrace) and redirected there, and a cwd that drifted without chdir is logged as DRIFT
        # and reset. Look for STRAY/DRIFT/REFUSED in cwd.log.
        trace="$store/lib/libuox_cwdtrace.so"
        if [[ -z "$UOX_NO_CWD_TRACE" && -f "$trace" ]]; then
            [[ ":$LD_PRELOAD:" != *":$trace:"* ]] && export LD_PRELOAD="$trace${LD_PRELOAD:+:$LD_PRELOAD}"
            export UOX_CWD_LOG="$store/cwd.log"
            export UOX_EDITOR_PID=$$  # exec below keeps this pid, so it is the editor's
            UOX_CWD_PROJECT="$(readlink -f "$project")" && export UOX_CWD_PROJECT
            echo "$(date '+%F %T') pid=$$ editor start $project" >>"$UOX_CWD_LOG"
        fi
    fi
fi

exec -a "${BASH_SOURCE[0]}" "$real" "${args[@]}"
