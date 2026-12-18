# iPhone 5 iOS 6.1.4 known issues

This page tracks open issues in the in-progress iPhone5,2 (n42ap) iOS 6.1.4
support. These issues have not been shown to affect configurations supported
upstream.

## CDMA re-entrant I/O and guest kernel panic after ringtone and volume changes

**Status:** Open; observed once on 2026-12-18 and not reproduced afterwards.

After changing the phone ringtone in Settings > Sounds > Ringtone and then using
the volume buttons, the guest kernel panicked and the USB connection was lost.
Repeating similar ringtone and volume operations did not reproduce the failure,
so this sequence is context rather than a reliable reproduction.

The engine blocked a re-entrant access to the CDMA memory region at `0x1C014`:

```text
LightTouch: warning: Blocked re-entrant IO on MemoryRegion: s5l8930.cdma at addr: 0x1C014
```

The guest reported an unexpected abort with the same offset in `r1`:

```text
panic(cpu 0 caller 0x8008c748): Unexpected abort exception:
r0: 0xddce4000  r1: 0x0001c014  r2: 0x00000000  r3: 0x0000001b
r4: 0x8092b400  r5: 0x00000014  r6: 0x81ba8580  r7: 0x802d8fb0
r8: 0x81c393c0  r9: 0x80a78965 r10: 0xc0fa29c2 r11: 0x00004000
r12: 0x80088410  sp: 0xc0ed3ddc  lr: 0x80032a07  pc: 0x80889358
cpsr     : 0x400000b2  fsr       : 0x00001008  far      : 0xddd00014  DFSR      : 0x00001008
Debugger message: panic
OS version: 10B350
Kernel version: Darwin Kernel Version 13.0.0: Wed Feb 13 21:40:10 PST 2013; root:xnu-2107.7.55.2.2~1/RELEASE_ARM_S5L8950X
```

At the same time, usbmuxd reported a stalled transfer followed by device removal
and failed re-enumeration:

```text
[14:49:20.703][1] OUT#4543 txn 9282: stalled at offset 0 of 36 after 9282 NAKs
[14:49:20.705][3] Device went away
[14:49:26.659][1] SETUP never accepted (NAK)
```

The USB failure appears to be a consequence of the guest panic. The matching
CDMA offset and abort make the CDMA/audio DMA path the first investigation
candidate. The exact guest function and trigger have not been established or
symbolized yet.

Next steps:

- Symbolize the panic addresses and identify the CDMA access that can re-enter
  the memory-region dispatch.
- Inspect the audio DMA completion and interrupt paths for nested device I/O.
- Look for a reliable reproduction before evaluating a fix.

Observed with Chestnut `1a0d0050`, qemu-ios `b9cb20d`, and guest tools serial 59
on a jailbroken iPhone5,2 running iOS 6.1.4 (10B350). The host was a OnePlus
PLZ110 running Android 17. The original diagnostic archive is named
`Chestnut-logs-20261218-145038.zip`.
