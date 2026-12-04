#!/usr/bin/env python3
"""Smoke tests for the privacy-conscious OpenCore audit report."""
from __future__ import annotations

import plistlib
import subprocess
import sys
import tempfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "rig" / "inspect-opencore.py"


def run(path: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), str(path)],
        check=False,
        capture_output=True,
        text=True,
    )


def main() -> None:
    sample = {
        "NVRAM": {
            "Add": {
                "test-guid": {"boot-args": "-v keepsyms=1"},
                "malformed-guid": {"boot-args": {"private-token": "NESTED-SECRET-MUST-NOT-PRINT"}},
            }
        },
        "PlatformInfo": {
            "Generic": {
                "SystemProductName": "MacPro7,1",
                "SystemSerialNumber": "DO-NOT-PRINT-SERIAL",
                "MLB": "DO-NOT-PRINT-MLB",
                "SystemUUID": "DO-NOT-PRINT-UUID",
                "ROM": bytes.fromhex("001122334455"),
            },
            "SMBIOS": {
                "BoardSerialNumber": "DO-NOT-PRINT-BOARD",
                "ChassisSerialNumber": "DO-NOT-PRINT-CHASSIS",
            },
        },
        "Misc": {
            "Boot": {"ShowPicker": True, "Timeout": 5, "PickerMode": "Builtin"},
            "Security": {"SecureBootModel": "Disabled", "Vault": "Optional", "ScanPolicy": 0},
        },
        "Booter": {"Quirks": {"AvoidRuntimeDefrag": True, "DevirtualiseMmio": False}},
        "ACPI": {
            "Add": [{"Path": "SSDT-EC.aml", "Enabled": True}],
            "Patch": [{
                "Comment": "PCI patch",
                "TableSignature": "DSDT",
                "Find": bytes.fromhex("aabb"),
                "Replace": bytes.fromhex("ccdd"),
            }],
        },
        "Kernel": {
            "Patch": [{"Comment": "IOPCI patch", "Enabled": True, "Identifier": "com.apple.iokit.IOPCIFamily"}],
            "Add": [{"BundlePath": "Lilu.kext", "Enabled": True}],
            "Quirks": {"DisableIoMapper": True},
        },
        "UEFI": {
            "ConnectDrivers": True,
            "Drivers": [{"Path": "OpenRuntime.efi", "Enabled": True, "LoadEarly": True, "Arguments": "DO-NOT-PRINT-DRIVER-ARGS"}],
            "Quirks": {"IgnoreInvalidFlexRatio": True, "ReleaseUsbOwnership": True},
            "APFS": {"EnableJumpstart": True},
        },
        "DeviceProperties": {"Add": {"PciRoot(0x0)/Pci(0x1,0x0)": {"AAPL,slot-name": "Slot-1"}}},
    }

    with tempfile.TemporaryDirectory() as temp:
        config = Path(temp) / "config.plist"
        config.write_bytes(plistlib.dumps(sample))
        result = run(config)
        assert result.returncode == 0, result.stderr
        output = result.stdout
        for expected in (
            "-v keepsyms=1",
            "MacPro7,1",
            "SSDT-EC.aml",
            "PCI patch",
            "aabb",
            "ccdd",
            "Lilu.kext",
            "DisableIoMapper",
            "Booter.Quirks.AvoidRuntimeDefrag",
            "Booter.Quirks.DevirtualiseMmio",
            "Misc.Boot.ShowPicker",
            "Misc.Boot.Timeout",
            "OpenRuntime.efi",
            "LoadEarly=true",
            "UEFI.Quirks.ReleaseUsbOwnership",
            "AAPL,slot-name",
        ):
            assert expected in output, f"missing expected output: {expected}"
        for secret in (
            "DO-NOT-PRINT-SERIAL",
            "DO-NOT-PRINT-MLB",
            "DO-NOT-PRINT-UUID",
            "DO-NOT-PRINT-BOARD",
            "DO-NOT-PRINT-CHASSIS",
            "001122334455",
            "NESTED-SECRET-MUST-NOT-PRINT",
            "DO-NOT-PRINT-DRIVER-ARGS",
        ):
            assert secret not in output, f"identity leaked: {secret}"

        malformed = Path(temp) / "malformed.plist"
        malformed.write_bytes(plistlib.dumps({
            "NVRAM": [],
            "PlatformInfo": "invalid",
            "ACPI": [],
            "Kernel": {"Patch": "invalid", "Add": 17, "Quirks": "invalid"},
            "UEFI": "invalid",
            "DeviceProperties": [],
        }))
        malformed_result = run(malformed)
        assert malformed_result.returncode == 0, malformed_result.stderr
        assert "invalid (expected an array)" in malformed_result.stdout
        assert "0 device paths" in malformed_result.stdout

        non_dictionary = Path(temp) / "not-a-dictionary.plist"
        non_dictionary.write_bytes(plistlib.dumps(["not", "a", "dict"]))
        rejected = run(non_dictionary)
        assert rejected.returncode == 2
        assert "expected plist root dictionary" in rejected.stderr

    print("OpenCore audit: boot-path metadata retained; SMBIOS identity omitted; malformed sections handled")


if __name__ == "__main__":
    main()
