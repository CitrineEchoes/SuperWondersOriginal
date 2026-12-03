#!/usr/bin/env python3
"""Packs a SuperWonders release: the program, ready made, and game-build/, what the player's PC needs to set the game up
from their own files (tools/setup_game.py). Nothing of the game is in it. Packing only: nothing is uploaded.

    SuperWonders/wonder.exe, libc++.dll, libunwind.dll, renhdrum.dll  the program (a build with NX_GAME_LIBRARY=ON); wonder on Linux
    SuperWonders/VERSION                                   this release's version
    SuperWonders/update.ini                                repo=<owner/name> for SuperWonders Update ("" : off)
    SuperWonders/recomplauncher.json                       how RecompLauncher sets it up and starts it
    SuperWonders/superwonders-manifest.txt                 every file above and below: size and SHA-256 (the updater
                                                           checks an update against it, and removes only what it names)
    SuperWonders/game-build/setup_game.py, gamebuild.py    the setup
    SuperWonders/game-build/recomp/, tools/                the recompiler, nso2bin, the shader, font and menu tools
    SuperWonders/game-build/include/nx/, gamelib_entry.cpp what the generated code includes, the library's entry
    SuperWonders/game-build/translator/                    the shader translator (a self-contained spirv_harness)
    SuperWonders/game-build/python/                        a Python with capstone, lz4, zstandard and fontTools (Windows)
    SuperWonders/game-build/toolchain/                     a cut-down llvm-mingw: clang and lld for x86-64 (Windows)
    SuperWonders/game-build/kit-id.txt                     tools/gamebuild.py's id of this kit

Then, beside the folder, the archive a GitHub release carries, by a name launchers can match:
SuperWonders-v<version>-Windows-x64.zip / SuperWonders-v<version>-Linux-x64.tar.gz (and <archive>.sig with --sign).

usage: pack_release.py --build <build dir> --out <dir> [--version V] [--repo owner/name] [--sign key.pem]
                       [--toolchain <llvm-mingw>] [--python <CPython install>] [--site-packages <dir>]
                       [--translator <dir of a published spirv_harness>] [--no-archive]
Linux: --linux-toolchain <dir with bin/clang++, lib/, sysroot/> and --linux-python <a relocatable Python with the modules>
(tools/linux/package.sh makes both in the build container) put them in game-build/; left out, the player's own
clang++ and python3 are used (a developer's portable folder). The AppImage itself: tools/linux/package.sh.
"""
import argparse
import getpass
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAME = "wonder"
WIN = os.name == "nt"
TOP = "SuperWonders"
PY_MODULES = ("capstone", "lz4", "zstandard", "fontTools")


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


def copytree(src, dst, ignore=None):
    shutil.copytree(src, dst, ignore=ignore, dirs_exist_ok=True, symlinks=True)


def sanitize_embedded_pdb_paths(folder):
    """Replace local source paths in .NET CodeView records with a neutral PDB name.

    The translator's DLLs can contain the build machine's absolute PDB path even when the PDB files themselves are
    omitted from the release. Keep the CodeView record length intact, but make the path non-identifying.
    """
    user = os.environ.get("USERNAME") or os.environ.get("USER") or getpass.getuser()
    roots = {os.path.expanduser("~"), f"Users/{user}", f"Users\\{user}"}
    roots.update(x.replace("\\", "/") for x in tuple(roots))
    roots.update(x.replace("/", "\\") for x in tuple(roots))
    encodings = ("utf-8", "utf-16-le")
    for base, dirs, files in os.walk(folder):
        dirs.sort()
        for name in sorted(files):
            path = os.path.join(base, name)
            if os.path.islink(path):
                continue
            with open(path, "rb") as f:
                data = f.read()
            original = data
            for root in roots:
                if not root or root in ("/", "\\"):
                    continue
                for encoding in encodings:
                    needle = root.encode(encoding)
                    suffix = ".pdb".encode(encoding)
                    placeholder = "source.pdb".encode(encoding)
                    start = 0
                    while True:
                        at = data.lower().find(needle.lower(), start)
                        if at < 0:
                            break
                        end = data.lower().find(suffix.lower(), at + len(needle))
                        if end < 0 or end - at > 4096:
                            start = at + len(needle)
                            continue
                        end += len(suffix)
                        width = end - at
                        if len(placeholder) <= width:
                            data = data[:at] + placeholder + b"\0" * (width - len(placeholder)) + data[end:]
                        start = end
            if data != original:
                with open(path, "wb") as f:
                    f.write(data)


def size(path):
    return sum(os.path.getsize(os.path.join(b, f)) for b, _, fs in os.walk(path) for f in fs)


