# OpenCore boot-path audit report

`tools/rig/inspect-opencore.py` prints a structural summary of the configuration settings most relevant to early boot and PCI/ACPI investigation.

## Generate a report

Run it on the active config (or a copy of it) and share the report, not the config itself:

```bash
python3 tools/rig/inspect-opencore.py /Volumes/EFI/EFI/OC/config.plist > opencore-audit.txt
```

The report includes boot arguments, selected platform settings, ACPI entries and patch byte patterns, kernel patch metadata, enabled kext entries, kernel quirks, selected UEFI settings, and device-property names.

## Privacy and limitations

The report deliberately omits SMBIOS serial numbers, MLB, board/chassis serials, UUID, and ROM values. It also prints device-property names but not their values.

Boot arguments and patch byte patterns can still reveal machine-specific configuration. Review the report before sharing it, and do not include unrelated personal information.

This is a structural summary, not an OpenCore validation result. Validate the config separately with `ocvalidate` from the matching OpenCore release. A successful report does not prove that the config is valid or that a boot issue has been diagnosed.

## Regression check

Run the report's standalone regression test from the repository root:

```bash
python3 test/test-inspect-opencore.py
```

The test uses temporary plists and checks expected report content as well as omission of SMBIOS identity values.
