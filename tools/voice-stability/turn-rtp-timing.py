"""Match Opus packet timing across authorized TURN capture points without audio."""

import argparse
from datetime import datetime, timezone
from io import BytesIO
from ipaddress import IPv4Address
import json
import os
import re
import struct
import subprocess
from pathlib import Path


# Ethernet + IPv4 without options + UDP + TURN ChannelData + fixed RTP header.
SNAPLEN = 14 + 20 + 8 + 4 + 12
PCAP = {b'\xd4\xc3\xb2\xa1': ('<', 1), b'\xa1\xb2\xc3\xd4': ('>', 1),
        b'\x4d\x3c\xb2\xa1': ('<', 1000), b'\xa1\xb2\x3c\x4d': ('>', 1000)}


def endpoint(text):
    ip, _, port = text.rpartition(':')
    port = int(port)
    if not 1 <= port <= 65535:
        raise ValueError('endpoint port must be between 1 and 65535')
    return IPv4Address(ip), port


def capture_filter(legs, ssrc, pt):
    endpoints = ' or '.join(
        f'(src host {src} and src port {sp} and dst host {dst} and dst port {dp})'
        for (src, sp), (dst, dp) in legs.values())
    return (f'ip and ip[0] = 0x45 and (ip[6:2] & 0x3fff) = 0 and udp and ({endpoints}) '
            'and udp[4:2] >= 24 and udp[8:2] >= 0x4000 and udp[8:2] <= 0x7fff '
            'and udp[10:2] >= 12 and (udp[12] & 0xc0) = 0x80 '
            f'and (udp[13] & 0x7f) = {pt} and udp[20:4] = {ssrc}')


