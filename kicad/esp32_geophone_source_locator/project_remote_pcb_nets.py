import argparse
import json
import subprocess
import tempfile
from pathlib import Path

from verify_electrical_pcb import netlist_inventory, board_inventory, SCHEMATIC

ROOT = Path(__file__).resolve().parent


def project(xml, contract):
    source = netlist_inventory(xml)
    boards = contract['boards']
    external = set(contract['externalComponents'])
    mounted = set()
    result = {}
    for name, board in boards.items():
        refs = set(board['placement'])
        if mounted & refs:
            raise ValueError('Component assigned to multiple PCBs')
        mounted |= refs
        result[name] = {}
        for ref in sorted(refs):
            if ref not in source:
                raise ValueError('Missing source ref: '+ref)
            result[name][ref] = source[ref]['nets'].copy()
    if mounted & external or len(mounted | external) != 29:
        raise ValueError('REMOTE partition mismatch')
    if not (mounted | external) <= source.keys():
        raise ValueError('Missing source components')
    covered = set()
    for c in contract['connectors']:
        if c['ref'] in result[c['board']]:
            raise ValueError('Duplicate connector reference')
        if len(c['pins']) != c['cols']*c['rows']:
            raise ValueError('Connector size mismatch')
        pins = {}
        for i,p in enumerate(c['pins'],1):
            ref,pin = p['ref'],p['pin']
            net = source[ref]['nets'].get(pin)
            if not net:
                raise ValueError('Unconnected source endpoint: '+ref+':'+pin)
            pins[str(i)] = net
            covered.add((ref,pin))
        result[c['board']][c['ref']] = pins
    for ref in ('U301','U18','U120','GEO1'):
        for pin,net in source[ref]['nets'].items():
            if not net or net.startswith('unconnected-'):
                continue
            if (ref,pin) not in covered:
                raise ValueError('Missing harness endpoint: '+ref+':'+pin)
    if result['main']['JL1'] != result['indicator']['JL2']:
        raise ValueError('Indicator harness mismatch')
    if len(set(result['main']['JL1'].values())) != 5:
        raise ValueError('Indicator harness must contain five distinct nets')
    for r,d,i in zip(('R9','R10','R11','R12'),('D2','D3','D4','D5'),range(1,5)):
        if result['indicator'][r]['1'] != result['indicator'][d]['2']:
            raise ValueError('LED resistor topology mismatch')
        if result['indicator'][r]['2'] != result['indicator']['JL2'][str(i)]:
            raise ValueError('LED signal order mismatch')
        if result['indicator'][d]['1'] != result['indicator']['JL2']['5']:
            raise ValueError('LED ground mismatch')
    for pin,rpin in (('G+','2'),('G-','1')):
        if source['GEO1']['nets'][pin] != source['R14']['nets'][rpin]:
            raise ValueError('Top resistor must be across the geophone')
    return result



def verify_candidate_equivalence(native, candidate):
    for name, board in native.items():
        actual = candidate[name]
        if set(board) != set(actual):
            raise ValueError('Reference set mismatch: '+name)
        def partition(mapping):
            groups = {}
            for ref, pins in mapping.items():
                for pin, net in pins.items():
                    if net and not net.startswith('unconnected-'):
                        groups.setdefault(net,set()).add((ref,pin))
            return {frozenset(v) for v in groups.values() if len(v)>1}
        if partition(board) != partition(actual):
            raise ValueError('Native/provisional connectivity mismatch: '+name)
        for ref,pins in actual.items():
            for pin in pins:
                net = board[ref].get(pin,'')
                if not net or net.startswith('unconnected-'):
                    raise ValueError('Candidate connects absent source pin: '+ref+':'+pin)


def main():
    parser = argparse.ArgumentParser(description='Project native KiCad XML into two REMOTE PCB net maps; no routing.')
    parser.add_argument('--netlist',type=Path)
    parser.add_argument('--kicad-cli',default='kicad-cli')
    args = parser.parse_args()
    contract = json.loads((ROOT/'remote_pcb_partition_contract.json').read_text(encoding='utf-8'))
    with tempfile.TemporaryDirectory() as tmp:
        xml_path = args.netlist or Path(tmp)/'remote.xml'
        if not args.netlist:
            subprocess.run([args.kicad_cli,'sch','export','netlist','--format','kicadxml','-o',str(xml_path),str(ROOT/SCHEMATIC)],check=True)
        result = project(xml_path.read_bytes(),contract)
    for name,board in contract['boards'].items():
        actual = board_inventory((ROOT/board['file']).read_text(encoding='utf-8'))
        if actual.keys() != result[name].keys():
            raise ValueError('Board reference mismatch: '+name)
        for ref,pins in result[name].items():
            if not pins.keys() <= actual[ref].keys():
                raise ValueError('Missing pad: '+ref)
    report = json.loads((ROOT/'remote_routing_candidate_report.json').read_text(encoding='utf-8'))
    verify_candidate_equivalence(result,report['boardNetMaps'])
    for name, file in contract['routingCandidate']['files'].items():
        actual = board_inventory((ROOT/file).read_text(encoding='utf-8'))
        expected = report['boardNetMaps'][name]
        if actual.keys() != expected.keys():
            raise ValueError('Routed reference mismatch: '+name)
        for ref, pads in actual.items():
            for pin,nets in pads.items():
                if nets != {expected[ref].get(pin,'')}:
                    raise ValueError('Routed pad assignment mismatch: '+ref+':'+pin)
    print(json.dumps({'status':'native net projection verified; copper not assigned or routed','boards':result},indent=2))


if __name__ == '__main__':
    main()
