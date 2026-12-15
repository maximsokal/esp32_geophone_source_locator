"""Resolve isolated ESP-IDF build profiles and write profile build evidence."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
from pathlib import Path
from typing import Iterable


OPTIMIZATION_KEYS = (
    "CONFIG_COMPILER_OPTIMIZATION_DEBUG",
    "CONFIG_COMPILER_OPTIMIZATION_PERF",
)
PROFILE_KEYS = {
    "debug": "CONFIG_COMPILER_OPTIMIZATION_DEBUG",
    "performance": "CONFIG_COMPILER_OPTIMIZATION_PERF",
}
PROFILE_DEFAULTS = {
    "pb2-split": ("sdkconfig.pb2-split.defaults",),
    "pb2-split-bench": ("sdkconfig.pb2-split.defaults", "sdkconfig.pb2-split-bench.defaults"),
    "emulator": ("sdkconfig.emulator.defaults",),
    "emulator-wdt": (
        "sdkconfig.emulator.defaults",
        "sdkconfig.emulator-wdt.defaults",
    ),
    "emulator-rec": (
        "sdkconfig.emulator.defaults",
        "sdkconfig.emulator-rec.defaults",
    ),
}
PROFILE_NAMES = tuple(PROFILE_KEYS) + tuple(PROFILE_DEFAULTS)
PB2_SPLIT_SETTINGS = {
    "CONFIG_APP_SPLIT_SENSOR_I2C": True,
    "CONFIG_APP_SENSOR_I2C_SPEED_HZ": "100000",
    "CONFIG_PB2_UART_BRIDGE_ENABLE": True,
    "CONFIG_PB2_BRIDGE_USB_SERIAL_JTAG": True,
    "CONFIG_PB2_ADC_OWNER_BEAGLE": True,
    "CONFIG_PB2_REMOTE_STORAGE": True,
    "CONFIG_ESP_CONSOLE_UART_DEFAULT": True,
    "CONFIG_ESP_CONSOLE_SECONDARY_NONE": True,
}
EMULATOR_SETTINGS = {
    "CONFIG_APP_DISPLAY_ENABLED": False,
    "CONFIG_APP_KEYPAD_ENABLED": False,
    "CONFIG_SEISMIC_SOURCE_TEST": True,
}
EMULATOR_WDT_SETTINGS = {
    **EMULATOR_SETTINGS,
    "CONFIG_APP_TEST_WDT_TRIGGER": True,
    "CONFIG_APP_TEST_WDT_DELAY_S": "25",
}
EMULATOR_REC_SETTINGS = {
    **EMULATOR_SETTINGS,
    "CONFIG_APP_TEST_RECORDING_SCENARIO": True,
}
_ASSIGNMENT = re.compile(r"^CONFIG_([A-Z0-9_]+)=(.*)$")
_UNSET = re.compile(r"^#\s+CONFIG_([A-Z0-9_]+)\s+is not set$")
_CMAKE_DEFAULTS = re.compile(
    r"set\(\s*SDKCONFIG_DEFAULTS\s+\"([^\"]+)\"\s*\)", re.DOTALL
)
_CONDITIONAL_DEFAULTS = (
    ("GEOLOCATOR_INSIGHTS_PROFILE", "sdkconfig.insights.defaults"),
    ("GEOLOCATOR_KEYPAD_TIMING_PROFILE", "sdkconfig.keypad-timing.defaults"),
    ("GEOLOCATOR_EMULATOR_PROFILE", "sdkconfig.emulator.defaults"),
    ("GEOLOCATOR_EMULATOR_WDT_PROFILE", "sdkconfig.emulator.defaults"),
    ("GEOLOCATOR_EMULATOR_WDT_PROFILE", "sdkconfig.emulator-wdt.defaults"),
    ("GEOLOCATOR_EMULATOR_REC_PROFILE", "sdkconfig.emulator.defaults"),
    ("GEOLOCATOR_EMULATOR_REC_PROFILE", "sdkconfig.emulator-rec.defaults"),
)


def _parse_value(value: str) -> object:
    if value == "y":
        return True
    if value == "n":
        return False
    return value


def parse_config_fragments(paths: Iterable[Path]) -> dict[str, object]:
    values: dict[str, object] = {}
    for path in paths:
        try:
            lines = path.read_text(encoding="utf-8").splitlines()
        except OSError as error:
            raise ValueError(f"configuration fragment is unavailable: {path}") from error
        for line in lines:
            unset = _UNSET.match(line.strip())
            if unset:
                values["CONFIG_" + unset.group(1)] = False
                continue
            assignment = _ASSIGNMENT.match(line.strip())
            if assignment:
                values["CONFIG_" + assignment.group(1)] = _parse_value(
                    assignment.group(2)
                )
    return values


def _split_defaults(value: str | Iterable[str | Path] | None) -> list[str | Path]:
    if value is None:
        return []
    if isinstance(value, str):
        return [entry for entry in value.split(";") if entry]
    return list(value)


def _cmake_default_paths(root: Path) -> list[Path]:
    cmake_lists = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    match = _CMAKE_DEFAULTS.search(cmake_lists)
    names = match.group(1).split(";") if match else ["sdkconfig.defaults"]
    for variable, fragment in _CONDITIONAL_DEFAULTS:
        if os.environ.get(variable) == "1":
            names.append(fragment)
    paths = [(root / name).resolve() for name in names]
    return list(dict.fromkeys(paths))


def resolve_profile(
    profile: str,
    project_root: str | Path,
    *,
    inherited_defaults: str | Iterable[str | Path] | None = None,
    profile_defaults: str | Path | None = None,
) -> dict[str, object]:
    """Return deterministic config/build paths after validating a profile."""

    profile = profile.lower()
    if profile not in PROFILE_NAMES:
        raise ValueError(f"unsupported ESP-IDF build profile: {profile}")

    root = Path(project_root).resolve()
    project_defaults = _cmake_default_paths(root)
    inherited = [
        (Path(path) if Path(path).is_absolute() else root / Path(path)).resolve()
        for path in _split_defaults(inherited_defaults)
    ]
    if profile_defaults is None:
        default_names = PROFILE_DEFAULTS.get(
            profile,
            (f"sdkconfig.profile-{profile}.defaults",),
        )
        profile_paths = []
        repository_root = Path(__file__).resolve().parent.parent
        for default_name in default_names:
            profile_path = root / default_name
            if not profile_path.exists():
                profile_path = repository_root / default_name
            profile_paths.append(profile_path.resolve())
    else:
        profile_path = Path(profile_defaults)
        if not profile_path.is_absolute():
            profile_path = root / profile_path
        profile_paths = [profile_path.resolve()]
    resolved_defaults = project_defaults + [
        path
        for path in inherited
        if path not in project_defaults and path not in profile_paths
    ]
    resolved_defaults.extend(
        path for path in profile_paths if path not in resolved_defaults
    )

    values = parse_config_fragments(resolved_defaults)
    if profile in PROFILE_KEYS:
        selected = PROFILE_KEYS[profile]
        other = next(key for key in OPTIMIZATION_KEYS if key != selected)
        if values.get(selected) is not True or values.get(other) is not False:
            raise ValueError(
                f"resolved defaults do not resolve to {profile}: "
                f"{selected}={values.get(selected)!r}, {other}={values.get(other)!r}"
            )
        optimization = selected.removeprefix("CONFIG_COMPILER_OPTIMIZATION_").lower()
        settings = {key: values.get(key) for key in OPTIMIZATION_KEYS}
        build_dir = (root / f"build-profile-{profile}").resolve()
    else:
        expected_settings = {
            "pb2-split": {**PB2_SPLIT_SETTINGS, "CONFIG_APP_PB2_BENCH_WITHOUT_BOARD": False},
            "pb2-split-bench": {**PB2_SPLIT_SETTINGS, "CONFIG_APP_PB2_BENCH_WITHOUT_BOARD": True},
            "emulator-wdt": EMULATOR_WDT_SETTINGS,
            "emulator-rec": EMULATOR_REC_SETTINGS,
        }.get(profile, EMULATOR_SETTINGS)
        mismatches = {
            key: values.get(key)
            for key, expected in expected_settings.items()
            if values.get(key) != expected
        }
        if mismatches:
            raise ValueError(f"resolved defaults do not resolve to {profile}: {mismatches}")
        optimization = None
        settings = dict(expected_settings)
        build_dir = (root / ".test-build" / f"idf-{profile}").resolve()

    standard_build = (root / "build").resolve()
    if build_dir == standard_build or standard_build in build_dir.parents:
        raise ValueError("profile build directory must stay outside build/")
    return {
        "project_root": str(root),
        "profile": profile,
        "optimization": optimization,
        "settings": settings,
        "sdkconfig_defaults": [str(path) for path in resolved_defaults],
        "cmake_profile_defaults": [
            str(path) for path in resolved_defaults[len(project_defaults) :]
        ],
        "build_dir": str(build_dir),
        "sdkconfig": str(build_dir / "sdkconfig"),
        "cmake_include": str(build_dir / "profile-sdkconfig-defaults.cmake"),
        "evidence_json": str(build_dir / f"build-evidence.{profile}.json"),
        "size_report": str(build_dir / "idf-size.txt"),
        "size_components_report": str(build_dir / "idf-size-components.txt"),
    }


def _cmake_literal(value: str) -> str:
    equals = "="
    while f"]{equals}]" in value:
        equals += "="
    return f"[{equals}[{value}]{equals}]"


def write_profile_cmake_include(resolved: dict[str, object]) -> Path:
    """Append profile inputs after the project's existing defaults list."""

    root = Path(str(resolved["project_root"]))
    include_path = Path(str(resolved["cmake_include"]))
    lines = [
        "# Generated by tools/idf_profile.py; do not edit.",
        f"if(CMAKE_SOURCE_DIR STREQUAL {_cmake_literal(root.as_posix())})",
    ]
    for default_path in resolved["cmake_profile_defaults"]:
        cmake_path = str(default_path).replace("\\", "/")
        lines.append(
            f"    list(APPEND SDKCONFIG_DEFAULTS {_cmake_literal(cmake_path)})"
        )
    lines.extend(("endif()", ""))
    include_path.parent.mkdir(parents=True, exist_ok=True)
    include_path.write_text("\n".join(lines), encoding="utf-8")
    return include_path