def pack_toolchain(src, dst):
    """clang and lld for x86_64-w64-mingw32, the C++ library and the Windows headers and import libraries."""
    bins = ["clang.exe", "clang++.exe", "x86_64-w64-mingw32-clang++.exe", "ld.lld.exe", "libLLVM-*.dll",
            "libclang-cpp.dll", "libc++.dll", "libunwind.dll", "libwinpthread-1.dll", "clang-[0-9]*.exe",
            "x86_64-w64-windows-gnu.cfg", "x86_64-pc-windows-gnu.cfg", "mingw32-common.cfg"]
    for pat in bins:
        hits = glob.glob(os.path.join(src, "bin", pat))
        if not hits:
            raise SystemExit(f"toolchain: no bin/{pat} in {src}")
        for h in hits:
            copy(h, os.path.join(dst, "bin", os.path.basename(h)))
    copytree(os.path.join(src, "include"), os.path.join(dst, "include"))
    copytree(os.path.join(src, "x86_64-w64-mingw32"), os.path.join(dst, "x86_64-w64-mingw32"),
             ignore=shutil.ignore_patterns("*.pdb", "share", "bin"))
    for res in glob.glob(os.path.join(src, "lib", "clang", "*")):  # clang's own headers, compiler-rt for x86_64 only
        rel = os.path.relpath(res, src)
        copytree(os.path.join(res, "include"), os.path.join(dst, rel, "include"))
        for lib in glob.glob(os.path.join(res, "lib", "windows", "*x86_64*")):
            copy(lib, os.path.join(dst, rel, "lib", "windows", os.path.basename(lib)))
    if os.path.isfile(os.path.join(src, "LICENSE.TXT")):
        copy(os.path.join(src, "LICENSE.TXT"), os.path.join(dst, "LICENSE.TXT"))


def pack_python(src, site, dst):
    """A CPython install, without what the setup never uses, plus the modules it needs."""
    for f in os.listdir(src):
        p = os.path.join(src, f)
        if os.path.isfile(p) and (f.lower().endswith((".dll", ".exe")) or f.upper().startswith("LICENSE")):
            if f.lower() != "pythonw.exe":
                copy(p, os.path.join(dst, f))
    copytree(os.path.join(src, "DLLs"), os.path.join(dst, "DLLs"),
             ignore=shutil.ignore_patterns("_tkinter*", "tcl*", "tk*", "_test*", "*.pdb"))
    copytree(os.path.join(src, "Lib"), os.path.join(dst, "Lib"),
             ignore=shutil.ignore_patterns("test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip",
                                           "site-packages", "__pycache__", "lib2to3", "pydoc_data"))
    for pkg in PY_MODULES:
        hits = glob.glob(os.path.join(site, pkg)) + glob.glob(os.path.join(site, pkg.lower() + "-*.dist-info")) + \
            glob.glob(os.path.join(site, pkg + "-*.dist-info"))
        if not hits:
            raise SystemExit(f"python: {pkg} not in {site}")
        for h in hits:
            copytree(h, os.path.join(dst, "Lib", "site-packages", os.path.basename(h)),
                     ignore=shutil.ignore_patterns("__pycache__"))


