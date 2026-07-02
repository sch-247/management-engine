# m — pre-EOP Intel ME disable

A tiny UEFI DXE driver (`m.efi`) that talks to the Intel CSME/ME **before
End-of-POST**, while it still accepts a host disable, and asks it to switch
itself off — plus a Windows tool (`mctl.exe`) to arm/disarm it from the OS.

The ME only honours the disable *before* the firmware sends End-of-POST (EOP).
`m.efi` runs during BDS and sends it from a **ReadyToBoot callback at
`TPL_NOTIFY`**, which UEFI dispatches ahead of the firmware's own EOP handler
(`TPL_CALLBACK`). The command is the same MKHI `fpt -disableme` uses
(group `0xFF`, cmd `0x10`). No firmware reflash — it installs via DriverOrder.

> Research/educational tool for **your own hardware**. Disabling the ME can drop
> audio devices and lengthen the next boot by minutes. Use only where authorised.

Target: Comet Lake / CSME 14.1, HECI1 at PCI `B0:D22:F0`, 64-bit BAR. Secure
Boot off. UEFI boot only (CSM/legacy has no UEFI variables).

## Build

Everything (driver + tool) with one script:

```bat
build.bat
```

It sources VS2026, builds `m.efi` via the edk2 tree, and compiles `mctl.exe`.
Machine-specific paths (edk2 root, VS, NASM) are set at the top of `build.bat` —
edit them if your layout differs. Outputs land next to the sources.

Manual, if you prefer:

```bat
:: driver — from an edk2 workspace with the m/ folder inside it
build -p m/m.dsc -a X64 -t VS2026 -b RELEASE
:: tool — from a VS x64 dev prompt
cl /nologo /W4 mctl.c /link advapi32.lib
```

## Deploy (UEFI shell, `m.efi` on the ESP)

```text
bcfg driver add 0 FS0:\m.efi "m"
reset
```

Remove with `bcfg driver rm 0`.

## Use

`m.efi` never touches the ME on its own — each boot it reads the NVRAM switch
`Ctl` and only disables when it's `1`. Flip it from Windows (**run elevated**):

```text
mctl arm       # Ctl = 1  -> ME disable fires next boot
mctl disarm    # Ctl = 0  -> driver logs pre-EOP proof only, ME left running
mctl status    # show the switch + m.efi's last-boot transcript
```

Reboot to apply. Default (switch unset) is **disarmed** — a freshly installed
driver does nothing until you arm it.

## Verify

- On screen: the driver clears the console at ReadyToBoot and replays its full
  trace, ending in the HFSTS before→after delta (a vanished MEI / changed
  `CurState`/`OpMode` is the real proof, reply or not).
- From the OS: `mctl status` prints the transcript stored in the NVRAM `Log`
  variable. From the UEFI shell: `dmpstore Log`.

## Files

| file        | what                                            |
|-------------|-------------------------------------------------|
| `m.c`       | the driver                                       |
| `m.inf`     | edk2 module (`BASE_NAME = m` → `m.efi`)           |
| `m.dsc`     | edk2 platform for a standalone build             |
| `mctl.c`    | Windows arm/disarm/status tool                   |
| `build.bat` | builds `m.efi` and `mctl.exe`                     |

NVRAM variables (vendor GUID `7f1e2d3c-4b5a-6978-8c9d-0e1f2a3b4c5d`):
`Ctl` = arm switch (1 byte), `Log` = boot transcript.