def _find_firmware(build_dir: Path) -> Path:
    excluded = {"bootloader.bin", "partition-table.bin", "ota_data_initial.bin"}
    candidates = sorted(
        path
        for path in build_dir.glob("*.bin")
        if path.name.lower() not in excluded
    )
    if len(candidates) != 1:
        names = ", ".join(path.name for path in candidates) or "none"
        raise ValueError(
            f"expected one application firmware .bin in {build_dir}, found: {names}"
        )
    return candidates[0]


def split_inputs(resolved: dict[str, object]) -> str:
    """Hash actual working files, independent of Git index, HEAD and timestamps."""
    root = Path(str(resolved["project_root"]))
    files = {Path(name) for name in resolved["sdkconfig_defaults"]}
    files.update(root / name for name in (
        "CMakeLists.txt", "partitions.csv", "dependencies.lock", "version.txt",
        "tools/run_idf.ps1", "tools/idf_profile.py", "webui/index.html",
        "webui/package.json", "webui/package-lock.json", "webui/tsconfig.json",
        "webui/vite.config.ts",
    ))
    for folder in ("main", "components", "managed_components", "nRF54L15/include",
                   "webui/src", "webui/public", "webui/scripts", "webui/stress"):
        for parent, dirs, names in os.walk(root / folder, onerror=_raise_walk_error):
            if Path(parent) == root / "components/web_server":
                dirs[:] = [d for d in dirs if d != "generated_webui_chunks"]
                names = [n for n in names if not n.startswith("generated_webui_")]
            files.update(Path(parent) / n for n in names)
    # Only the nRF translation units included by ESP-IDF are shared.
    for cmake in (root / "components").glob("*/CMakeLists.txt"):
        for name in re.findall(r'\$\{NRF\w*\}/src/([\w.]+)', cmake.read_text(encoding="utf-8")):
            files.add(root / "nRF54L15/src" / name)
    options = {k: v for k, v in os.environ.items() if k.startswith("GEOLOCATOR_")}
    digest = hashlib.sha256(json.dumps(
        [resolved["profile"], resolved["sdkconfig_defaults"], options], sort_keys=True
    ).encode())
    for path in sorted(files):
        digest.update(str(path).encode() + b"\0")
        digest.update(hashlib.sha256(path.read_bytes()).digest() if path.is_file() else bytes(32))
    return digest.hexdigest()