def packet_rows(pcap, legs, ssrc, pt):
    data = BytesIO(pcap)
    if (layout := PCAP.get(data.read(4))) is None:
        raise ValueError('missing classic pcap header')
    endian, fraction_to_us = layout
    header = data.read(20)
    if len(header) != 20:
        raise ValueError('truncated pcap header')
    major, minor, _, _, snaplen, linktype = struct.unpack(endian + 'HHIIII', header)
    if (major, minor, snaplen, linktype) != (2, 4, SNAPLEN, 1):
        raise ValueError('expected Ethernet pcap with 58-byte snap length')

    routes = {(src.packed, sp, dst.packed, dp): label
              for label, ((src, sp), (dst, dp)) in legs.items()}
    rows = {label: [] for label in legs}
    while header := data.read(16):
        if len(header) != 16:
            raise ValueError('truncated pcap packet header')
        seconds, fraction, size, wire_size = struct.unpack(endian + 'IIII', header)
        frame = data.read(size)
        if size != SNAPLEN or len(frame) != size or wire_size < size:
            raise ValueError('truncated or unsupported packet')
        if (frame[12:15] != b'\x08\x00\x45' or
                int.from_bytes(frame[20:22], 'big') & 0x3fff or frame[23] != 17):
            raise ValueError('expected unfragmented IPv4 UDP')
        sp, dp, udp_len, _, channel, payload_len = struct.unpack_from('!HHHHHH', frame, 34)
        version, packet_pt, sequence, stamp, packet_ssrc = struct.unpack_from('!BBHII', frame, 46)
        leg = routes.get((frame[26:30], sp, frame[30:34], dp))
        if (leg is None or not 0x4000 <= channel <= 0x7fff or
                not 12 <= payload_len <= udp_len - 12 or
                version & 0xc0 != 0x80 or packet_pt & 0x7f != pt or packet_ssrc != ssrc):
            raise ValueError('packet is outside the configured TURN audio flow')
        rows[leg].append([seconds * 1_000_000 + fraction // fraction_to_us, sequence, stamp])
    return rows


def capture(args):
    legs = {label: (endpoint(src), endpoint(dst)) for label, src, dst in args.leg}
    if len(legs) != len(args.leg) or len(set(legs.values())) != len(legs):
        raise ValueError('each leg must have a unique name and UDP route')
    if not 0 <= args.ssrc < 2**32 or args.pt not in {*range(64), *range(96, 128)}:
        raise ValueError('invalid SSRC or RTP payload type')
    flt = capture_filter(legs, args.ssrc, args.pt)
    if args.print_filter:
        print(flt)
        return
    if not args.interface or not 1 <= args.seconds <= 2160:
        raise ValueError('choose an Ethernet interface and a duration of 1–2160 seconds')
    command = ['timeout', '--signal=INT', '--kill-after=5s', str(args.seconds),
               'tcpdump', '-n', '-p', '-Z', 'nobody', '-i', args.interface, '-y', 'EN10MB',
               '-s', str(SNAPLEN), '-w', '-', flt]
    run = subprocess.run(command, capture_output=True, timeout=args.seconds + 10,
                         env={**os.environ, 'LC_ALL': 'C'})
    stats = run.stderr.decode(errors='replace')
    drops = re.search(r'^(\d+) packets? dropped by kernel\s*$', stats, re.M)
    if run.returncode not in (0, 124) or drops is None:
        raise ValueError(f'capture did not finish with kernel statistics: {stats.strip()}')
    print(json.dumps({'ssrc': args.ssrc, 'payloadType': args.pt, 'kernelDrops': int(drops[1]),
                      'legs': packet_rows(run.stdout, legs, args.ssrc, args.pt)}, separators=(',', ':')))


def packet_index(rows):
    index = {}
    for i, (_, seq, stamp) in enumerate(rows):
        key = (seq, stamp)
        index[key] = None if key in index else i
    return index


def compare(captures, path, min_gap_ms, alarm_us=None):
    if len({(cap['ssrc'], cap['payloadType']) for cap in captures}) != 1:
        raise ValueError('captures are for different streams')
    if len(path) < 2 or len(path) != len(set(path)) or min_gap_ms <= 0:
        raise ValueError('specify two or more distinct legs and a positive gap threshold')
    if any(cap.get('kernelDrops') != 0 for cap in captures):
        return {'status': 'inconclusive', 'reason': 'capture may have dropped packets'}
    legs = {}
    for cap in captures:
        for label, rows in cap['legs'].items():
            if label in legs:
                raise ValueError(f'duplicate leg {label}')
            legs[label] = sorted(rows, key=lambda row: row[0])
    missing = [label for label in path if len(legs.get(label, ())) < 2]
    if missing:
        return {'status': 'inconclusive', 'reason': 'no usable ChannelData on these legs', 'legs': missing}

    indexes = {label: packet_index(legs[label]) for label in path}
    last = legs[path[-1]]
    checked = unmatched = 0
    events = []
    for a, b in zip(last, last[1:]):
        if alarm_us is not None and not alarm_us - 45_000_000 <= b[0] <= alarm_us + 15_000_000:
            continue
        if b[0] - a[0] < min_gap_ms * 1000:
            continue
        checked += 1
        # A continuous Opus sequence rules out silence and missing encapsulations
        # as an explanation for this pair. Opus RTP always uses a 48 kHz clock.
        if (b[1] - a[1]) % 65536 != 1 or not 0 < (b[2] - a[2]) % 2**32 <= 5760:
            unmatched += 1
            continue
        gaps = []
        for label in path:
            ia = indexes[label].get(tuple(a[1:]))
            ib = indexes[label].get(tuple(b[1:]))
            if ia is None or ib != ia + 1:
                break
            gaps.append((legs[label][ib][0] - legs[label][ia][0]) / 1000)
        if len(gaps) != len(path):
            unmatched += 1
            continue
        events.append({'atLastLegUtc': datetime.fromtimestamp(b[0] / 1e6, timezone.utc).isoformat(),
                       'before': a[1:], 'after': b[1:], 'gapMs': dict(zip(path, gaps)),
                       'addedGapMs': {f'{left} -> {right}': round(y - x, 3)
                                      for left, right, x, y in zip(path, path[1:], gaps, gaps[1:])}})
    events.sort(key=lambda event: event['gapMs'][path[-1]], reverse=True)
    return {'status': 'matched-pauses' if events else 'inconclusive',
            'observedGaps': checked, 'unmatchedGaps': unmatched,
            'matchedGaps': len(events), 'largest': events[:8]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='mode', required=True)
    collect = sub.add_parser('capture', help='read RTP headers with tcpdump on Linux')
    collect.add_argument('--interface')
    collect.add_argument('--seconds', type=int, default=2100)
    collect.add_argument('--ssrc', required=True, type=int)
    collect.add_argument('--pt', required=True, type=int)
    collect.add_argument('--leg', action='append', nargs=3, required=True, metavar=('NAME', 'SRC', 'DST'))
    collect.add_argument('--print-filter', action='store_true')
    diff = sub.add_parser('compare', help='match consecutive RTP packets across capture legs')
    diff.add_argument('captures', nargs='+', type=Path)
    diff.add_argument('--path', nargs='+', required=True)
    diff.add_argument('--min-gap-ms', type=int, default=500)
    diff.add_argument('--alarm-utc', type=datetime.fromisoformat)
    args = parser.parse_args()
    try:
        if args.mode == 'capture':
            capture(args)
            return
        alarm = args.alarm_utc
        if alarm is not None and alarm.utcoffset() is None:
            raise ValueError('--alarm-utc requires a timezone offset')
        traces = [json.loads(p.read_text(encoding='utf-8-sig')) for p in args.captures]
        print(json.dumps(compare(traces, args.path, args.min_gap_ms,
                                 int(alarm.timestamp() * 1e6) if alarm is not None else None), indent=2))
    except (ValueError, KeyError, OSError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
