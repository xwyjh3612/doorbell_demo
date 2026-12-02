"""Add the ML307C VBAT reservoir to the V9 shell board and schematic."""
import re
import uuid
from pathlib import Path

import pcbnew as p


FOOTPRINT_NAME = 'CP_Elec_6.3x4.5'
FOOTPRINT = 'Capacitor_SMD:' + FOOTPRINT_NAME
SYMBOL = 'VBAT_Storage_220u'
VALUE = '220u 6.3V'
MPN = '6R3AVEA221M0645'
LCSC = 'C176322'
NET = 'MODEM_3V8'
CAPS = {
    'C75': ((60.00, 5.15), (60.00, 10.45)),
    'C76': ((67.25, 8.95), (67.25, 3.65)),
}
MOVED_PARTS = {'C8': ((85.9, 7.6), 90), 'C74': ((74.0, 6.7), 270)}
SILK = {'C74': (74.1, 9.05), 'C11': (65, 16.16), 'C12': (69, 16.16)}
RETIRED_TRACKS = {
    # Old C8 supply stub (including a duplicate segment) and its via.
    '95b88f8c-a00c-4d2d-bd3f-a9b160fc6c59', 'ab44e76c-0df7-4696-97db-b853586effdd',
    '5072b54f-7e39-40b8-b491-6a48cb769644',
    # Old C74 traces and ground stitch under the new C76 positive pad.
    'e8ef8081-6db0-48b3-a368-853159266813', '3ca520fd-e13c-4543-b367-d4020fdce859',
    '502d4639-20f7-47d5-8f71-f1058ae2fdff',
}
VIAS = {
    NET: [(58.35, 8.60), (67.40, 15.475)],
    'SYS_5V': [(82.525, 11.8)],
    'ESP_3V3': [(73.25, 6.524999)],
}
ROUTES = [
    (NET, p.F_Cu, .60, [(60., 7.85), (59.25, 8.6), (58.35, 8.6)]),
    (NET, p.B_Cu, .60, [(58.35, 8.6), (57.675, 8.6), (57.675, 13.374999), (59.5, 15.2)]),
    (NET, p.F_Cu, .60, [(67.25, 11.65), (67.025, 11.874999), (67.025, 15.1), (67.4, 15.475)]),
    (NET, p.B_Cu, .60, [(67.4, 15.475), (66.974999, 15.475), (66.8, 15.3)]),
    ('SYS_5V', p.F_Cu, .80, [(85.9, 11.8), (82.525, 11.8)]),
    ('SYS_5V', p.B_Cu, .80, [(82.525, 11.8), (73.15, 11.8), (70.35, 9.), (69.7, 9.)]),
    # The new via lands on the existing back-side 3.3 V track; no stub.
    ('ESP_3V3', p.F_Cu, .20, [(74., 5.925), (73.4, 6.524999), (73.25, 6.524999)]),
]


def uid(name):
    return str(uuid.uuid5(uuid.NAMESPACE_URL, 'voice-mainboard/v9-vbat/' + name))


def v(x, y):
    return p.VECTOR2I(round(x * p.FromMM(1)), round(y * p.FromMM(1)))