def pack_kit(kit, a):
    py = sys.executable
    copy(os.path.join(REPO, "tools", "gamebuild.py"), os.path.join(kit, "gamebuild.py"))
    copy(os.path.join(REPO, "tools", "setup_game.py"), os.path.join(kit, "setup_game.py"))
    for f in glob.glob(os.path.join(REPO, "recomp", "*.py")):
        copy(f, os.path.join(kit, "recomp", os.path.basename(f)))
    copy(os.path.join(REPO, "tools", "nso2bin.py"), os.path.join(kit, "tools", "nso2bin.py"))
    copy(os.path.join(REPO, "tools", "fonts", "make_button_font.py"), os.path.join(kit, "tools", "fonts", "make_button_font.py"))
    copy(os.path.join(REPO, "tools", "wonder_menu_mod.py"), os.path.join(kit, "tools", "wonder_menu_mod.py"))
    for f in ("wonder_uw_map_hud.py", "wonder_uw_screen_backgrounds.py", "wonder_uw_prepare.py", "renodx_wonder.py"):
        copy(os.path.join(REPO, "tools", f), os.path.join(kit, "tools", f))
    open(os.path.join(kit, "tools", "__init__.py"), "w").close()
    for f in glob.glob(os.path.join(REPO, "tools", "maxwell", "*.py")):
        copy(f, os.path.join(kit, "tools", "maxwell", os.path.basename(f)))
    for h in ("cpu.h", "module.h", "gamelib.h"):
        copy(os.path.join(REPO, "runtime", "include", "nx", h), os.path.join(kit, "include", "nx", h))
    copy(os.path.join(REPO, "runtime", "src", "gamelib_entry.cpp"), os.path.join(kit, "gamelib_entry.cpp"))
    if not WIN:  # (first: the kit id names the compiler the kit builds with)
        if a.linux_toolchain:
            copytree(a.linux_toolchain, os.path.join(kit, "toolchain"), ignore=None)
        if a.linux_python:
            copytree(a.linux_python, os.path.join(kit, "python"), ignore=shutil.ignore_patterns("__pycache__"))
            py = os.path.join(kit, "python", "bin", "python3")
        # RecompLauncher can run this from an extracted tarball. AppImages use AppRun's
        # --recomp-prepare dispatch instead, because their bundled files live in SquashFS.
        setup_runner = os.path.join(kit, "recomp-setup")
        with open(setup_runner, "w", newline="\n") as f:
            f.write("#!/bin/sh\n"
                    "HERE=$(CDPATH= cd -- \"$(dirname -- \"$0\")\" && pwd)\n"
                    "[ \"${1:-}\" = \"--recomp-prepare\" ] && shift\n"
                    "exec \"$HERE/python/bin/python3\" -I -B \"$HERE/setup_game.py\" setup \"$@\"\n")
        os.chmod(setup_runner, 0o755)
    if a.translator:
        translator = os.path.join(kit, "translator")
        copytree(a.translator, translator, ignore=shutil.ignore_patterns("*.pdb"))
        sanitize_embedded_pdb_paths(translator)
        if not WIN:  # (an archive made on Windows has no executable bit: the setup must be able to start these)
            for exe in ("spirv_harness", "createdump"):
                p = os.path.join(kit, "translator", exe)
                if os.path.isfile(p):
                    os.chmod(p, 0o755)
    else:
        print("note: no --translator: this release can't translate shaders (setup stops at that step)")
    if a.shader_tools:  # spirv-cross and glslc for the HDR step (tools/renodx_wonder.py looks in shadertools/ first)
        found = 0
        for name in ("spirv-cross", "glslc"):
            for f in glob.glob(os.path.join(a.shader_tools, name + "*")):
                if os.path.isfile(f):
                    copy(f, os.path.join(kit, "shadertools", os.path.basename(f)))
                    if not WIN:
                        os.chmod(os.path.join(kit, "shadertools", os.path.basename(f)), 0o755)
                    found += 1
        if found < 2:
            raise SystemExit(f"--shader-tools: spirv-cross and glslc expected in {a.shader_tools}")
    else:
        print("note: no --shader-tools: the setup can't prepare the HDR shader (HDR keeps the game's tone curve)")
    if WIN:
        if not a.toolchain or not a.python:
            raise SystemExit("Windows: --toolchain (llvm-mingw) and --python (a CPython install) are needed")
        pack_toolchain(a.toolchain, os.path.join(kit, "toolchain"))
        site = a.site_packages or next(p for p in sys.path if p.endswith("site-packages"))
        pack_python(a.python, site, os.path.join(kit, "python"))
        py = os.path.join(kit, "python", "python.exe")
    kit_id = subprocess.run([py, "-I", "-B", os.path.join(kit, "gamebuild.py"), "id"], capture_output=True, text=True,
                            check=True).stdout.strip()
    with open(os.path.join(kit, "kit-id.txt"), "w", newline="\n") as f:
        f.write(kit_id + "\n")
    return kit_id


def _rl_choice(sid, label, key, options, default, help=None, group=None, when=None, advanced=False, extra_set=None):
    """Build a RecompLauncher choice setting entry sharing a consistent defaults/set structure."""
    def _set_map(val):
        m = {key: str(val)}
        if extra_set:
            m.update(extra_set)
        return m

    entry = {
        "id": sid,
        "label": label,
        "choices": [{"label": lbl, "set": _set_map(val)} for lbl, val in options],
        "defaults": _set_map(default),
    }
    if help:
        entry["help"] = help
    if group:
        entry["group"] = group
    if when:
        entry["when"] = when
    if advanced:
        entry["advanced"] = True
    return entry


def _rl_toggle(sid, label, key, default="0", **kwargs):
    """Build an Off/On choice setting for a 0/1 INI key."""
    return _rl_choice(sid, label, key, [("Off", "0"), ("On", "1")], default, **kwargs)


def _rl_slider(sid, label, key, minimum, maximum, step, default, fmt="%d", help=None, group=None, when=None, advanced=False):
    """Build a RecompLauncher numeric slider setting entry."""
    entry = {
        "id": sid,
        "label": label,
        "slider": {"key": key, "min": minimum, "max": maximum, "step": step, "format": fmt},
        "defaults": {key: str(default)},
    }
    if help:
        entry["help"] = help
    if group:
        entry["group"] = group
    if when:
        entry["when"] = when
    if advanced:
        entry["advanced"] = True
    return entry


