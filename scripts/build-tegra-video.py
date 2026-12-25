#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for UniXNU-tegra234-video (host check or macOS 27 arm64e XNU archive)."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

CORE_SRCS = [
    "src/core/TegraHost1xHw.cpp",
    "src/core/TegraNvdecHw.cpp",
    "src/core/TegraNvencHw.cpp",
    "src/core/NvdecClc7b0.cpp",
    "src/core/NvdecH264Core.cpp",
    "src/core/NvdecHevcCore.cpp",
]
KEXT_SRCS = [
    "src/kext/OrinHost1x.cpp",
    "src/kext/OrinNvdec.cpp",
    "src/kext/OrinNvenc.cpp",
    "src/kext/OrinVtParavirt.cpp",
    "src/kext/OrinVtHost.cpp",
    "src/kext/OrinVideoBoot.cpp",
]


def find_tegra_bpmp(tree: pathlib.Path, device: str | None) -> pathlib.Path:
    candidates = []
    env_dir = os.environ.get("UNIXNU_TEGRA_COMMON_DIR")
    if env_dir:
        candidates.append(pathlib.Path(env_dir))
    if device:
        candidates.append(pathlib.Path(device).resolve().parent / "UniXNU-tegra234-common")
    for base in (ROOT, tree.resolve()):
        for parent in (base, *base.parents):
            candidates.append(parent / "UniXNU-tegra234-common")
    for repo in candidates:
        p = repo / "kits" / "Tegra234Platform" / "TegraBpmp.c"
        if p.is_file():
            return p
    raise SystemExit("build-tegra-video.py: UniXNU-tegra234-common/kits/Tegra234Platform/TegraBpmp.c not found")


def compile_xnu_cpp(record: dict, src: pathlib.Path, dst: pathlib.Path, sdk: str, extra: list[str]) -> None:
    cmd, args, i = [], record["arguments"], 0
    while i < len(args):
        value = args[i]
        if value == record["file"]:
            cmd.append(str(src))
        elif value == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif value in ("-MF", "-MT", "-MJ"):
            i += 1
        elif value == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif not value.startswith("-W"):
            cmd.append(value)
        i += 1
    cmd += [
        "-isysroot", sdk,
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-Wno-overloaded-virtual",
        *extra,
    ]
    subprocess.check_call(cmd, cwd=record["directory"])


def compile_xnu_c(record: dict, src: pathlib.Path, dst: pathlib.Path, sdk: str, extra: list[str]) -> None:
    cmd, args, i = [], record["arguments"], 0
    cxx_only = {
        "-fno-exceptions", "-fno-rtti", "-fapple-kext",
        "-fcheck-new", "-fno-builtin-operator-new",
        "--driver-mode=g++", "-fsized-deallocation",
        "-fc++-static-destructors=none",
    }
    while i < len(args):
        value = args[i]
        if i == 0 and value.endswith("clang++"):
            cmd.append(value[:-2])
        elif value == record["file"]:
            cmd.append(str(src))
        elif value == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif value in ("-MF", "-MT", "-MJ"):
            i += 1
        elif value == "-xc++":
            cmd.append("-xc")
        elif value == "-x" and i + 1 < len(args) and args[i + 1] == "c++":
            cmd += ["-x", "c"]
            i += 1
        elif value.startswith("-std=c++") or value.startswith("-std=gnu++"):
            cmd.append("-std=c11")
        elif value == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif value in cxx_only:
            pass
        elif not value.startswith("-W"):
            cmd.append(value)
        i += 1
    cmd += ["-isysroot", sdk, "-Os", "-Wall", "-Wextra", "-Werror", *extra]
    subprocess.check_call(cmd, cwd=record["directory"])


def check_no_weak_imports(archive: pathlib.Path) -> None:
    nm_out = subprocess.check_output(["xcrun", "nm", "-m", str(archive)], text=True)
    bad = [
        line.strip()
        for line in nm_out.splitlines()
        if "(undefined)" in line and "weak" in line
    ]
    if bad:
        raise SystemExit(
            "build-tegra-video.py: forbidden weak undefined imports found:\n  "
            + "\n  ".join(bad)
        )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["plan", "host-syntax", "macos-xnu"], default="plan")
    parser.add_argument("--tree", type=pathlib.Path, default=pathlib.Path.cwd())
    parser.add_argument("--device", type=str, default=os.environ.get("UNIXNU_DEVICE"))
    parser.add_argument("--with-bpmp", action="store_true",
                        help="Archive TegraBpmp.o into libTegraVideo.a (omit when linked via libNvidiaGpu.a)")
    args = parser.parse_args()

    if args.mode == "plan":
        print("Archive: libTegraVideo.a (arm64e macOS 27.3 kernel)")
        print("Core:   ", ", ".join(CORE_SRCS))
        print("Kext:   ", ", ".join(KEXT_SRCS))
        return 0

    if args.mode == "host-syntax":
        subprocess.check_call(["make", "test", "cli"], cwd=ROOT)
        return 0

    tree = args.tree.resolve()
    bpmp_c = find_tegra_bpmp(tree, args.device)
    record_path = (
        tree
        / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    )
    if not record_path.is_file():
        raise SystemExit(f"build-tegra-video.py: missing {record_path}")
    record = json.loads(record_path.read_text().strip().rstrip(","))
    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()

    out_dir = tree / "build" / "tegra-video"
    out_dir.mkdir(parents=True, exist_ok=True)
    extra = [
        "-I", str(ROOT / "include"),
        "-I", str(bpmp_c.parent),
    ]
    xnu_osfmk = tree / ".cache" / "xnu-work" / "osfmk"
    if xnu_osfmk.is_dir():
        extra += ["-I", str(xnu_osfmk)]

    objs = []
    for rel in CORE_SRCS + KEXT_SRCS:
        src = ROOT / rel
        obj = out_dir / (src.stem + ".o")
        compile_xnu_cpp(record, src, obj, sdk, extra)
        objs.append(obj)

    if args.with_bpmp:
        bpmp_obj = out_dir / "TegraBpmp.o"
        compile_xnu_c(record, bpmp_c, bpmp_obj, sdk, ["-I", str(bpmp_c.parent)])
        objs.append(bpmp_obj)

    archive = out_dir / "libTegraVideo.a"
    archive.unlink(missing_ok=True)
    subprocess.check_call(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objs]])
    check_no_weak_imports(archive)
    print(f"TegraVideo: {archive} ({len(objs)} objects, with_bpmp={args.with_bpmp}, 0 weak undefined imports PASS)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