def amend_schematic(schematic, library):
    text = schematic.read_text(encoding='utf-8')
    root = re.search(r'\(uuid ([0-9a-f-]+)\)', text)[1]
    text = text.replace('VOICE INTERCOM - V6 INTEGRATED UPS / ESP32 / ML307C-DL',
                        'VOICE INTERCOM - V9 SQUARE / ESP32 / ML307C-DL', 1)
    definition = f'''(symbol "{SYMBOL}" (pin_names (offset 0) hide) (pin_numbers hide) (in_bom yes) (on_board yes)
      (property "Reference" "C" (at 3.81 2.54 0) (effects (font (size 1.27 1.27)) (justify left)))
      (property "Value" "{VALUE}" (at 3.81 0 0) (effects (font (size 1.27 1.27)) (justify left)))
      (property "Footprint" "{FOOTPRINT}" (at 0 0 0) (effects (font (size 1 1)) hide))
      (symbol "{SYMBOL}_0_1"
        (polyline (pts (xy -2.03 0.76) (xy 2.03 0.76)) (stroke (width 0.254) (type default)) (fill (type none)))
        (polyline (pts (xy -2.03 -0.76) (xy 2.03 -0.76)) (stroke (width 0.254) (type default)) (fill (type none)))
        (polyline (pts (xy -2.54 1.78) (xy -1.02 1.78)) (stroke (width 0.18) (type default)) (fill (type none)))
        (polyline (pts (xy -1.78 1.02) (xy -1.78 2.54)) (stroke (width 0.18) (type default)) (fill (type none))))
      (symbol "{SYMBOL}_1_1"
        (pin passive line (at 0 3.81 270) (length 3.05) (name "+" (effects (font (size 1 1)))) (number "1" (effects (font (size 1 1)))))
        (pin passive line (at 0 -3.81 90) (length 3.05) (name "-" (effects (font (size 1 1)))) (number "2" (effects (font (size 1 1)))))))'''
    embedded = definition.replace(f'(symbol "{SYMBOL}"', f'(symbol "VoiceV2:{SYMBOL}"', 1)
    assert text.count('(lib_symbols') == 1
    text = text.replace('(lib_symbols', '(lib_symbols\n' + embedded, 1)
    items = []
    for ref, x in [('C75', 462.28), ('C76', 492.76)]:
        y = 219.71
        items.append(f'''(symbol (lib_id "VoiceV2:{SYMBOL}") (at {x} {y} 0) (unit 1) (in_bom yes) (on_board yes) (dnp no) (uuid {uid(ref)})
          (property "Reference" "{ref}" (at {x+3.81:.2f} 217.17 0) (effects (font (size 1.27 1.27)) (justify left)))
          (property "Value" "{VALUE}" (at {x+3.81:.2f} {y} 0) (effects (font (size 1.27 1.27)) (justify left)))
          (property "Footprint" "{FOOTPRINT}" (at {x} {y} 0) (effects (font (size 1 1)) hide))
          (property "MPN" "{MPN}" (at {x} {y} 0) (effects (font (size 1 1)) hide))
          (property "LCSC" "{LCSC}" (at {x} {y} 0) (effects (font (size 1 1)) hide))
          (pin "1" (uuid {uid(ref+'/1')})) (pin "2" (uuid {uid(ref+'/2')}))
          (instances (project "{schematic.stem}" (path "/{root}" (reference "{ref}") (unit 1)))))''')
        for pin, sign, net in [(1, -1, NET), (2, 1, 'GND')]:
            pin_y, label_y = f'{y+sign*3.81:.2f}', f'{y+sign*7.62:.2f}'
            items.append(f'(wire (pts (xy {x} {pin_y}) (xy {x} {label_y})) '
                         f'(stroke (width 0) (type default)) (uuid {uid(f"{ref}/wire/{pin}")}))')
            items.append(f'(global_label "{net}" (shape input) (at {x} {label_y} 0) '
                         f'(effects (font (size 1 1)) (justify left bottom)) (uuid {uid(f"{ref}/label/{pin}")}))')
    schematic.write_text(text.rstrip()[:-1] + '\n' + '\n'.join(items) + '\n)\n', encoding='utf-8')
    lib_text = library.read_text(encoding='utf-8').rstrip()
    library.write_text(lib_text[:-1] + '\n' + definition + '\n)\n', encoding='utf-8')
    return root


def add_to_board(board, schematic, library):
    root = amend_schematic(schematic, library)
    footprints = {f.GetReference(): f for f in board.GetFootprints()}
    for ref, (centre, angle) in MOVED_PARTS.items():
        fp = footprints[ref]
        fp.SetPosition(v(*centre))
        fp.SetOrientationDegrees(angle)
    removed = [t for t in board.GetTracks() if t.m_Uuid.AsString() in RETIRED_TRACKS]
    assert len(removed) == len(RETIRED_TRACKS)
    for item in removed:
        board.Remove(item)
        item.thisown = False

    # Use the same KiCad standard land pattern as the A18 board, on the front
    # for single-side assembly. The ground pours form the return.
    relative = Path('share/kicad/footprints/Capacitor_SMD.pretty')
    std = next(parent / relative for parent in Path(p.__file__).resolve().parents
               if (parent / relative).is_dir())
    for ref, (centre, silk) in CAPS.items():
        fp = p.FootprintLoad(str(std), FOOTPRINT_NAME)
        fp.SetFPIDAsString(FOOTPRINT)
        fp.SetReference(ref)
        fp.SetValue(VALUE)
        fp.Value().SetVisible(False)
        fp.SetPath(p.KIID_PATH('/' + root + '/' + uid(ref)))
        fp.SetPosition(v(*centre))
        fp.SetOrientationDegrees(90)
        fp.Reference().SetTextAngle(p.EDA_ANGLE(0, p.DEGREES_T))
        fp.Reference().SetPosition(v(*silk))
        board.Add(fp)
        nets = {q.GetNumber(): q for q in fp.Pads()}
        nets['1'].SetNet(board.FindNet(NET))
        nets['2'].SetNet(board.FindNet('GND'))
        assert nets['1'].GetPosition() == v(centre[0], centre[1] + 2.7), ref

    for ref, xy in SILK.items():
        text = footprints[ref].Reference()
        text.SetTextAngle(p.EDA_ANGLE(0, p.DEGREES_T))
        text.SetPosition(v(*xy))
        if ref in ('C11', 'C12'):
            text.SetTextSize(v(.8, .8))
            text.SetTextThickness(p.FromMM(.12))

    for net, positions in VIAS.items():
        for xy in positions:
            via = p.PCB_VIA(board)
            via.SetPosition(v(*xy))
            via.SetWidth(p.FromMM(.7))
            via.SetDrill(p.FromMM(.35))
            via.SetViaType(p.VIATYPE_THROUGH)
            via.SetLayerPair(p.F_Cu, p.B_Cu)
            via.SetNet(board.FindNet(net))
            board.Add(via)

    for net, layer, width, route in ROUTES:
        for start, end in zip(route, route[1:]):
            track = p.PCB_TRACK(board)
            track.SetLayer(layer)
            track.SetNet(board.FindNet(net))
            track.SetWidth(p.FromMM(width))
            track.SetStart(v(*start))
            track.SetEnd(v(*end))
            board.Add(track)