def recomplauncher_json(version):
    """RecompLauncher's setup profile (docs/DEVELOPERS.md there): it starts our setup headless with the player's
    folder, then starts the program to play. The program's own launcher stays out of the way (--play)."""
    exe = f"{GAME}.exe" if WIN else GAME
    lib_name = f"{GAME}_game.dll" if WIN else f"lib{GAME}_game.so"
    if WIN:
        prepare_program = ["game-build/python/python.exe"]
        prepare_args = ["-u", "game-build/setup_game.py", "setup", "--exefs", "{input:game}/exefs",
                        "--romfs", "{input:game}/romfs", "--data-root", "{install}/data"]
        start_program = [exe]
    else:
        appimage = f"SuperWonders-v{version}-Linux-x64.AppImage"
        # RecompLauncher prefers the AppImage when present; an extracted tarball falls back
        # to the included setup runner and native executable.
        prepare_program = [appimage, "game-build/recomp-setup"]
        prepare_args = ["--recomp-prepare", "--exefs", "{input:game}/exefs", "--romfs", "{input:game}/romfs",
                        "--data-root", "{install}/data"]
        start_program = [appimage, exe]

    settings = [
        # Video
        _rl_toggle("fullscreen", "Full screen", "fullscreen", "0"),
        _rl_toggle("always_on_top", "Always on top", "always_on_top", "0",
                   help="Keeps the game window above other windows."),
        _rl_choice("aspect_ratio", "Aspect ratio", "aspect_ratio", [
            ("16:9 (Original)", "0"), ("21:9", "1"), ("32:9", "2"), ("16:10", "3"),
        ], "0"),
        _rl_choice("res", "Internal resolution", "internal_resolution", [
            ("Original", "0"), ("360p (640x360)", "9"), ("480p (854x480)", "8"), ("540p (960x540)", "7"),
            ("720p (1280x720)", "1"), ("900p (1600x900)", "2"), ("1080p (1920x1080)", "3"),
            ("1440p (2560x1440)", "4"), ("4K (3840x2160)", "5"), ("Native (display)", "6"),
        ], "0", help="What the game draws at. Original matches the console; Native uses your display resolution."),
        _rl_choice("vsync", "V-Sync", "vsync", [
            ("On", "0"), ("Fast", "1"), ("Adaptive", "2"), ("Off", "3"),
        ], "1", help="Fast shows the newest frame at each refresh without tearing."),
        _rl_choice("frame_cap", "Frame rate cap", "frame_cap",
                   [(f"{fps} FPS", str(fps)) for fps in (30, 60, 90, 120, 144, 240)],
                   "60", help="Higher caps require a display and PC that can sustain them."),
        _rl_choice("upscaler", "Upscaling", "upscaler", [("Bilinear", "0"), ("FSR 1", "1")], "1"),
        _rl_choice("fsr_sharpness", "FSR 1 sharpness", "fsr_sharpness", [
            ("0% (Softest)", "200"), ("50%", "150"), ("100%", "100"),
            ("150%", "50"), ("175% (Default)", "25"), ("200% (Sharpest)", "0"),
        ], "25", when={"upscaler": "1"}, help="Sharpening strength when FSR 1 upscaling is active."),
        _rl_choice("antialiasing", "Anti-aliasing", "antialiasing", [("Off", "0"), ("FXAA", "1"), ("SMAA", "2")], "0"),
        _rl_choice("anisotropy", "Anisotropic filtering", "anisotropy",
                   [("Game default", "0"), *[(f"{x}x", str(x)) for x in (2, 4, 8, 16)]], "0"),
        _rl_choice("shadow_scale", "Shadow resolution", "shadow_scale",
                   [("1x", "1"), ("2x", "2"), ("4x", "4")], "1",
                   help="Multiplies shadow map resolution (2x/4x smooths jagged shadow edges). Applies after restarting."),
        _rl_toggle("hdr", "HDR output", "hdr", "0",
                   help="Sends the picture in HDR (requires OS HDR enabled for your display). Applies after restarting."),

        # Audio
        _rl_slider("volume", "Volume", "volume", 0, 200, 5, "100", group="Audio",
                   help="Master audio volume percentage (0% to 200%)."),
        _rl_toggle("muted", "Mute audio", "muted", "0", group="Audio"),
        _rl_toggle("mute_in_background", "Mute in background", "mute_in_background", "0", group="Audio",
                   help="Automatically mutes game audio when the window loses focus."),
        _rl_choice("audio_mode", "Audio output", "audio_mode", [
            ("Stereo", "0"), ("Mono", "1"), ("5.1 Surround (PCM)", "2"),
        ], "0", group="Audio", help="5.1 PCM Surround requires restarting the game."),
        _rl_slider("stereo_separation", "Stereo separation", "stereo_separation", 0, 100, 5, "100",
                   group="Audio", when={"audio_mode": "0"},
                   help="Controls how wide sound effects are panned between left and right speakers."),

        # Controls
        _rl_choice("controller_preset", "Controller layout", "controller_preset", [
            ("Nintendo (A right, B bottom)", "1"), ("Xbox / DualSense (A bottom, B right)", "0"),
        ], "1", group="Controls"),
        _rl_choice("button_icons", "Button icons", "button_icons", [
            ("Automatic", "0"), ("Nintendo", "1"), ("Xbox", "2"), ("PlayStation", "3"),
        ], "0", group="Controls", help="Applies after restarting the game."),
        _rl_slider("rumble", "Controller rumble", "rumble", 0, 100, 10, "100", group="Controls",
                   help="Controller vibration strength percentage."),
        _rl_toggle("keyboard_separate", "Separate keyboard player", "keyboard_separate", "0", group="Controls",
                   help="Assigns the keyboard to Player 1 and starts controllers at Player 2."),
        _rl_toggle("mouse_gyro", "Mouse shake (gyro)", "mouse_gyro", "0", group="Controls",
                   help="Shaking the mouse triggers motion shake and hides the cursor in-game."),

        # Language & Interface
        _rl_choice("game_language", "Game language", "game_language", [
            ("English", "0"), ("Italiano", "1"), ("Deutsch", "2"), ("Français", "3"),
            ("Português (Brasil)", "4"), ("Español", "5"), ("한국어", "6"), ("日本語", "7"),
            ("Nederlands", "8"), ("Русский", "9"), ("Simplified Chinese", "10"),
            ("Traditional Chinese", "11"), ("Português", "12"), ("Español (Latinoamérica)", "13"),
            ("Français (Canada)", "14"), ("English (UK)", "15"), ("Thai", "16"), ("Polski", "17"),
        ], "0", group="Language & Interface", extra_set={"game_language_version": "2"}),
        _rl_choice("language", "Menu language", "language", [
            ("English", "0"), ("Italiano", "1"), ("Deutsch", "2"), ("Français", "3"),
            ("Español", "4"), ("한국어", "5"), ("日本語", "6"), ("العربية", "7"),
            ("Русский", "8"), ("Türkçe", "9"), ("Nederlands", "10"), ("简体中文", "11"), ("繁體中文", "12"),
        ], "0", group="Language & Interface", help="Language used for the in-game F1 quick settings menu."),
        _rl_choice("theme", "Overlay theme", "theme", [
            ("Obsidian", "0"), ("Cobalt", "1"), ("Emerald", "2"), ("Amber", "3"), ("Crimson", "4"),
        ], "0", group="Language & Interface"),

        # Overlay & Speedrun
        _rl_toggle("metrics_enabled", "Metrics overlay", "metrics_enabled", "0", group="Overlay & Speedrun"),
        _rl_choice("overlay_position", "Metrics overlay position", "overlay_position", [
            ("Top left", "0"), ("Top right", "1"), ("Bottom left", "2"), ("Bottom right", "3"),
        ], "0", group="Overlay & Speedrun", when={"metrics_enabled": "1"}),
        _rl_toggle("speedrun_timer", "Speedrun timer", "speedrun_timer", "0", group="Overlay & Speedrun"),
        _rl_choice("speedrun_timer_mode", "Speedrun timer mode", "speedrun_timer_mode", [
            ("IGT", "0"), ("RTA", "1"), ("IGT + RTA", "2"),
        ], "0", group="Overlay & Speedrun", when={"speedrun_timer": "1"}),
        _rl_choice("speedrun_timer_position", "Speedrun timer position", "speedrun_timer_position", [
            ("Top left", "0"), ("Top center", "1"), ("Top right", "2"),
            ("Bottom left", "3"), ("Bottom center", "4"), ("Bottom right", "5"),
        ], "2", group="Overlay & Speedrun", when={"speedrun_timer": "1"}),
        _rl_choice("speedrun_timer_size", "Speedrun timer size", "speedrun_timer_size", [
            ("Small", "0"), ("Normal", "1"), ("Large", "2"), ("Extra large", "3"),
        ], "1", group="Overlay & Speedrun", when={"speedrun_timer": "1"}),
        _rl_choice("speedrun_timer_color", "Speedrun timer color", "speedrun_timer_color", [
            ("White", "0"), ("Gold", "1"), ("Cyan", "2"), ("Green", "3"), ("Red", "4"), ("Pink", "5"),
        ], "0", group="Overlay & Speedrun", when={"speedrun_timer": "1"}),

        # HDR calibration
        _rl_slider("hdr_peak", "Peak brightness (nits)", "hdr_peak", 400, 4000, 50, "1000",
                   group="HDR", advanced=True, when={"hdr": "1"}),
        _rl_slider("hdr_paper_white", "Paper white (nits)", "hdr_paper_white", 80, 500, 5, "203",
                   group="HDR", advanced=True, when={"hdr": "1"}),
        _rl_choice("hdr_sdr_eotf", "SDR curve emulation", "hdr_sdr_eotf", [
            ("sRGB (Off)", "0"), ("Gamma 2.2", "1"), ("Gamma 2.4", "2"),
        ], "1", group="HDR", advanced=True, when={"hdr": "1"}),
        _rl_slider("hdr_highlights", "Highlights (%)", "hdr_highlights", 0, 300, 5, "100",
                   group="HDR", advanced=True, when={"hdr": "1"}),
        _rl_slider("hdr_highlight_start", "Highlight start (%)", "hdr_highlight_start", 50, 300, 5, "100",
                   group="HDR", advanced=True, when={"hdr": "1"}),

        # Advanced
        _rl_toggle("pause_in_background", "Pause in background", "pause_in_background", "0",
                   group="Advanced", advanced=True,
                   help="Automatically pauses the game and audio when the window loses focus."),
        _rl_toggle("ignore_pad_in_background", "Ignore controller in background", "ignore_pad_in_background", "0",
                   group="Advanced", advanced=True),
        _rl_toggle("discord_rpc", "Discord Rich Presence", "discord_rpc", "1",
                   group="Advanced", advanced=True),
        _rl_slider("memory_limit_gb", "Memory cleanup threshold (GB)", "memory_limit_gb", 2, 32, 1, "8",
                   group="Advanced", advanced=True),
        _rl_toggle("lowvram", "Low VRAM", "low_vram_profile", "0",
                   group="Advanced", advanced=True, help="For graphics cards with 4 GB or less."),
    ]

    ini_defaults = {}
    for s in settings:
        ini_defaults.update(s["defaults"])

    return {
        "$schema": "https://recomplauncher.com/schema/recomplauncher.json",
        "format": 1,
        "name": "SuperWonders",
        "repo": "vfjoo888/SuperWonders",
        "inputs": [{
            "id": "game",
            "role": "game",
            "formats": [{"type": "folder"}],
            "label": "Your Super Mario Bros. Wonder game files, extracted, version 1.0.0 or 1.2.1: a folder holding exefs and romfs.",
            "check": {"file": "exefs/main"},
        }],
        "prepare": {
            "program": prepare_program,
            "args": prepare_args,
            "done": [f"{{install}}/data/game/{lib_name}"],
            "label": "Builds the game code and the shaders from your game files (about 15 minutes, once)",
        },
        "start": {"program": start_program, "args": ["--play"], "env": {"NX_DATA_ROOT": "{install}/data"}},
        "config": [{"id": "main", "format": "ini", "file": [{"path": "{install}/data/pc-settings.ini"}],
                    "new": ini_defaults}],
        "groups": [
            {"id": "Audio"},
            {"id": "Controls"},
            {"id": "Language & Interface"},
            {"id": "Overlay & Speedrun"},
            {"id": "HDR", "advanced": True},
            {"id": "Advanced", "advanced": True},
        ],
        "settings": settings,
        "saves": ["{install}/data/user/save"],
        "folders": {"logs": [{"path": "{install}/data"}]},
        "actions": [{"id": "open_logs", "label": "Open log folder", "open": "logs"}],
        "looks": {"allowed": True, "graphics": "vulkan"},
        "system": {
            "windows": {"version": "10", "graphics": {"vulkan": "1.3"}},
            "linux": {"graphics": {"vulkan": "1.3"}},
        },
        "exit_codes": {"0": "ok", "1": "SuperWonders stopped with an error: its log is data/nx.log"},
    }


