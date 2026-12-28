#!/usr/bin/env python3
"""unity-openxr-linux: run Unity's OpenXR plugin in the Linux editor.

Unity's com.unity.xr.openxr ships no Linux native plugin, but it does ship an Android
x86_64 build of libUnityOpenXR.so. This tool turns that build into something a glibc
process can load and wires it into every Linux Unity editor on this machine, without
changing any project files:

  prepare <project>     Make the patched plugin for the project's OpenXR version and print
                        the directory the editor must have on LD_LIBRARY_PATH.
  install-editors       Wrap each installed editor's binary and add the plugin stub to its
                        built-in com.unity.modules.xr package (Linux-only files).
  uninstall-editors     Undo install-editors.

  patch-xr <project>    Only apply the XR package fixes below to the project's package cache.

Project files are only ever read (Packages/*.json). The one thing written is the project's local,
untracked Library/PackageCache: the plugin stub, and the XR package fixes (see XR_FIXES), which
stop XR Plug-in Management and OpenXR from creating "XR 1" / "Settings 2" folders and duplicate
or overwritten settings assets when they run before the asset database has loaded the project.
"""

import argparse
import fcntl
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

HOME = os.path.expanduser("~")
STORE = os.environ.get("UOX_STORE") or os.path.join(HOME, ".local", "share", "unity-openxr-linux")
SRC = os.path.join(STORE, "src")
VERSIONS = os.path.join(STORE, "v")
LOADER = os.path.join(STORE, "lib", "libopenxr_loader.so.1")
# The loader from Ubuntu's libopenxr-loader1 needs libjsoncpp.so.25, bundled when the system lacks it.
LOADER_LIBS = (LOADER, os.path.join(STORE, "lib", "libjsoncpp.so.25"))
STUB = os.path.join(STORE, "lib", "libUnityOpenXR.so")
WRAPPER = os.path.join(STORE, "unity-wrapper.sh")

OPENXR = "com.unity.xr.openxr"
ANDROID_LIB = "Runtime/android/x64/libUnityOpenXR.so"
DEFAULT_REGISTRY = "https://packages.unity.com"
WRAPPER_MARKER = b"unity-openxr-linux editor wrapper"
STUB_DIR_NAME = "UnityOpenXRLinux"

BIONIC_LIBS = {b"libc.so", b"libm.so", b"libdl.so"}
SHIM_NAME = b"xrbc.so"

# Exported by bionic_shim.c; everything else the plugin imports is forwarded as-is.
SPECIAL = {
    "__errno", "__sF", "fputc", "putc", "fputs", "fflush", "fprintf", "fwrite", "vfprintf",
    "fileno", "__open_2", "__read_chk", "__strlen_chk", "android_set_abort_message",
    "sysconf", "strerror_r", "strtold", "strtold_l", "wcstold", "dlopen", "dlsym",
}
# glibc functions bionic_shim.c calls as real_<name> because it exports the same name.
REAL = ["fputc", "putc", "fputs", "fflush", "fwrite", "vfprintf", "fileno", "sysconf",
        "strtold", "strtold_l", "wcstold", "dlopen", "dlsym"]


def log(msg):
    print(f"[unity-openxr-linux] {msg}", file=sys.stderr)


# ---------------------------------------------------------------------------------------
# ELF patching

DT_NULL, DT_NEEDED, DT_STRTAB, DT_SONAME, DT_RUNPATH = 0, 1, 5, 14, 29
DT_VERNEED, DT_VERNEEDNUM = 0x6FFFFFFE, 0x6FFFFFFF


