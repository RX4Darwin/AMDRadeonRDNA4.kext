#!/usr/bin/env python3
"""Print a privacy-conscious OpenCore boot-path audit from config.plist."""
from __future__ import annotations

import argparse
import plistlib
import sys
from pathlib import Path
from typing import Any


def mapping(value: Any) -> dict:
    """Return a plist dictionary or an empty mapping for malformed sections."""
    return value if isinstance(value, dict) else {}


def text(value: Any) -> str:
    """Format scalar plist metadata; never dump arbitrary nested values into the report."""
    if isinstance(value, bytes):
        return value.hex()
    if isinstance(value, bool):
        return "true" if value else "false"
    if value is None:
        return "(unset)"
    if isinstance(value, (str, int, float)):
        return str(value)
    return f"<{type(value).__name__} omitted>"


def section(title: str) -> None:
    print(f"\n## {title}\n")


def list_section(title: str, value: Any) -> list:
    if not isinstance(value, list):
        print(f"- {title}: invalid (expected an array)")
        return []
    print(f"- {title}: {len(value)} entries")
    return value


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Summarise OpenCore boot-relevant settings without printing SMBIOS identity."
    )
    parser.add_argument("config", type=Path, help="OpenCore config.plist (prefer a redacted copy)")
    args = parser.parse_args()

    try:
        with args.config.expanduser().open("rb") as stream:
            cfg = plistlib.load(stream)
    except (OSError, plistlib.InvalidFileException, ValueError) as exc:
        print(f"error: could not read plist: {exc}", file=sys.stderr)
        return 2
    if not isinstance(cfg, dict):
        print("error: expected plist root dictionary", file=sys.stderr)
        return 2

    print("# OpenCore boot-path audit")
    print("\nGenerated from the supplied config. SMBIOS serial, MLB, board/chassis serial, UUID and ROM values are intentionally omitted.")

    misc = mapping(cfg.get("Misc"))
    section("Boot arguments and platform")
    boot = mapping(misc.get("Boot"))
    for key in ("ShowPicker", "PickerMode", "Timeout", "HideAuxiliary", "PollAppleHotKeys", "LauncherOption"):
        if key in boot:
            print(f"- Misc.Boot.{key}: {text(boot[key])}")

    nvram = mapping(mapping(cfg.get("NVRAM")).get("Add"))
    for guid, values in nvram.items():
        values = mapping(values)
        if "boot-args" in values:
            print(f"- NVRAM GUID {guid}: boot-args = `{text(values['boot-args'])}`")

    generic = mapping(mapping(cfg.get("PlatformInfo")).get("Generic"))
    for key in ("SystemProductName", "SpoofVendor", "AdviseWindows", "ProcessorType"):
        if key in generic:
            print(f"- PlatformInfo.Generic.{key}: {text(generic[key])}")

    security = mapping(misc.get("Security"))
    for key in ("SecureBootModel", "Vault", "ScanPolicy", "DmgLoading", "AllowSetDefault", "ExposeSensitiveData"):
        if key in security:
            print(f"- Misc.Security.{key}: {text(security[key])}")

    section("ACPI")
    acpi = mapping(cfg.get("ACPI"))
    for group in ("Add", "Delete", "Patch"):
        entries = list_section(f"ACPI.{group}", acpi.get(group, []))
        for i, entry in enumerate(entries):
            if not isinstance(entry, dict):
                continue
            name = entry.get("Path") or entry.get("Comment") or entry.get("TableSignature") or "(unnamed)"
            enabled = entry.get("Enabled", "(missing)")
            print(f"  - [{i}] {text(name)} | Enabled={text(enabled)}")
            if group == "Patch":
                for key in ("TableSignature", "OemTableId", "Find", "Replace", "Mask", "ReplaceMask", "Count", "Skip", "Base", "Limit"):
                    if key in entry:
                        value = entry[key]
                        detail = text(value)
                        length = f" (length={len(value)})" if isinstance(value, (bytes, bytearray)) else ""
                        print(f"    - {key}: {detail}{length}")

    booter = mapping(cfg.get("Booter"))
    section("Booter quirks")
    for key, value in sorted(mapping(booter.get("Quirks")).items()):
        print(f"- Booter.Quirks.{key}: {text(value)}")

    kernel = mapping(cfg.get("Kernel"))
    section("Kernel patches")
    patches = kernel.get("Patch", [])
    if not isinstance(patches, list):
        print("- Kernel.Patch: invalid (expected an array)")
    else:
        print(f"- Kernel.Patch: {len(patches)} entries")
        for i, patch in enumerate(patches):
            if not isinstance(patch, dict):
                continue
            print(f"- [{i}] {text(patch.get('Comment', '(no comment)'))}")
            for key in ("Enabled", "Identifier", "Arch", "MinKernel", "MaxKernel", "Count", "Skip", "ReplaceMask"):
                if key in patch:
                    print(f"  - {key}: {text(patch[key])}")
            for key in ("Find", "Replace", "Mask"):
                if key in patch:
                    value = patch[key]
                    length = len(value) if hasattr(value, "__len__") else "n/a"
                    print(f"  - {key}: {text(value)} (length={length})")

    section("Kernel kext entries")
    additions = kernel.get("Add", [])
    if not isinstance(additions, list):
        print("- Kernel.Add: invalid (expected an array)")
    else:
        print(f"- Kernel.Add: {len(additions)} entries")
        for i, entry in enumerate(additions):
            if not isinstance(entry, dict):
                continue
            print(f"- [{i}] {text(entry.get('BundlePath', '(no BundlePath)'))} | Enabled={text(entry.get('Enabled', '(missing)'))} | MinKernel={text(entry.get('MinKernel', ''))} | MaxKernel={text(entry.get('MaxKernel', ''))}")

    section("Kernel quirks")
    quirks = mapping(kernel.get("Quirks"))
    for key in sorted(quirks):
        print(f"- {key}: {text(quirks[key])}")

    section("UEFI drivers and settings")
    uefi = mapping(cfg.get("UEFI"))
    if "ConnectDrivers" in uefi:
        print(f"- UEFI.ConnectDrivers: {text(uefi['ConnectDrivers'])}")
    drivers = list_section("UEFI.Drivers", uefi.get("Drivers", []))
    for index, driver in enumerate(drivers):
        if isinstance(driver, dict):
            print(
                f"- UEFI.Drivers[{index}]: {text(driver.get('Path', '(no path)'))} | "
                f"Enabled={text(driver.get('Enabled', '(missing)'))} | "
                f"LoadEarly={text(driver.get('LoadEarly', '(missing)'))}"
            )

    for group in ("Quirks", "APFS"):
        values = mapping(uefi.get(group))
        for key in sorted(values):
            print(f"- UEFI.{group}.{key}: {text(values[key])}")
    print("- Above-4G Decoding and Resizable BAR firmware toggles are motherboard BIOS settings, not OpenCore plist keys.")

    section("Device properties")
    props = mapping(mapping(cfg.get("DeviceProperties")).get("Add"))
    print(f"- DeviceProperties.Add: {len(props)} device paths")
    for path, values in props.items():
        names = sorted(str(name) for name in values) if isinstance(values, dict) else []
        print(f"- {path}: {', '.join(names) if names else '(no property names)'}")

    print("\n---\nThis is a structural summary, not an OpenCore validation result. Validate separately with the matching ocvalidate version.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