def drop_caches(folder):
    """Python's bytecode caches: never shipped (a .pyc keeps the path it was compiled at; Python makes them again)."""
    for base, dirs, files in os.walk(folder):
        for d in [d for d in dirs if d == "__pycache__"]:
            shutil.rmtree(os.path.join(base, d))
            dirs.remove(d)
        for f in files:
            if f.endswith((".pyc", ".pyo")):
                os.remove(os.path.join(base, f))


# Files that may say "OneDrive" (Windows' own known-folder names, FOLDERID_OneDrive / SkyDrive): the toolchain's
# Windows headers and import libraries, nothing else.
ONEDRIVE_OK = re.compile(r"(^|.*/)game-build/toolchain/.*\.(h|a|def)$", re.I)
GAME_FILE = re.compile(r"(^|/)(main|sdk|main\.npdm|rtld)$|\.(nso|nro|nca|nsp|xci|npdm|sarc|szs|bfres|bntx|zs|byml|msbt|blarc)$|"
                       r"(^|/)(romfs|exefs)(/|$)", re.I)


# An e-mail address. Looked for in SuperWonders' own files only: the third-party parts of a release (Python's
# standard library, the compiler's headers, the .NET runtime) are full of their authors' public addresses.
# (With a real top-level domain at the end: shader code in the program has names such as "X@entryPointOutput.pos".)
TLDS = (b"com|org|net|edu|gov|mil|int|io|me|dev|app|co|info|biz|xyz|tech|online|email|mail|cloud|uk|de|fr|it|es|nl|be|"
        b"ch|at|se|no|fi|dk|pl|cz|pt|ie|ru|ua|jp|cn|kr|tw|hk|in|au|nz|ca|us|br|mx|ar|cl|eu|is|gg|tv|me|ai|so|to|ly|im")