class Elf:
    def __init__(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            raise ValueError("not a 64-bit little-endian ELF file")
        if struct.unpack_from("<H", data, 18)[0] != 62:
            raise ValueError("not an x86_64 ELF file")
        self.data = bytearray(data)
        (self.phoff, self.shoff) = struct.unpack_from("<QQ", data, 32)
        (self.phentsize, self.phnum, self.shentsize, self.shnum) = struct.unpack_from("<HHHH", data, 54)
        self.phdrs = [struct.unpack_from("<IIQQQQQQ", data, self.phoff + i * self.phentsize)
                      for i in range(self.phnum)]

    def offset(self, vaddr):
        for p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ in self.phdrs:
            if p_type == 1 and p_vaddr <= vaddr < p_vaddr + p_filesz:
                return vaddr - p_vaddr + p_offset
        raise ValueError(f"address {vaddr:#x} not in a loaded segment")

    def dynamic(self):
        """Yield (file offset of the entry, tag, value)."""
        for p_type, _, p_offset, _, _, p_filesz, _, _ in self.phdrs:
            if p_type == 2:
                for off in range(p_offset, p_offset + p_filesz, 16):
                    tag, val = struct.unpack_from("<qQ", self.data, off)
                    if tag == DT_NULL:
                        return
                    yield off, tag, val
        return

    def string(self, off):
        return bytes(self.data[off:self.data.index(0, off)])

    def dynsym_name_offsets(self):
        """st_name of every .dynsym entry, read via section headers (empty if stripped of them)."""
        names = set()
        for i in range(self.shnum):
            sh = struct.unpack_from("<IIQQQQIIQQ", self.data, self.shoff + i * self.shentsize)
            if sh[1] == 11:  # SHT_DYNSYM
                for j in range(sh[5] // 24):
                    names.add(struct.unpack_from("<I", self.data, sh[4] + j * 24)[0])
        return names


def patch_plugin(data):
    """Point the bionic DT_NEEDED entries at the shim and turn DT_SONAME into DT_RUNPATH=$ORIGIN."""
    elf = Elf(data)
    dyn = list(elf.dynamic())
    strtab = elf.offset(next(v for _, t, v in dyn if t == DT_STRTAB))

    needed = {}
    soname_entry = None
    for off, tag, val in dyn:
        if tag == DT_NEEDED:
            needed[val] = elf.string(strtab + val)
        elif tag == DT_SONAME:
            soname_entry = (off, val)
        elif tag == DT_RUNPATH:
            raise ValueError("plugin already has a DT_RUNPATH; was it patched already?")

    unknown = set(needed.values()) - BIONIC_LIBS
    if unknown:
        raise ValueError(f"plugin needs libraries the shim does not provide: {sorted(unknown)}")
    if soname_entry is None:
        raise ValueError("plugin has no DT_SONAME to reuse for DT_RUNPATH")

    # Version-needed records name the same files; collect their string offsets too.
    rename = set(needed)
    verneed = next((v for _, t, v in dyn if t == DT_VERNEED), None)
    if verneed is not None:
        off = elf.offset(verneed)
        for _ in range(next(v for _, t, v in dyn if t == DT_VERNEEDNUM)):
            _, _, vn_file, _, vn_next = struct.unpack_from("<HHIII", elf.data, off)
            if elf.string(strtab + vn_file) in BIONIC_LIBS:
                rename.add(vn_file)
            off += vn_next

    # Don't overwrite bytes some symbol name shares through string-table tail merging.
    sym_names = elf.dynsym_name_offsets()

    def overwrite(str_off, new):
        old = elf.string(strtab + str_off)
        if len(new) > len(old):
            raise ValueError(f"replacement {new!r} longer than {old!r}")
        if any(str_off < s < str_off + len(old) + 1 for s in sym_names):
            raise ValueError(f"string {old!r} is shared with a symbol name")
        start = strtab + str_off
        elf.data[start:start + len(old)] = new.ljust(len(old), b"\0")

    for str_off in rename:
        overwrite(str_off, SHIM_NAME)
    entry_off, soname_off = soname_entry
    overwrite(soname_off, b"$ORIGIN")
    struct.pack_into("<q", elf.data, entry_off, DT_RUNPATH)
    return bytes(elf.data)


# ---------------------------------------------------------------------------------------
# Shim generation

def run(cmd, **kw):
    proc = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if proc.returncode:
        raise RuntimeError(f"{cmd[0]} failed:\n{proc.stderr.strip()}")
    return proc.stdout


def undefined_imports(path):
    out = run(["nm", "-D", "--undefined-only", path])
    return sorted({line.split()[-1].split("@")[0] for line in out.splitlines() if line.strip()})


def glibc_versions():
    """Default (@@) version of every symbol in libc.so.6 and libm.so.6."""
    versions = {}
    for lib in ("libc.so.6", "libm.so.6"):
        path = run(["gcc", "-print-file-name=" + lib]).strip()
        if not os.path.isabs(path):
            path = "/lib/x86_64-linux-gnu/" + lib
        for line in run(["nm", "-D", "--defined-only", "--with-symbol-versions", path]).splitlines():
            m = re.match(r"\S+ \w (\S+)@@(\S+)$", line)
            if m:
                versions.setdefault(m.group(1), m.group(2))
    return versions


def build_shim(plugin_path, out_dir):
    imports = undefined_imports(plugin_path)
    versions = glibc_versions()

    passthrough = [s for s in imports if s not in SPECIAL]
    missing = [s for s in passthrough if s not in versions]
    if missing:
        raise RuntimeError(f"plugin imports bionic symbols with no glibc equivalent: {missing}")

    # glibc functions are looked up at load time with dlvsym() (see uox_resolve_glibc); linking
    # against name@GLIBC_x while also defining name@@LIBC makes ld emit a corrupt .dynsym.
    table = sorted(set(passthrough) | set(REAL))
    index = {name: i for i, name in enumerate(table)}

    gen = tempfile.mkdtemp(prefix="uox-shim-")
    try:
        with open(os.path.join(gen, "glibc_real.h"), "w") as f:
            f.write(f"#define UOX_REAL_COUNT {len(table)}\n")
            f.write("".join(f"#define UOX_REAL_{name} {i}\n" for name, i in index.items()))
            f.write("static const char *const uox_real_names[] = {\n")
            f.write("".join(f'    "{name}",\n' for name in table))
            f.write("};\nstatic const char *const uox_real_versions[] = {\n")
            f.write("".join(f'    "{versions[name]}",\n' for name in table))
            f.write("};\n")

        with open(os.path.join(gen, "trampolines.S"), "w") as f:
            f.write(".text\n")
            for name in passthrough:
                f.write(f".globl bx_{name}\n.type bx_{name},@function\n"
                        f"bx_{name}: jmp *uox_real_table+{8 * index[name]}(%rip)\n"
                        f".symver bx_{name}, {name}@@@LIBC\n")
            f.write('.section .note.GNU-stack,"",@progbits\n')

        exported = sorted(set(passthrough) | SPECIAL)
        with open(os.path.join(gen, "xrbc.map"), "w") as f:
            f.write("LIBC {\n  global:\n")
            f.write("".join(f"    {name};\n" for name in exported))
            f.write("  local: *;\n};\n")

        out = os.path.join(out_dir, SHIM_NAME.decode())
        run(["gcc", "-shared", "-fPIC", "-O2", "-fno-builtin", "-I", gen,
             "-o", out, os.path.join(SRC, "bionic_shim.c"), os.path.join(gen, "trampolines.S"),
             "-Wl,--version-script=" + os.path.join(gen, "xrbc.map"),
             "-Wl,-soname," + SHIM_NAME.decode(), "-Wl,-z,now", "-Wl,--no-undefined",
             # Nothing references libm at link time; keep --as-needed from dropping it.
             "-Wl,--no-as-needed", "-ldl", "-lm"])
    finally:
        shutil.rmtree(gen, ignore_errors=True)

    # Every import must now be defined by the shim under version LIBC.
    defined = run(["nm", "-D", "--defined-only", "--with-symbol-versions", out])
    have = {m.group(1) for m in re.finditer(r" (\S+)@@LIBC$", defined, re.M)}
    unresolved = sorted(set(imports) - have)
    if unresolved:
        raise RuntimeError(f"shim is missing exports: {unresolved}")
    return len(imports)


# ---------------------------------------------------------------------------------------
# Finding the project's OpenXR package (read-only)

def read_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def openxr_package(project):
    """Return (version, source, location hint) or None if the project doesn't use OpenXR."""
    manifest = read_json(os.path.join(project, "Packages", "manifest.json")) or {}
    lock = read_json(os.path.join(project, "Packages", "packages-lock.json")) or {}
    locked = lock.get("dependencies", {}).get(OPENXR)
    if locked:
        return locked.get("version"), locked.get("source"), manifest.get("registry")
    requested = manifest.get("dependencies", {}).get(OPENXR)
    if requested:
        source = "local" if requested.startswith("file:") else "registry"
        return requested, source, manifest.get("registry")
    if os.path.isfile(os.path.join(project, "Packages", OPENXR, "package.json")):
        return "embedded", "embedded", None
    return None


def find_android_plugin(project, version, source, registry):
    """Return the bytes of the matching Android x86_64 libUnityOpenXR.so."""
    candidates = []
    if source == "embedded":
        candidates.append(os.path.join(project, "Packages", OPENXR))
    elif source == "local" and version.startswith("file:"):
        path = version[5:]
        candidates.append(path if os.path.isabs(path) else os.path.join(project, "Packages", path))

    cache = os.path.join(project, "Library", "PackageCache")
    if os.path.isdir(cache):
        dirs = [os.path.join(cache, d) for d in os.listdir(cache) if d.startswith(OPENXR + "@")]
        for d in sorted(dirs, key=os.path.getmtime, reverse=True):
            pkg = read_json(os.path.join(d, "package.json")) or {}
            if source in ("embedded", "local") or pkg.get("version") == version:
                candidates.append(d)

    for d in candidates:
        path = os.path.join(d, ANDROID_LIB)
        if os.path.isfile(path):
            with open(path, "rb") as f:
                return f.read()

    if source in ("registry", None) and version and re.fullmatch(r"[0-9A-Za-z.+-]+", version):
        base = (registry or DEFAULT_REGISTRY).rstrip("/")
        url = f"{base}/{OPENXR}/-/{OPENXR}-{version}.tgz"
        log(f"downloading {OPENXR} {version} from {base}")
        with urllib.request.urlopen(url, timeout=60) as resp:
            blob = resp.read()
        with tarfile.open(fileobj=io.BytesIO(blob), mode="r:gz") as tar:
            member = tar.getmember("package/" + ANDROID_LIB)
            return tar.extractfile(member).read()

    raise FileNotFoundError(f"no copy of {OPENXR} {version} found for {project}")


# ---------------------------------------------------------------------------------------
# Commands

def prepare(project):
    """Print the library directory for the project's OpenXR version, building it if needed."""
    project = os.path.abspath(project)
    pkg = openxr_package(project)
    if not pkg:
        return 3
    version, source, registry = pkg

    original = find_android_plugin(project, version, source, registry)
    digest = hashlib.sha256(original).hexdigest()[:16]
    label = version if source == "registry" else source
    vdir = os.path.join(VERSIONS, f"{re.sub(r'[^0-9A-Za-z.+-]', '_', label)}-{digest}")

    os.makedirs(VERSIONS, exist_ok=True)
    with open(os.path.join(VERSIONS, ".lock"), "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not os.path.isfile(os.path.join(vdir, ".ok")):
            build = tempfile.mkdtemp(prefix=".build-", dir=VERSIONS)
            try:
                with open(os.path.join(build, "libUnityOpenXR-android.so"), "wb") as f:
                    f.write(original)
                with open(os.path.join(build, "libUnityOpenXR-real.so"), "wb") as f:
                    f.write(patch_plugin(original))
                count = build_shim(os.path.join(build, "libUnityOpenXR-android.so"), build)
                os.remove(os.path.join(build, "libUnityOpenXR-android.so"))
                for lib in LOADER_LIBS:
                    if os.path.isfile(lib):
                        shutil.copy2(lib, build)
                with open(os.path.join(build, ".ok"), "w") as f:
                    f.write(f"{OPENXR} {label}\nsha256 prefix {digest}\nimports {count}\n")
                shutil.rmtree(vdir, ignore_errors=True)
                os.rename(build, vdir)
                log(f"built OpenXR plugin for {OPENXR} {label} ({count} bionic imports shimmed)")
            finally:
                shutil.rmtree(build, ignore_errors=True)
    patch_xr_packages(project)
    sync_project_stub(project)
    print(vdir)
    return 0


# ---------------------------------------------------------------------------------------
# XR package fixes
#
# XR Plug-in Management and OpenXR look up their settings assets from [InitializeOnLoad] code.
# When that code runs before the asset database knows the project's files (first open after the
# Library's asset database is rebuilt, or a domain reload in the middle of the startup import),
# they decide the folders/assets are missing:
#   * OpenXR asks AssetDatabase.GetSubFolders() whether Assets/XR/Settings exists and, when the
#     answer is incomplete, calls CreateFolder anyway -> "Assets/XR/Settings 2". Creating folders
#     under parents the database hasn't registered yet is also what leaves the database's folder
#     tree with Assets listing only XR (the rest of the project vanishes from the Project window).
#   * Both packages then CreateAsset() at the fixed settings path, overwriting the real settings
#     file (wiping interaction profiles / loaders) or creating a duplicate.
# Each fix makes one of those spots check the disk first: an existing folder is never re-created,
# and an existing settings file is never overwritten (the in-memory default is used until the
# database has loaded the real file, which happens moments later).

XR_FIXES = [
    # (id, package, file, regex, replacement); the id is written into the file as "uox-xr-fix:<id>"
    ("oxr-pkg-folder", "com.unity.xr.openxr", "Editor/OpenXRPackageSettings.cs",
     r"if \(shouldCreate\)(\s*)AssetDatabase\.CreateFolder\(path, pc\);",
     r"if (shouldCreate && !AssetDatabase.IsValidFolder(subFolder) && !System.IO.Directory.Exists(subFolder)) // uox-xr-fix:oxr-pkg-folder"
     r"\1AssetDatabase.CreateFolder(path, pc);"),
    ("oxr-editor-folder", "com.unity.xr.openxr", "Editor/OpenXREditorSettings.cs",
     r"if \(shouldCreate\)(\s*)AssetDatabase\.CreateFolder\(path, pc\);",
     r"if (shouldCreate && !AssetDatabase.IsValidFolder(subFolder) && !System.IO.Directory.Exists(subFolder)) // uox-xr-fix:oxr-editor-folder"
     r"\1AssetDatabase.CreateFolder(path, pc);"),
    ("oxr-pkg-asset", "com.unity.xr.openxr", "Editor/OpenXRPackageSettings.cs",
     r"(\n[ \t]*)AssetDatabase\.CreateAsset\(settings, path\);",
     r"\1if (System.IO.File.Exists(path)) // uox-xr-fix:oxr-pkg-asset (never overwrite a settings file the database hasn't loaded yet)"
     r"\1{\1    var existing = AssetDatabase.LoadAssetAtPath<OpenXRPackageSettings>(path);"
     r"\1    if (existing != null)\1        EditorBuildSettings.AddConfigObject(Constants.k_SettingsKey, existing, true);"
     r"\1    return existing != null ? existing : settings;\1}"
     r"\1AssetDatabase.CreateAsset(settings, path);"),
    ("oxr-editor-asset", "com.unity.xr.openxr", "Editor/OpenXREditorSettings.cs",
     r"(\n[ \t]*)AssetDatabase\.CreateAsset\(obj, targetPath\);",
     r"\1if (System.IO.File.Exists(targetPath)) // uox-xr-fix:oxr-editor-asset (never overwrite a settings file the database hasn't loaded yet)"
     r"\1{\1    var existing = AssetDatabase.LoadAssetAtPath<OpenXREditorSettings>(targetPath);"
     r"\1    return existing != null ? existing : obj as OpenXREditorSettings;\1}"
     r"\1AssetDatabase.CreateAsset(obj, targetPath);"),
    ("xrm-folder", "com.unity.xr.management", "Editor/EditorUtilities.cs",
     # 4.5+ checks IsValidFolder; older versions have OpenXR's GetSubFolders/shouldCreate loop.
     r"if \((?:!AssetDatabase\.IsValidFolder\(subFolder\)|shouldCreate)\)(\s*)AssetDatabase\.CreateFolder\(path, pc\);",
     r"if (!AssetDatabase.IsValidFolder(subFolder) && !System.IO.Directory.Exists(subFolder)) // uox-xr-fix:xrm-folder"
     r"\1AssetDatabase.CreateFolder(path, pc);"),
    ("xrm-asset", "com.unity.xr.management", "Editor/EditorUtilities.cs",
     r"(\n[ \t]*)AssetDatabase\.CreateAsset\(obj, targetPath\);",
     r"\1if (System.IO.File.Exists(targetPath)) // uox-xr-fix:xrm-asset (never overwrite an asset the database hasn't loaded yet)"
     r"\1    return AssetDatabase.LoadAssetAtPath<ScriptableObject>(targetPath);"
     r"\1AssetDatabase.CreateAsset(obj, targetPath);"),
    ("xrm-general-asset", "com.unity.xr.management", "Editor/XRGeneralSettingsPerBuildTarget.cs",
     r"(\n[ \t]*)AssetDatabase\.CreateAsset\(generalSettings, assetPath\);",
     r"\1if (System.IO.File.Exists(assetPath)) // uox-xr-fix:xrm-general-asset (never overwrite a settings file the database hasn't loaded yet)"
     r"\1{\1    var existing = AssetDatabase.LoadAssetAtPath<XRGeneralSettingsPerBuildTarget>(assetPath);"
     r"\1    if (existing == null)\1        return generalSettings;"
     r"\1    EditorBuildSettings.AddConfigObject(XRGeneralSettings.k_SettingsKey, existing, true);"
     r"\1    return existing;\1}"
     r"\1AssetDatabase.CreateAsset(generalSettings, assetPath);"),
    ("xrm-provider-asset", "com.unity.xr.management", "Editor/XRConfigurationProvider.cs",
     r"(\n[ \t]*)AssetDatabase\.CreateAsset\(settings, assetPath\);",
     r"\1if (System.IO.File.Exists(assetPath)) // uox-xr-fix:xrm-provider-asset (never overwrite a settings file the database hasn't loaded yet)"
     r"\1{\1    var existing = AssetDatabase.LoadAssetAtPath<ScriptableObject>(assetPath);"
     r"\1    if (existing != null)\1        EditorBuildSettings.AddConfigObject(m_BuildSettingsKey, existing, true);"
     r"\1    return existing != null ? existing : settings;\1}"
     r"\1AssetDatabase.CreateAsset(settings, assetPath);"),
]


def patch_xr_packages(project):
    """Apply XR_FIXES to the cached XR packages in the project's Library. Safe to run repeatedly."""
    cache = os.path.join(project, "Library", "PackageCache")
    try:
        entries = sorted(os.listdir(cache))
    except OSError:
        return
    applied, missing = [], []
    for fix_id, package, rel, pattern, replacement in XR_FIXES:
        for entry in entries:
            if entry.split("@")[0] != package:
                continue
            path = os.path.join(cache, entry, rel)
            try:
                with open(path, encoding="utf-8") as f:
                    text = f.read()
            except OSError:
                continue
            if f"uox-xr-fix:{fix_id}" in text:
                # Earlier versions of this fix used a field that doesn't exist (compile error).
                repaired = text.replace("XRGeneralSettings.settingsKey", "XRGeneralSettings.k_SettingsKey")
                if fix_id == "xrm-general-asset" and repaired != text:
                    write(path, repaired)
                    applied.append(f"{fix_id} repair ({entry})")
                continue
            new, count = re.subn(pattern, replacement, text, count=1)
            if count:
                write(path, new)
                applied.append(f"{fix_id} ({entry})")
            else:
                missing.append(f"{fix_id} ({entry}/{rel})")
    if applied:
        log("applied XR asset fixes: " + ", ".join(applied))
    if missing:
        log("XR fix anchor not found, left unpatched: " + ", ".join(missing))


def editor_roots():
    roots = [os.path.join(HOME, "Unity", "Hub", "Editor")]
    for name in ("UnityHub", "unityhub"):
        extra = read_json(os.path.join(HOME, ".config", name, "secondaryInstallPath.json"))
        if isinstance(extra, str) and extra:
            roots.append(extra)
    return [r for r in dict.fromkeys(roots) if os.path.isdir(r)]


def editors():
    for root in editor_roots():
        for name in sorted(os.listdir(root)):
            editor = os.path.join(root, name, "Editor")
            if os.path.exists(os.path.join(editor, "Unity")):
                yield editor


def is_wrapper(path):
    try:
        with open(path, "rb") as f:
            return WRAPPER_MARKER in f.read(4096)
    except OSError:
        return False


def newest_mtime(editor):
    paths = [editor, os.path.join(editor, "Data"), os.path.join(editor, "Unity")]
    return max(os.path.getmtime(p) for p in paths if os.path.exists(p))


def guid(name):
    return hashlib.md5(f"unity-openxr-linux/{name}".encode()).hexdigest()


FOLDER_META = """fileFormatVersion: 2
guid: {guid}
folderAsset: yes
DefaultImporter:
  externalObjects: {{}}
  userData:
  assetBundleName:
  assetBundleVariant:
"""

# Enabled for the Linux editor only: never part of a player build, never used on other OSes.
PLUGIN_META = """fileFormatVersion: 2
guid: {guid}
PluginImporter:
  externalObjects: {{}}
  serializedVersion: 2
  iconMap: {{}}
  executionOrder: {{}}
  defineConstraints: []
  isPreloaded: 0
  isOverridable: 0
  isExplicitlyReferenced: 0
  validateReferences: 1
  platformData:
  - first:
      : Any
    second:
      enabled: 0
      settings:
        Exclude Android: 1
        Exclude Editor: 0
        Exclude Linux64: 1
        Exclude OSXUniversal: 1
        Exclude Win: 1
        Exclude Win64: 1
  - first:
      Any:
    second:
      enabled: 0
      settings: {{}}
  - first:
      Editor: Editor
    second:
      enabled: 1
      settings:
        CPU: x86_64
        DefaultValueInitialized: true
        OS: Linux
  - first:
      Standalone: Linux64
    second:
      enabled: 0
      settings:
        CPU: None
  userData:
  assetBundleName:
  assetBundleVariant:
"""

SCRIPT_META = """fileFormatVersion: 2
guid: {guid}
MonoImporter:
  externalObjects: {{}}
  serializedVersion: 2
  defaultReferences: []
  executionOrder: 0
  icon: {{instanceID: 0}}
  userData:
  assetBundleName:
  assetBundleVariant:
"""

ASMDEF_META = """fileFormatVersion: 2
guid: {guid}
AssemblyDefinitionImporter:
  externalObjects: {{}}
  userData:
  assetBundleName:
  assetBundleVariant:
"""

# Editor-only assembly for the restart prompt (its code is also wrapped in #if UNITY_EDITOR_LINUX).
ASMDEF = {
    "name": "UnityOpenXRLinux.Editor",
    "rootNamespace": "UnityOpenXRLinux",
    "references": [],
    "includePlatforms": ["Editor"],
    "excludePlatforms": [],
    "allowUnsafeCode": False,
    "overrideReferences": False,
    "precompiledReferences": [],
    "autoReferenced": False,
    "defineConstraints": [],
    "versionDefines": [],
    "noEngineReferences": False,
}


def write(path, data):
    """Write only when the content differs, so Unity doesn't see changed files and reimport."""
    data = data.encode() if isinstance(data, str) else data
    try:
        with open(path, "rb") as f:
            if f.read() == data:
                return
    except OSError:
        pass
    with open(path, "wb") as f:
        f.write(data)


def write_stub(xr_module):
    """Puts the stub plugin and editor scripts into a com.unity.modules.xr package directory."""
    # Built-in packages are read-only to Unity, so every file and folder ships with its .meta.
    target = os.path.join(xr_module, STUB_DIR_NAME)
    editor_dir = os.path.join(target, "Editor")
    os.makedirs(editor_dir, exist_ok=True)
    write(target + ".meta", FOLDER_META.format(guid=guid("folder")))

    with open(STUB, "rb") as f:
        write(os.path.join(target, "libUnityOpenXR.so"), f.read())
    write(os.path.join(target, "libUnityOpenXR.so.meta"), PLUGIN_META.format(guid=guid("plugin")))

    write(editor_dir + ".meta", FOLDER_META.format(guid=guid("editor-folder")))
    asmdef = os.path.join(editor_dir, ASMDEF["name"] + ".asmdef")
    write(asmdef, json.dumps(ASMDEF, indent=4) + "\n")
    write(asmdef + ".meta", ASMDEF_META.format(guid=guid("asmdef")))
    for script, name in (("RestartPrompt.cs", "restart-prompt"), ("LinuxTargetRule.cs", "linux-target-rule")):
        with open(os.path.join(SRC, script), "rb") as f:
            write(os.path.join(editor_dir, script), f.read())
        write(os.path.join(editor_dir, script + ".meta"), SCRIPT_META.format(guid=guid(name)))


def install_stub(editor):
    xr_module = os.path.join(editor, "Data", "Resources", "PackageManager", "BuiltInPackages", "com.unity.modules.xr")
    if not os.path.isdir(xr_module):
        log(f"{editor}: no built-in com.unity.modules.xr package, skipping stub")
        return
    write_stub(xr_module)


def sync_project_stub(project):
    """Unity copies built-in packages into Library/PackageCache once and never refreshes them, so a
    project whose copy predates the install would never see the stub. Library is local and not
    shared, so this touches nothing other machines get."""
    cached = os.path.join(project, "Library", "PackageCache", "com.unity.modules.xr")
    if os.path.isfile(os.path.join(cached, "package.json")):
        write_stub(cached)


def install_editors(settle):
    deadline = time.time() + 3600
    for editor in editors():
        unity = os.path.join(editor, "Unity")
        real = os.path.join(editor, "Unity.uox-real")
        # Hub may still be extracting a fresh install; wait until it has been quiet a while.
        while settle and time.time() < deadline and time.time() - newest_mtime(editor) < settle:
            time.sleep(10)
        if not is_wrapper(unity):
            os.replace(unity, real)  # a fresh (or re-installed) editor binary
        shutil.copy2(WRAPPER, unity + ".uox-tmp")
        os.chmod(unity + ".uox-tmp", 0o755)
        os.replace(unity + ".uox-tmp", unity)
        install_stub(editor)
        log(f"applied to {editor}")
    return 0


def uninstall_editors():
    for editor in editors():
        unity = os.path.join(editor, "Unity")
        real = os.path.join(editor, "Unity.uox-real")
        if is_wrapper(unity) and os.path.isfile(real):
            os.replace(real, unity)
        xr_module = os.path.join(editor, "Data", "Resources", "PackageManager", "BuiltInPackages", "com.unity.modules.xr")
        shutil.rmtree(os.path.join(xr_module, STUB_DIR_NAME), ignore_errors=True)
        if os.path.exists(os.path.join(xr_module, STUB_DIR_NAME + ".meta")):
            os.remove(os.path.join(xr_module, STUB_DIR_NAME + ".meta"))
        log(f"removed from {editor}")
    # Projects the wrapper prepared got a copy in their package cache.
    try:
        with open(os.path.join(STORE, "wrapper.log")) as f:
            projects = {m.group(1) for m in re.finditer(r"^\S+ (.+) -> \S+$", f.read(), re.M)}
    except OSError:
        projects = set()
    for project in projects:
        cached = os.path.join(project, "Library", "PackageCache", "com.unity.modules.xr")
        shutil.rmtree(os.path.join(cached, STUB_DIR_NAME), ignore_errors=True)
        if os.path.exists(os.path.join(cached, STUB_DIR_NAME + ".meta")):
            os.remove(os.path.join(cached, STUB_DIR_NAME + ".meta"))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("prepare")
    p.add_argument("project")
    p = sub.add_parser("install-editors")
    p.add_argument("--settle", type=int, default=0, help="wait until an editor install has been idle this many seconds")
    sub.add_parser("uninstall-editors")
    p = sub.add_parser("patch-xr")
    p.add_argument("project")
    args = parser.parse_args()

    if sys.platform != "linux":
        log("Linux only; nothing to do")
        return 0
    if args.cmd == "prepare":
        return prepare(args.project)
    if args.cmd == "patch-xr":
        patch_xr_packages(os.path.abspath(args.project))
        return 0
    if args.cmd == "install-editors":
        return install_editors(args.settle)
    return uninstall_editors()


if __name__ == "__main__":
    sys.exit(main())
