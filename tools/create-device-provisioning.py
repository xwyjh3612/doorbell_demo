"""Generate one fresh terminal's private staging files without printing keys."""
import argparse
import csv
import json
import re
import secrets
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('device', help='Existing ESP32 device identifier (1–31 ASCII characters).')
parser.add_argument('host', help='Initial broker DNS name (TLS on 8883).')
parser.add_argument('output', type=Path, help='New private directory outside tracked source files.')
args = parser.parse_args()
if not re.fullmatch(r'[A-Za-z0-9_-]{1,31}', args.device):
    parser.error('invalid device ID')
if len(args.host) > 63 or not re.fullmatch(r'(?=.*[a-z])[a-z0-9](?:[a-z0-9-]*[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]*[a-z0-9])?)+', args.host):
    parser.error('invalid DNS name')
args.output.mkdir(mode=0o700, parents=True, exist_ok=False)
platform_key, local_key = secrets.token_bytes(32), secrets.token_bytes(32)
password = secrets.token_urlsafe(21)
with (args.output / 'terminal-nvs.csv').open('x', encoding='utf-8', newline='') as output:
    csv.writer(output).writerows([
        ('key','type','encoding','value'),('app_config','namespace','',''),
        ('device_id','data','string',args.device),('mqtt_user','data','string',args.device),
        ('mqtt_password','data','string',password),('mqtt_host','data','string',args.host),
        ('mqtt_port','data','u16',8883),('voice_srv','namespace','',''),
        ('key','data','hex2bin',platform_key.hex()),('ble_key','data','hex2bin',local_key.hex()),
    ])
(args.output / (args.device + '.key')).write_bytes(platform_key)
(args.output / 'broker-device.json').write_text(json.dumps({'username':args.device,'password':password},indent=2),encoding='utf-8')
(args.output / 'local-setup-key.txt').write_text(local_key.hex()+'\n',encoding='ascii')
print('Created private credentials for a single test terminal. Keep the entire directory private.')