EMAIL = re.compile(rb"[A-Za-z0-9._%+-]{1,64}@[A-Za-z0-9-]{1,63}(?:\.[A-Za-z0-9-]{1,63})*\.(?:" + TLDS +
                   rb")(?![A-Za-z0-9])", re.I)
THIRD_PARTY = ("game-build/python/", "game-build/toolchain/", "game-build/translator/")
# Personal strings to refuse anywhere in a release, one per line ('#' comments): the packer's own names, mail,
# folders. Local and untracked (.gitignore), so nothing personal is ever written in the code.
EXTRA = os.path.join(REPO, "tools", "privacy-extra.txt")


def privacy_check(folder):
    """Fails the pack if anything in `folder` names the machine that packed it or holds the game. Looks at every
    file's name and contents (UTF-8 and UTF-16, as programs keep paths in either): this PC's home folder and user
    name, the private game data folder, OneDrive, an e-mail address (in SuperWonders' own files), the strings in
    tools/privacy-extra.txt, and files that are, or come from, the game."""
    home = os.path.expanduser("~")
    user = os.environ.get("USERNAME") or os.environ.get("USER") or getpass.getuser()
    needles = {  # name -> the text
        # (with a separator after it: a path inside the home folder. The bare name can be ordinary text, e.g. "/root"
        # in the .NET runtime when the build runs as root.)
        "home folder": home.rstrip("\\/") + os.sep, "home folder (/)": home.replace("\\", "/").rstrip("/") + "/",
        "SuperWonders-private": "SuperWonders-private", "OneDrive": "OneDrive",
        "user folder": f"Users\\{user}", "user folder (/)": f"Users/{user}", "home (Linux)": f"/home/{user}/",
    }
    if os.path.isfile(EXTRA):
        with open(EXTRA, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#"):
                    needles[f"a string from {os.path.basename(EXTRA)}"  + f" #{len(needles)}"] = line
    pats = []
    for name, text in needles.items():
        for enc in ("utf-8", "utf-16-le"):
            pat = re.escape(text.encode(enc))
            if name == "OneDrive":  # (not Windows' known-folder id FOLDERID_OneDrive, which every Windows program has)
                pat = b"(?<!" + re.escape("FOLDERID_".encode(enc)) + b")" + pat
            if name.startswith("home"):  # (not "Users\<name>": that one always follows a drive, C:\)
                # Only where a path starts (after the start of the file, a NUL, a quote, a space...), never inside
                # another path: build machines' "/opt/rh/devtoolset-10/root/usr/..." in manylinux wheels and LLVM.
                c = b"[A-Za-z0-9_./\\\\-]"
                pat = (b"(?<!" + c + b")" if enc == "utf-8" else b"(?<!" + c + b"\x00)") + pat
            pats.append((name, re.compile(pat, re.I)))
    problems = []
    for base, dirs, files in os.walk(folder):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(base, f)
            rel = os.path.relpath(p, folder).replace(os.sep, "/")
            if GAME_FILE.search(rel) and not rel.startswith(("game-build/toolchain/", "game-build/python/")):
                problems.append(f"{rel}: looks like a game file")
            if os.path.islink(p):
                continue
            with open(p, "rb") as fh:
                data = fh.read()
            # Random bytes in a native executable can accidentally match the email regex (and removing NULs
            # makes that far more likely). Paths and game-file signatures are still checked in binaries below.
            is_native_binary = data.startswith((b"\x7fELF", b"MZ", b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf"))
            is_third_party = any(rel.startswith(prefix) or f"/{prefix}" in f"/{rel}" for prefix in THIRD_PARTY)
            if not is_third_party and not is_native_binary:
                m = EMAIL.search(data) or EMAIL.search(data.replace(b"\x00", b""))
                if m:
                    problems.append(f"{rel}: contains an e-mail address ({m.group()!r})")
            for name, pat in pats:
                if name == "OneDrive" and ONEDRIVE_OK.search(rel):
                    continue
                m = pat.search(data)
                if m:
                    at = data[max(0, m.start() - 40):m.end() + 40]
                    problems.append(f"{rel}: contains {name} ({at!r})")
                    break
    if problems:
        print("privacy check FAILED: this release must not ship:")
        for line in problems[:60]:
            print("  " + line)
        if len(problems) > 60:
            print(f"  ... and {len(problems) - 60} more")
        raise SystemExit(1)
    print(f"privacy check: {folder}: nothing of this PC or of the game")


def write_manifest(folder, version):
    lines = ["superwonders-update-manifest 1", f"version {version}"]
    for base, dirs, files in os.walk(folder):
        dirs.sort()
        for name in sorted(files):
            p = os.path.join(base, name)
            rel = os.path.relpath(p, folder).replace(os.sep, "/")
            if rel == "superwonders-manifest.txt" or os.path.islink(p):  # (links come with the archive, not the list)
                continue
            h = hashlib.sha256()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            lines.append(f"f {h.hexdigest()} {os.path.getsize(p)} {rel}")
    with open(os.path.join(folder, "superwonders-manifest.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    return len(lines) - 2


def archive(out, folder, version):
    if WIN:
        name = f"SuperWonders-v{version}-Windows-x64.zip"
        with zipfile.ZipFile(os.path.join(out, name), "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for base, dirs, files in os.walk(folder):
                dirs.sort()
                for f in sorted(files):
                    p = os.path.join(base, f)
                    z.write(p, TOP + "/" + os.path.relpath(p, folder).replace(os.sep, "/"))
    else:
        name = f"SuperWonders-v{version}-Linux-x64.tar.gz"
        with tarfile.open(os.path.join(out, name), "w:gz") as t:
            t.add(folder, arcname=TOP)
    return os.path.join(out, name)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True, help="a build folder with NX_GAME_LIBRARY=ON")
    ap.add_argument("--out", required=True)
    ap.add_argument("--version", default=open(os.path.join(REPO, "VERSION")).read().strip())
    ap.add_argument("--repo", default="vfjoo888/SuperWonders", help="the GitHub repository SuperWonders Update checks (owner/name)")
    ap.add_argument("--sign", help="the repository owner's release key (PEM): writes <archive>.sig (docs/RELEASES.md)")
    ap.add_argument("--pubkey", default="", help="the release key's public half (tools/sign_update.py --public), for "
                                                  "update.ini: then only releases signed with it are installed")
    ap.add_argument("--toolchain", help="llvm-mingw (Windows)")
    ap.add_argument("--python", help="a CPython install (Windows)")
    ap.add_argument("--site-packages", help=f"where {', '.join(PY_MODULES)} are (default: this Python's)")
    ap.add_argument("--translator", help="a published spirv_harness (dotnet publish --self-contained)")
    ap.add_argument("--shader-tools", help="a folder with spirv-cross and glslc (the Vulkan SDK's Bin) for the HDR step")
    ap.add_argument("--linux-toolchain", help="Linux: clang, lld and a sysroot for game-build/toolchain")
    ap.add_argument("--linux-python", help="Linux: a relocatable Python with the modules, for game-build/python")
    ap.add_argument("--no-archive", action="store_true")
    if len(sys.argv) == 3 and sys.argv[1] == "--check-only":  # (any folder: the AppImage's AppDir, tools/linux/package.sh)
        drop_caches(sys.argv[2])
        privacy_check(sys.argv[2])
        return 0
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    folder = os.path.join(out, TOP)
    if os.path.exists(folder):
        shutil.rmtree(folder)
    exe = f"{GAME}.exe" if WIN else GAME
    program = [exe] + (["libc++.dll", "libunwind.dll", "renhdrum.dll"] if WIN else ["librenhdrum.so"])
    for f in program:
        if not os.path.isfile(os.path.join(a.build, f)):
            raise SystemExit(f"{a.build}: no {f} (a build with NX_GAME_LIBRARY=ON)")
        copy(os.path.join(a.build, f), os.path.join(folder, f))
    # The runtime selects launcher or direct game boot from its executable name.
    launcher_exe = f"{GAME}-launcher" + (".exe" if WIN else "")
    copy(os.path.join(a.build, exe), os.path.join(folder, launcher_exe))
    if os.path.isfile(os.path.join(a.build, f"{GAME}_game.dll")) or os.path.isfile(os.path.join(a.build, f"lib{GAME}_game.so")):
        print("note: the build's game code library is not packed (it holds the game)")
    with open(os.path.join(folder, "VERSION"), "w", newline="\n") as f:
        f.write(a.version + "\n")
    with open(os.path.join(folder, "update.ini"), "w", newline="\n") as f:
        f.write("# SuperWonders Update checks this GitHub repository's releases. Empty: no checks.\n"
                f"repo={a.repo}\n"
                "# The repository owner's release key, public half (docs/RELEASES.md). Set: only releases signed with\n"
                "# it are installed. Empty: GitHub's SHA-256 of the file alone is checked.\n"
                f"pubkey={a.pubkey}\n")
    with open(os.path.join(folder, "recomplauncher.json"), "w", newline="\n") as f:
        json.dump(recomplauncher_json(a.version), f, indent=2)
    kit_id = pack_kit(os.path.join(folder, "game-build"), a)
    drop_caches(folder)
    privacy_check(folder)
    n = write_manifest(folder, a.version)
    print(f"{folder}: {n} files, {size(folder) / 1e6:.0f} MB, version {a.version}, kit {kit_id}")
    if not a.no_archive:
        arc = archive(out, folder, a.version)
        print(f"{arc}: {os.path.getsize(arc) / 1e6:.0f} MB")
        if a.sign:
            subprocess.run([sys.executable, os.path.join(REPO, "tools", "sign_update.py"), arc, a.sign], check=True)


if __name__ == "__main__":
    sys.exit(main())
