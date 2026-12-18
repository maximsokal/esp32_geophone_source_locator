"""Check the actual N16R8 ELF, including incremental builds with a stale sdkconfig."""
import argparse
from pathlib import Path
import subprocess


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--objdump", default="xtensa-esp32s3-elf-objdump")
    args = parser.parse_args()
    symbols = subprocess.check_output([args.objdump, "-t", str(args.elf)], text=True)
    matches = [row.split() for row in symbols.splitlines() if row.endswith(" s_profile_index")]
    if len(matches) != 1:
        raise SystemExit(f"Expected one object profile index, got {len(matches)}")
    section, size, name = matches[0][-3:]
    print(f"{name}: {int(size, 16)} bytes in {section}")
    if section != ".ext_ram.bss":
        raise SystemExit("Object profiles must leave internal DRAM available for HTTPS")


if __name__ == "__main__":
    main()
