"""Verify optional radar source inclusion and actual linked symbols."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--root', type=Path, required=True)
parser.add_argument('--build', type=Path)
parser.add_argument('--transport', choices=('at','wifi'), default='at')
parser.add_argument('--variant', choices=('voice', 'voice-radar', 'voice-radar60', 'mainboard-v6', 'mainboard-v6-radar60', 'mainboard-v7', 'mainboard-v7-radar60'), required=True)
args = parser.parse_args()
build = args.build or args.root / 'build'
enabled = args.variant in ('voice-radar', 'voice-radar60', 'mainboard-v6-radar60', 'mainboard-v7-radar60')
power_enabled = args.variant.startswith('mainboard-')
indicator_enabled = args.variant.startswith('mainboard-v7')
wifi = args.transport == 'wifi'
config = (build / 'config/sdkconfig.h').read_text(encoding='utf-8')
assert ('#define CONFIG_VOICE_WIFI_TRANSPORT 1' in config) == wifi
if wifi:
    assert '#define CONFIG_APP_PROJECT_VER "wifi-' in config
    assert '#define CONFIG_LWIP_IP4_REASSEMBLY 1' in config
    assert '#define CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT 1' in config
assert ('#define CONFIG_VOICE_RADAR_ENABLE 1' in config) == enabled, 'Wrong build configuration'
assert ('#define CONFIG_VOICE_RADAR_R60 1' in config) == (args.variant in ('voice-radar60', 'mainboard-v6-radar60', 'mainboard-v7-radar60')), 'Wrong model'
assert ('#define CONFIG_VOICE_POWER_MONITOR_ENABLE 1' in config) == power_enabled
assert ('#define CONFIG_VOICE_STATUS_INDICATOR_ENABLE 1' in config) == indicator_enabled
commands = json.loads((build / 'compile_commands.json').read_text(encoding='utf-8'))
compiled = any(Path(cmd['file']).name == 'radar_presence.c' for cmd in commands)
assert compiled == enabled, 'Radar compilation inclusion does not match variant'
assert any(Path(cmd['file']).name == 'radar_telemetry.cpp' for cmd in commands) == enabled
assert any(Path(cmd['file']).name == 'power_monitor.cpp' for cmd in commands) == power_enabled
assert any(Path(cmd['file']).name == 'status_indicator.cpp' for cmd in commands) == indicator_enabled
for name in ('voice_wifi.cpp', 'voice_wifi_signaling.cpp', 'voice_wifi_ice.cpp'):
    assert any(Path(cmd['file']).name == name for cmd in commands) == wifi, name
assert not any(Path(cmd['file']).name == 'voice_wifi_udp.cpp' for cmd in commands)
assert any(Path(cmd['file']).name == 'ml307_udp_socket.cc' for cmd in commands) != wifi
assert any(Path(cmd['file']).name == 'network_4g.cpp' for cmd in commands) != wifi
nm = shutil.which('xtensa-esp32s3-elf-nm')
if not nm:
    raise SystemExit('ESP-IDF nm tool not found; activate the ESP-IDF environment')
symbols = subprocess.check_output([nm, '--defined-only', str(build / 'doorbell_demo.elf')], text=True)
symbol_names = {line.split()[-1] for line in symbols.splitlines() if line.split()}
assert ('voice_wifi_start' in symbol_names) == wifi
for name in ('__wrap_udp_socket_recvfrom_nowait', '__wrap_udp_socket_sendto', '__wrap_udp_socket_close', 'voice_prepare_capture_control'):
    assert (name in symbol_names) == wifi, name
if wifi:
    assert any(line.split()[1:] == ['W', 'udp_socket_open'] for line in symbols.splitlines()), 'Wi-Fi must resolve to the native socket implementation'
assert ('_ZN9Network4g4initEv' in symbol_names) != wifi
for name in ('radar_presence_start', 'radar_presence_register_console', 'radar_reader', 'radar_telemetry_start'):
    linked = any(line.split()[-1] == name for line in symbols.splitlines() if line.split())
    assert linked == enabled, f'Unexpected radar symbol inclusion: {name}'
for name in ('power_monitor_start', 'power_monitor_register_console'):
    assert any(line.split()[-1] == name for line in symbols.splitlines() if line.split()) == power_enabled, name
assert any(line.split()[-1] == 'status_indicator_start' for line in symbols.splitlines() if line.split()) == indicator_enabled
print(f'{args.variant}: config, compilation and linked radar/power/indicator symbols verified')
