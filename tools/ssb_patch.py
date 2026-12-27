#!/usr/bin/env python3
"""Convert an SSB patch for Si4735-D60/Si4732-A10 to ssb_patch.bin.

Usage: ssb_patch.py <patch_full.h | patch_init.h | patch_ssb_compressed.h> [ssb_patch.bin]

The input files come with the SI4735 Arduino library, but the patch itself is not
covered by its license, so it is not a part of this project.
"""
import re
import sys


def read_arrays(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    arrays = {}
    for name, body in re.findall(r"(\w+)\s*\[\s*\]\s*(?:PROGMEM\s*)?=\s*\{(.*?)\}", text, flags=re.S):
        arrays[name] = [int(value, 0) for value in re.findall(r"0[xX][0-9a-fA-F]+|\d+", body)]
    return arrays


def convert(text):
    arrays = read_arrays(text)
    data = arrays.get("ssb_patch_content")
    if not data:
        raise ValueError("there is no ssb_patch_content in this file")
    if any(value > 0xFF for value in data):
        raise ValueError("wrong value in ssb_patch_content")

    commands = arrays.get("cmd_0x15")
    if commands is not None:            # compressed: the first byte of each line is missing
        if len(data) % 7:
            raise ValueError("wrong length of ssb_patch_content")
        lines = [[0x15 if i // 7 in commands else 0x16] + data[i:i + 7] for i in range(0, len(data), 7)]
        data = [value for line in lines for value in line]

    if len(data) % 8 or any(value not in (0x15, 0x16) for value in data[::8]):
        raise ValueError("this is not a valid patch")
    return bytes(data)


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    output = sys.argv[2] if len(sys.argv) == 3 else "ssb_patch.bin"
    try:
        with open(sys.argv[1], encoding="utf-8", errors="replace") as file:
            data = convert(file.read())
        with open(output, "wb") as file:
            file.write(data)
    except (OSError, ValueError) as error:
        sys.exit(f"Error: {error}")
    print(f"{output}: {len(data)} bytes, {len(data) // 8} commands")


if __name__ == "__main__":
    main()
