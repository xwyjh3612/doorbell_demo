"""Decode received GSM-7 and UCS-2 text without retaining message data."""

from datetime import datetime, timedelta, timezone

GSM = ('@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ'
       ' !"#¤%&\'()*+,-./0123456789:;<=>?¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§'
       '¿abcdefghijklmnopqrstuvwxyzäöñüà')
EXT = {10: '\n', 20: '^', 40: '{', 41: '}', 47: '\\', 60: '[', 61: '~', 62: ']', 64: '|', 101: '€'}


def _decode(pdu):
    p = bytes.fromhex(pdu)
    i = 1 + p[0]
    flags, digits = p[i:i+2]
    if flags & 3:  # SMS-DELIVER only
        return None
    i += 3 + (digits + 1) // 2
    dcs = p[i + 1]
    stamp = p[i + 2:i + 9]
    parts = [(n & 15) * 10 + (n >> 4) for n in stamp[:6]]
    offset = (stamp[6] & 7) * 10 + (stamp[6] >> 4)
    if stamp[6] & 8:
        offset = -offset
    received = datetime(2000 + parts[0], *parts[1:], tzinfo=timezone(timedelta(minutes=offset * 15)))
    i += 9
    n, data = p[i], p[i+1:]
    h = 1 + data[0] if flags & 0x40 and data else 0
    if dcs & 0xf0 == 0xe0 or dcs & 0xc0 == 0 and dcs & 12 == 8:
        if not h <= n <= len(data):
            return None
        return received, data[h:n].decode('utf-16-be')
    if dcs & 0xc0 == 0 and dcs & 12 or dcs & 0xf0 == 0xf0 and dcs & 4:
        return None
    n0 = (h * 8 + 6) // 7
    if n0 > n or n * 7 > len(data) * 8:
        return None
    packed = int.from_bytes(data, 'little')
    escape = False
    text = []
    for j in range(n0, n):
        value = (packed >> (j * 7)) & 127
        if escape:
            text.append(EXT.get(value, ' '))
            escape = False
        elif value == 27:
            escape = True
        else:
            text.append(GSM[value])
    return received, ''.join(text)


def newest_sms(pdus):
    messages = []
    for pdu in pdus:
        try:
            message = _decode(pdu)
        except (ValueError, IndexError):
            continue
        if message and message[1].strip():
            messages.append(message)
    return max(messages, key=lambda item: item[0], default=None)
