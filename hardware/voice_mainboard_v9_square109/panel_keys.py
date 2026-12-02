"""Add the four independent, shell-mounted contacts to the square V9 board."""
import json
import re
import uuid
from pathlib import Path

import pcbnew as p

from modem_vbat import v


FOOTPRINT = 'Connector_JST:JST_SH_BM05B-SRSS-TB_1x05-1MP_P1.00mm_Vertical'
VALUE = 'SH 1.0 5P KEY HARNESS'
SYMBOL = 'Panel_Keys_5p'
# Connector order, net, WROOM module pad, schematic pin end and outward direction.
KEYS = (
    ('KEY_CALL_N', '5', 722.63, 53.34, -1),   # GPIO5, left front key
    ('KEY_SOS_N', '33', 773.43, 71.12, 1),   # GPIO40, centre front key
    ('KEY_END_N', '34', 773.43, 73.66, 1),   # GPIO41, right front key
    ('KEY_CORD_N', '35', 773.43, 76.2, 1),   # GPIO42, pull switch
)
RETIRED_TRACKS = set('''
17cb040d-10c1-42cf-a3ed-318859404813 74aef53f-ea31-4b1b-baf0-257f32c09ad1
9a623af8-2a05-4fc7-8bef-8246462f8269 ea75fe00-bc9c-4349-8d2d-8fe3172567bc
1329fe48-a679-459e-9c0c-44d67ca35739 7585bb2d-c7d9-4d67-87e8-336def010984
ceb34b87-cce6-4c34-8db6-3fe2335c3cbf abbeb642-bd6f-4f41-bb34-d0b4c355c0a5
da500215-e18a-4412-9bdd-c12411922f8b f47b0926-e01f-4ac9-8d86-691b9928897f
'''.split())


def uid(name):
    return str(uuid.uuid5(uuid.NAMESPACE_URL, 'voice-mainboard/v9-panel-keys/' + name))


def branch(name, net, x, y, direction):
    end = x + direction * 5.08
    angle, side = (180, 'right') if direction > 0 else (0, 'left')
    return (f'(wire (pts (xy {x:.2f} {y:.2f}) (xy {end:.2f} {y:.2f})) '
            f'(stroke (width 0) (type default)) (uuid {uid(name + "/wire")}))\n'
            f'(global_label "{net}" (shape input) (at {end:.2f} {y:.2f} {angle}) '
            f'(effects (font (size 1 1)) (justify {side} bottom)) (uuid {uid(name + "/label")}))')


def amend_schematic(schematic, library):
    text = schematic.read_text(encoding='utf-8')
    root = re.search(r'\(uuid ([0-9a-f-]+)\)', text)[1]
    for net, pin, x, y, direction in KEYS:
        pattern = rf'\(no_connect \(at {x:g} {y:g}\) \(uuid [^)]+\)\)'
        text, count = re.subn(pattern, branch('U7/' + pin, net, x, y, direction), text)
        assert count == 1, (net, count)
    text, count = re.subn(r'(\(symbol \(lib_id "VoiceV2:J17"\)[^\n]+\(dnp )no\)', r'\g<1>yes)', text)
    assert count == 1

    names = ('CALL', 'SOS', 'END', 'CORD', 'GND')
    py = (5.08, 2.54, 0, -2.54, -5.08)
    pins = ' '.join(
        f'(pin passive line (at -10.16 {y:.2f} 0) (length 2.54) '
        f'(name "{name}" (effects (font (size 1 1)))) (number "{i}" (effects (font (size 1 1)))))'
        for i, (name, y) in enumerate(zip(names, py), 1))
    definition = f'''(symbol "{SYMBOL}" (pin_names (offset 0.5)) (in_bom yes) (on_board yes)
      (property "Reference" "J" (at 0 9.52 0) (effects (font (size 1.27 1.27))))
      (property "Value" "{VALUE}" (at 0 -9.52 0) (effects (font (size 1 1))))
      (property "Footprint" "{FOOTPRINT}" (at 0 0 0) (effects (font (size 1 1)) hide))
      (symbol "{SYMBOL}_0_1" (rectangle (start -7.62 7.62) (end 7.62 -7.62)
        (stroke (width 0.254) (type default)) (fill (type background))))
      (symbol "{SYMBOL}_1_1" {pins}))'''
    text = text.replace('(lib_symbols', '(lib_symbols\n' + definition.replace(
        f'(symbol "{SYMBOL}"', f'(symbol "VoiceV2:{SYMBOL}"', 1), 1)
    x, y = 1168.40, 558.80
    items = [f'''(symbol (lib_id "VoiceV2:{SYMBOL}") (at {x:.2f} {y:.2f} 0) (unit 1)
        (in_bom yes) (on_board yes) (dnp no) (uuid {uid('J24')})
        (property "Reference" "J24" (at {x:.2f} {y-9.52:.2f} 0) (effects (font (size 1.27 1.27))))
        (property "Value" "{VALUE}" (at {x:.2f} {y+9.52:.2f} 0) (effects (font (size 1 1))))
        (property "Footprint" "{FOOTPRINT}" (at {x:.2f} {y:.2f} 0) (effects (font (size 1 1)) hide))
        {''.join(f'(pin "{i}" (uuid {uid(f"J24/{i}")}))' for i in range(1, 6))}
        (instances (project "{schematic.stem}" (path "/{root}" (reference "J24") (unit 1)))))''']
    for i, (net, dy) in enumerate(zip([q[0] for q in KEYS] + ['GND'], py), 1):
        items.append(branch(f'J24/{i}', net, x - 10.16, y - dy, -1))
    schematic.write_text(text.rstrip()[:-1] + '\n' + '\n'.join(items) + '\n)\n', encoding='utf-8')
    lib = library.read_text(encoding='utf-8').rstrip()
    library.write_text(lib[:-1] + '\n' + definition + '\n)\n', encoding='utf-8')
    return root


