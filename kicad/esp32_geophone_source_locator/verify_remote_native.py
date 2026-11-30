import argparse
import hashlib
import json
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

BOARDS = {
    'main': 'remote_main_gnd_zone_candidate.kicad_pcb',
    'indicator': 'remote_indicator_routing_candidate.kicad_pcb',
}


def partition(maps):
    groups = {}
    for board, refs in maps.items():
        for ref, pins in refs.items():
            for pin, net in pins.items():
                if net and not net.startswith('unconnected-'):
                    groups.setdefault(net, set()).add((board, ref, pin))
    return {frozenset(pins) for pins in groups.values()}


def compare_partition(native, actual):
    if set(native) != set(actual):
        raise ValueError('Board set mismatch')
    for name in native:
        if set(native[name]) != set(actual[name]):
            raise ValueError('Reference set mismatch: ' + name)
        for ref, pins in native[name].items():
            if not set(pins) <= set(actual[name][ref]):
                raise ValueError('Missing physical pad: ' + name + ':' + ref)
    if partition(native) != partition(actual):
        raise ValueError('Native/candidate partition mismatch, including singleton and cross-board nets')


def report_clean(report, kind):
    if kind == 'drc':
        keys = ('violations', 'unconnected_items')
        if any(not isinstance(report.get(k), list) for k in keys):
            raise ValueError('Unrecognized DRC report schema')
        return not any(report[k] for k in keys) and not report.get('schematic_parity')
    sheets = report.get('sheets')
    if not isinstance(sheets, list) or not sheets:
        raise ValueError('Unrecognized ERC report schema')
    if any(not isinstance(s.get('violations'), list) for s in sheets):
        raise ValueError('Unrecognized ERC sheet schema')
    return not any(s['violations'] for s in sheets)


def verify_fill(text, children):
    zones = children(text, 'zone')
    if len(zones) != 2:
        raise ValueError('Expected exactly two GND zones')
    layers = set()
    for zone in zones:
        match = re.search(r'\(layer "(F.Cu|B.Cu)"\)', zone)
        if not match or '(net "REMOTE_GND")' not in zone:
            raise ValueError('Unexpected zone layer or net')
        if not children(zone, 'filled_polygon'):
            raise ValueError('Zone not filled: ' + match.group(1))
        layers.add(match.group(1))
    if layers != {'F.Cu', 'B.Cu'}:
        raise ValueError('Missing ground layer')


def run_gate(root, out, cli):
    if out.exists():
        raise ValueError('Output directory must not exist')
    if out.is_relative_to(root):
        raise ValueError('Output directory must be outside source tree')
    out.mkdir(parents=True)
    state = {'status': 'blocked', 'stages': [], 'stepExports': [], 'assemblyIntegrated': False}

    def save():
        (out / 'gate.json').write_text(json.dumps(state, indent=2) + '\n', encoding='utf-8')

    def command(label, args, work):
        result = subprocess.run([cli, *map(str, args)], cwd=work, capture_output=True, text=True, timeout=600)
        (out / (label + '.log')).write_text(result.stdout + '\n' + result.stderr, encoding='utf-8')
        state['stages'].append({'name': label, 'returncode': result.returncode})
        if result.returncode:
            raise ValueError(label + ' failed: ' + str(result.returncode))
        return result.stdout.strip()

    try:
        version = command('version', ['version'], root)
        if not re.match(r'^10\.', version):
            raise ValueError('KiCad 10 required: ' + version)
        from verify_electrical_pcb import board_inventory, children, SCHEMATIC
        from project_remote_pcb_nets import project
        contract = json.loads((root / 'remote_pcb_partition_contract.json').read_text(encoding='utf-8'))
        baseline = json.loads((root / 'remote_routing_candidate_report.json').read_text(encoding='utf-8'))['boardNetMaps']
        with tempfile.TemporaryDirectory(prefix='remote-native-') as tmp:
            work = Path(tmp) / 'project'
            shutil.copytree(root, work)
            paths = {name: work / filename for name, filename in BOARDS.items()}
            raw = {name: path.read_text(encoding='utf-8') for name, path in paths.items()}
            state['sourceSha256'] = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in paths.items()}
            inv = {name: board_inventory(text) for name, text in raw.items()}
            actual = {}
            for name, refs in inv.items():
                actual[name] = {}
                for ref, pads in refs.items():
                    actual[name][ref] = {}
                    for pin, nets in pads.items():
                        if len(nets) != 1:
                            raise ValueError('Ambiguous pad net: ' + ref + ':' + pin)
                        actual[name][ref][pin] = next(iter(nets))
            compare_partition(baseline, actual)
            xml = out / 'source.xml'
            command('netlist', ['sch', 'export', 'netlist', '--format', 'kicadxml', '-o', xml, work / SCHEMATIC], work)
            compare_partition(project(xml.read_bytes(), contract), actual)
            state['stages'].append({'name': 'partition', 'status': 'pass'})
            erc = out / 'erc.json'
            command('erc', ['sch', 'erc', '--format', 'json', '--severity-all', '--severity-exclusions', '--exit-code-violations', '-o', erc, work / SCHEMATIC], work)
            if not report_clean(json.loads(erc.read_text(encoding='utf-8')), 'erc'):
                raise ValueError('ERC report contains violations')
            for name, path in paths.items():
                drc = out / (name + '_drc.json')
                options = ['--refill-zones', '--save-board'] if name == 'main' else []
                command(name + '_drc', ['pcb', 'drc', *options, '--all-track-errors', '--severity-all', '--severity-exclusions', '--exit-code-violations', '--format', 'json', '-o', drc, path], work)
                if not report_clean(json.loads(drc.read_text(encoding='utf-8')), 'drc'):
                    raise ValueError(name + ' DRC report contains violations')
                if board_inventory(path.read_text(encoding='utf-8')) != inv[name]:
                    raise ValueError('Pad assignment changed during native save: ' + name)
            verify_fill(paths['main'].read_text(encoding='utf-8'), children)
            state['status'] = 'native_electrical_pass_assembly_pending'
            for name, path in paths.items():
                shutil.copy2(path, out / path.name)
            for name, path in paths.items():
                step = out / (name + '_board_only.step')
                command(name + '_step', ['pcb', 'export', 'step', '--board-only', '--user-origin', '50x50mm', '-o', step, path], work)
                if not step.is_file() or not step.read_bytes().startswith(b'ISO-10303-21;'):
                    raise ValueError('Invalid STEP header: ' + name)
                state['stepExports'].append(step.name)
            state['status'] = 'board_step_exported_assembly_pending'
            state['assemblyBlockers'] = ['Review actual thermal spokes, island continuity and stitching vias', 'Resolve missing connector models and verify STEP transforms against partition contract', 'Native geometric collision review and physical RJ45 verification']
            return 0
    except (OSError, ValueError, subprocess.SubprocessError, ImportError) as exc:
        state['status'] = 'blocked'
        state['reason'] = str(exc)
        return 2
    finally:
        save()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--kicad-cli', default='kicad-cli')
    args = parser.parse_args()
    return run_gate(args.root.resolve(), args.out.resolve(), args.kicad_cli)


if __name__ == '__main__':
    raise SystemExit(main())
