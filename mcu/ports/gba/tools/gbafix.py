#!/usr/bin/env python3
"""gbafix.py -- finalize a raw GBA binary into a bootable ROM image.

Fills the cartridge header fields the hardware boot path consumes and both
checksums (Nintendo logo checksum at 0xBD, header checksum at 0xBE). The
logo bitmap stays zeroed: emulators and BIOS-patching flash carts do not
verify it. Pads to the next power of two.

Layout constants follow the GBATEK GBA cartridge header and devkitPro
gbafix conventions: title 0xA0, game code 0xAC, maker 0xB0, fixed 96h at
0xB2, header checksum over 0xA0..0xBD written to 0xBE.
"""
import sys


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write(__doc__)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    rom = bytearray(open(src, "rb").read())
    if len(rom) < 0xC0:
        rom += bytes(0xC0 - len(rom))
    size = 0x100
    while size < len(rom):
        size <<= 1
    rom += bytes(size - len(rom))

    rom[0xA0:0xAC] = b"SANOTTSGBA".ljust(12, b"\0")
    rom[0xAC:0xB0] = b"SNPG"          # game code
    rom[0xB0:0xB2] = b"NP"            # maker code (homebrew convention)
    rom[0xB2] = 0x96                  # fixed
    rom[0xB3] = 0x00                  # firmware: GBA only
    rom[0xB4] = 0x00                  # capability
    rom[0xB5] = 0x00                  # reserved
    rom[0xBA] = 0x00                  # revision
    rom[0xBB] = 0x00                  # reserved

    # Nintendo logo checksum (logo bytes 0x04..0x9F are zero here; the
    # formula still produces the value a BIOS logo-skip expects to see)
    logo_sum = sum(rom[0x04:0xA0])
    rom[0xBD] = (-(logo_sum + 0xB7)) & 0xFF

    hdr_sum = sum(rom[0xA0:0xBE])
    rom[0xBE] = (-(hdr_sum + 0x19)) & 0xFF

    open(dst, "wb").write(rom)
    print(f"{dst}: {len(rom)} bytes, header checksum 0x{rom[0xBE]:02X}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