def routes():
    return json.loads(Path(__file__).with_name('panel_key_routes.json').read_text(encoding='utf-8'))


def add_to_board(board, schematic, library):
    root = amend_schematic(schematic, library)
    parts = {f.GetReference(): f for f in board.GetFootprints()}
    esp = {d.GetNumber(): d for d in parts['U7'].Pads() if d.GetNumber()}
    for name, pin, *_ in KEYS:
        assert esp[pin].GetNetname().startswith('unconnected-')
        net = p.NETINFO_ITEM(board, name)
        board.Add(net)
        esp[pin].SetNet(net)
    parts['J17'].SetDNP(True)  # Legacy dev-board call/BOOT header only.
    parts['C4'].Reference().SetPosition(v(49, 17.3))

    lib, footprint = FOOTPRINT.split(':')
    relative = Path('share/kicad/footprints') / (lib + '.pretty')
    std = next(parent / relative for parent in Path(p.__file__).resolve().parents
               if (parent / relative).is_dir())
    fp = p.FootprintLoad(str(std), footprint)
    fp.SetFPIDAsString(FOOTPRINT)
    fp.SetReference('J24')
    fp.SetValue(VALUE)
    fp.Value().SetVisible(False)
    fp.SetPosition(v(43, 14.5))
    fp.Reference().SetPosition(v(43, 11.5))
    fp.Reference().SetTextSize(v(.8, .8))
    fp.Reference().SetTextThickness(p.FromMM(.12))
    fp.SetPath(p.KIID_PATH('/' + root + '/' + uid('J24')))
    board.Add(fp)
    names = {str(i): n for i, n in enumerate([q[0] for q in KEYS] + ['GND'], 1)}
    for d in fp.Pads():
        if d.GetNumber() in names:
            d.SetNet(board.FindNet(names[d.GetNumber()]))

    retired = [t for t in board.GetTracks() if t.m_Uuid.AsString() in RETIRED_TRACKS]
    assert len(retired) == len(RETIRED_TRACKS)
    for t in retired:
        board.Remove(t)
        t.thisown = False
    for kind, name, width, a, *rest in routes():
        if kind == 'via':
            item = p.PCB_VIA(board)
            item.SetPosition(v(*rest[0]))
            item.SetDrill(p.FromMM(a))
            item.SetViaType(p.VIATYPE_THROUGH)
            item.SetLayerPair(p.F_Cu, p.B_Cu)
        else:
            start, end = rest
            item = p.PCB_TRACK(board)
            item.SetLayer({'F.Cu': p.F_Cu, 'B.Cu': p.B_Cu}[a])
            item.SetStart(v(*start))
            item.SetEnd(v(*end))
        item.SetWidth(p.FromMM(width))
        item.SetNet(board.FindNet(name))
        board.Add(item)