def _raise_walk_error(error: OSError) -> None:
    if not isinstance(error, FileNotFoundError):
        raise error


def write_build_evidence(
    profile: str,
    project_root: str | Path,
    firmware: str | Path | None = None,
    expected_inputs: str | None = None,
    *,
    inherited_defaults: str | Iterable[str | Path] | None = None,
) -> Path:
    resolved = resolve_profile(
        profile, project_root, inherited_defaults=inherited_defaults
    )
    build_dir = Path(str(resolved["build_dir"]))
    firmware_path = _find_firmware(build_dir) if firmware is None else Path(firmware)
    if not firmware_path.is_absolute():
        firmware_path = Path(project_root).resolve() / firmware_path
    firmware_path = firmware_path.resolve()
    if not firmware_path.is_file() or build_dir not in firmware_path.parents:
        raise ValueError(f"firmware must be a file inside the profile build: {firmware_path}")

    digest = hashlib.sha256(firmware_path.read_bytes()).hexdigest()
    evidence_path = Path(str(resolved["evidence_json"]))
    evidence = {
        "profile": resolved["profile"],
        "build_dir": str(build_dir),
        "sdkconfig": resolved["sdkconfig"],
        "sdkconfig_defaults": resolved["sdkconfig_defaults"],
        "firmware": firmware_path.name,
        "firmware_sha256": digest,
    }
    if profile in ("pb2-split", "pb2-split-bench"):
        if profile == "pb2-split":
            current = split_inputs(resolved)
            if expected_inputs and current != expected_inputs:
                raise ValueError("ESP inputs changed during build, run build again before flashing")
            evidence["inputs_sha256"] = current
        evidence.update(_split_artifact_identity(build_dir, firmware_path, profile == "pb2-split-bench"))
    evidence_path.parent.mkdir(parents=True, exist_ok=True)
    evidence_path.write_text(
        json.dumps(evidence, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return evidence_path


def _split_artifact_identity(build_dir: Path, firmware: Path, bench: bool = False) -> dict[str, str | dict[str, str]]:
    config = build_dir / "sdkconfig"
    values = parse_config_fragments((config,))
    if any(values.get(key) != value for key, value in PB2_SPLIT_SETTINGS.items()):
        raise ValueError("compiled configuration does not match the PB2 split harness")
    if values.get("CONFIG_APP_PB2_BENCH_WITHOUT_BOARD", False) != bench:
        raise ValueError("compiled shutdown policy does not match the selected PB2 profile")
    if values.get("CONFIG_PB2_DEBUG_BRIDGE", False):
        raise ValueError("the split image must use the PB2 USB profile")
    flash_json_bytes = (build_dir / "flasher_args.json").read_bytes()
    flash = json.loads(flash_json_bytes)
    expected_files = flash.get("flash_files", {})
    offset = flash.get("app", {}).get("offset")
    relative_app = flash.get("app", {}).get("file")
    if relative_app != firmware.name or expected_files.get(offset) != relative_app:
        raise ValueError("flash configuration does not reference the verified application")
    flash_args_bytes = (build_dir / "flash_args").read_bytes()
    entries = [line.split() for line in flash_args_bytes.decode("utf-8").splitlines()[1:] if line.strip()]
    if any(len(entry) != 2 for entry in entries):
        raise ValueError("flash arguments must provide one file per offset")
    flash_files = dict(entries)
    if len(flash_files) != len(entries) or flash_files != expected_files:
        raise ValueError("flash arguments do not reference the verified write set")
    payloads = {}
    for offset, relative in flash_files.items():
        path = (build_dir / relative).resolve()
        if not path.is_relative_to(build_dir) or not path.is_file():
            raise ValueError(f"invalid flash payload at {offset}: {relative}")
        payloads[offset] = hashlib.sha256(path.read_bytes()).hexdigest()
    return {
        "hardware_revision": "pb2-split",
        "elf_sha256": hashlib.sha256(firmware.with_suffix(".elf").read_bytes()).hexdigest(),
        "sdkconfig_sha256": hashlib.sha256(config.read_bytes()).hexdigest(),
        "flash_args_sha256": hashlib.sha256(flash_args_bytes).hexdigest(),
        "flasher_args_sha256": hashlib.sha256(flash_json_bytes).hexdigest(),
        "flash_payloads_sha256": payloads,
    }


def verify_split_flash(project_root: str | Path, profile: str = "pb2-split", *,
                       check_inputs: bool = False, inherited_defaults: str | None = None) -> None:
    resolved = resolve_profile(profile, project_root, inherited_defaults=inherited_defaults)
    build_dir = Path(str(resolved["build_dir"]))
    evidence = json.loads(Path(str(resolved["evidence_json"])).read_text(encoding="utf-8"))
    firmware = _find_firmware(build_dir)
    actual = _split_artifact_identity(build_dir, firmware, profile == "pb2-split-bench")
    actual.update(profile=profile, firmware=firmware.name,
                  firmware_sha256=hashlib.sha256(firmware.read_bytes()).hexdigest())
    if check_inputs:
        actual["inputs_sha256"] = split_inputs(resolved)
    if any(evidence.get(key) != value for key, value in actual.items()):
        raise ValueError("PB2 split build evidence is missing, out of date or belongs to another image")


def _cli() -> int:
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("resolve")
    commands.add_parser("prepare-cmake")
    record_parser = commands.add_parser("record-evidence")
    commands.add_parser("inputs")
    commands.add_parser("verify-flash").add_argument("--check-inputs", action="store_true")
    record_parser.add_argument("--expected-inputs")
    for command in commands.choices.values():
        command.add_argument("--profile", choices=PROFILE_NAMES, required=True)
        command.add_argument("--project", type=Path, required=True)
        command.add_argument("--inherited-defaults")
    record_parser.add_argument("--firmware", type=Path)
    args = parser.parse_args()

    try:
        if args.command in {"resolve", "prepare-cmake", "inputs"}:
            result = resolve_profile(
                args.profile,
                args.project,
                inherited_defaults=args.inherited_defaults,
            )
            if args.command == "inputs":
                print(split_inputs(result))
            elif args.command == "prepare-cmake":
                print(write_profile_cmake_include(result))
            else:
                print(json.dumps(result, sort_keys=True))
        elif args.command == "verify-flash":
            if args.profile not in ("pb2-split", "pb2-split-bench"):
                raise ValueError("flash verification requires the PB2 split profile")
            verify_split_flash(args.project, args.profile, check_inputs=args.check_inputs,
                               inherited_defaults=args.inherited_defaults)
        else:
            path = write_build_evidence(
                args.profile,
                args.project,
                args.firmware,
                expected_inputs=args.expected_inputs,
                inherited_defaults=args.inherited_defaults,
            )
            print(path)
    except (OSError, ValueError) as error:
        print(str(error), file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(_cli())
