"""Stage the ML307C-DL USB voice test without changing the UART firmware tree."""
import argparse
import io
import json
import re
import shutil
import subprocess
import zipfile
from pathlib import Path

import yaml


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BUILD = ROOT / 'build'
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--product', action='store_true', help='Use committed firmware sources at HEAD in a separate build.')
parser.add_argument('--provisioning', action='store_true', help='Include BLE provisioning and use dedicated build output.')
args = parser.parse_args()
OUTPUT = BUILD / ('firmware-usb-platform' if args.provisioning else 'firmware-usb' if args.product else 'ml307c-usb-voice-rebuild')
SOURCE = OUTPUT.with_name(OUTPUT.name + '-src')
VENDOR = BUILD / 'esp-iot-solution-cellular'
DRIVER = SOURCE / 'iot_usbh_rndis'
PROFILE = HERE / 'voice_profile'
BASELINE = 'ae5664c08ed57ff35a8c726dd91e434358630666'
VENDOR_VERSION = 'f721a40c032f6168844fe3bd321bc182e2593348'


def replace(text, old, new):
    if text.count(old) != 1:
        raise RuntimeError(f'Unexpected integration anchor: {old[:100]}')
    return text.replace(old, new)


def git(*args):
    return subprocess.check_output(['git', *args], cwd=ROOT)


def update(relative, transform):
    path = SOURCE / relative
    path.write_text(transform(path.read_text(encoding='utf-8')), encoding='utf-8', newline='\n')


if not VENDOR.exists():
    BUILD.mkdir(exist_ok=True)
    git('clone', '--filter=blob:none', '--no-checkout',
        'https://github.com/espressif/esp-iot-solution.git', str(VENDOR))
    git('-C', str(VENDOR), 'sparse-checkout', 'set', 'components/usb/iot_usbh_rndis',
        'components/usb/iot_usbh_ecm', 'components/usb/iot_usbh_cdc', 'components/iot_eth')
    git('-C', str(VENDOR), 'checkout', '--detach', VENDOR_VERSION)
if git('-C', str(VENDOR), 'rev-parse', 'HEAD').decode().strip() != VENDOR_VERSION:
    raise RuntimeError('Unexpected Espressif driver version')
firmware_paths = ['CMakeLists.txt', 'sdkconfig.defaults', 'sdkconfig.defaults.esp32s3',
                  'partitions.csv', 'dependencies.lock', 'main', 'components', 'common']
if args.product:
    firmware_paths.append('tools/cmake')
voice_commit = BASELINE
if args.product:
    if git('status', '--porcelain', '--untracked-files=normal', '--', 'sdkconfig', *firmware_paths):
        raise RuntimeError('Commit firmware source changes before building the USB profile from HEAD')
    voice_commit = git('rev-parse', 'HEAD').decode().strip()
with zipfile.ZipFile(io.BytesIO(git('archive', '--format=zip', voice_commit, '--', *firmware_paths))) as source_archive:
    source_archive.extractall(SOURCE)
vendor_components = VENDOR / 'components'
shutil.copytree(vendor_components / 'usb/iot_usbh_rndis', DRIVER, dirs_exist_ok=True)
patch = ROOT / 'tests/firmware/ml307c-rndis-startup-notices.patch'
git('apply', '--directory=' + DRIVER.relative_to(ROOT).as_posix(), str(patch))
if args.product:
    update('iot_usbh_rndis/iot_usbh_rndis.c', lambda t: replace(replace(t,
        'static const char *TAG = "usbh_rndis";',
        '''#include "sdkconfig.h"

#if CONFIG_VOICE_TEST_SILENT_PLAYBACK
static atomic_uint voice_rx_frames;
unsigned voice_usb_rndis_rx_frames(void)
{
    return atomic_load_explicit(&voice_rx_frames, memory_order_relaxed);
}
#endif

static const char *TAG = "usbh_rndis";'''),
        '            assert(data_len == pmsg.DataLength);',
        '''            assert(data_len == pmsg.DataLength);
#if CONFIG_VOICE_TEST_SILENT_PLAYBACK
            atomic_fetch_add_explicit(&voice_rx_frames, 1, memory_order_relaxed);
#endif'''))

driver_manifest = DRIVER / 'idf_component.yml'
driver_spec = yaml.safe_load(driver_manifest.read_text(encoding='utf-8'))
driver_spec['dependencies']['espressif/iot_usbh_cdc']['override_path'] = (vendor_components / 'usb/iot_usbh_cdc').as_posix()
driver_spec['dependencies']['espressif/iot_eth']['override_path'] = (vendor_components / 'iot_eth').as_posix()
driver_manifest.write_text(yaml.safe_dump(driver_spec, sort_keys=False), encoding='utf-8')

for name in ('ml307c_usb_link.cpp', 'usb_udp.h', 'usb_udp.cc'):
    shutil.copyfile(HERE / 'voice_transport' / name, SOURCE / 'main' / name)
update('main/CMakeLists.txt', lambda t: replace(
    t, '"ml307_udp_socket.cc"', '"ml307_udp_socket.cc" "ml307c_usb_link.cpp" "usb_udp.cc"'))
update('main/idf_component.yml', lambda t: t + '\n  espressif/iot_usbh_rndis:\n    version: "0.5.3"\n    override_path: "../iot_usbh_rndis"\n')


def network(t):
    t = 'void voice_usb_host_start();\nvoid voice_usb_dial();\nvoid voice_usb_network_down();\n' + t
    t = replace(t, '        ESP_LOGI(TAG, "开始检测4G网络");',
                '        voice_usb_host_start();\n        ESP_LOGI(TAG, "开始检测4G网络");')
    t = replace(t, '            if (ready && initialized.exchange(true)',
                '            if (!ready) voice_usb_network_down();\n            if (ready && initialized.exchange(true)')
    t = replace(t, '                    initMqtt();',
                '                    voice_usb_dial();\n                    initMqtt();')
    return replace(t, '        // 打印模组信息', '        voice_usb_dial();\n\n        // 打印模组信息')


def udp(t):
    t = ('#include "usb_udp.h"\n#include <mutex>\n'
         'bool voice_usb_local_address(unsigned char *bytes);\n'
         'int voice_usb_bind_socket(int fd);\n' + t)
    start = t.index('        AtModem *modem = Network4g::GetModemInstance();')
    end = t.index('        /* 接收回调', start)
    closing = '#endif\n' if '#endif' in t[start:end] else ''
    t = t[:start] + '        conn->udp = std::make_unique<VoiceUsbUdp>(voice_usb_bind_socket);\n' + closing + '\n' + t[end:]
    t = replace(t, 'connect %s:%u failed", ip.c_str(), port',
                'USB UDP connect %s:%u failed, errno=%d", ip.c_str(), port, conn->udp->GetLastError()')
    if 'mutable std::mutex wifi_mutex;' in t:
        t = replace(t, '    int next_id = 2;', '#endif\n    mutable std::mutex lock_;\n#if !CONFIG_VOICE_WIFI_TRANSPORT')
    else:
        t = replace(t, '    int next_id = 2;', '    mutable std::mutex lock_;')
    methods = ('int send(', 'int recv_any(', 'uint32_t next_control_wait(', 'void close_all(')
    if args.product:
        methods += ('uint32_t receive_budget(',)
    for method in methods:
        start = t.index('    ' + method)
        body = t.index('{\n', start) + len('{\n')
        t = t[:body] + '        std::lock_guard<std::mutex> lock(lock_);\n' + t[body:]
    t = replace(t, '使用4G通信，调用了udp_socket_open打开了', 'WebRTC media transport: USB RNDIS')
    start = t.index('    AtModem *m =', t.index('int udp_get_local_address('))
    end = t.index('\n}', start)
    closing = '\n#endif' if '#endif' in t[start:end] else ''
    t = t[:start] + '    return voice_usb_local_address(addr->ipv4) ? 0 : -1;' + closing + t[end:]
    start = t.index('    std::string ip_addr =', t.index('int ports_resolve_addr('))
    end = t.index('\n}', start)
    closing = '\n#endif' if '#endif' in t[start:end] else ''
    return t[:start] + '''    unsigned char local[4];
    if (!voice_usb_local_address(local)) return -1;
    addrinfo hints{}, *answer = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, nullptr, &hints, &answer) != 0 || !answer) {
        ESP_LOGW(TAG, "USB DNS failed for %s", host);
        return -1;
    }
    addr->family = AF_INET;
    addr->port = 0;
    memcpy(addr->ipv4, &reinterpret_cast<sockaddr_in *>(answer->ai_addr)->sin_addr, 4);
    freeaddrinfo(answer);
    return 0;''' + closing + t[end:]


if args.product:
    update('main/CMakeLists.txt', lambda t: t + '\ntarget_compile_definitions(${COMPONENT_LIB} PRIVATE VOICE_USB_MEDIA_RNDIS=1)\n')
    update('components/esp_webrtc/CMakeLists.txt', lambda t: t + '\ntarget_compile_definitions(${COMPONENT_LIB} PRIVATE VOICE_USB_MEDIA_RNDIS=1)\n')
else:
    update('main/network_4g.cpp', network)
update('main/ml307_udp_socket.cc', udp)
update('main/main.cpp', lambda t: replace(t, 'bclk=%d, ws=%d, dout=%d", 20, 19, 21',
                                         'bclk=%d, ws=%d, dout=%d", 15, 16, 7'))

# Apply the tested board profile to its pinned base configuration. Drop the
# derived console key so Kconfig can recalculate it for the USB host setup.
shutil.copyfile(PROFILE / 'partitions-preview.csv', SOURCE / 'partitions-preview.csv')
config = git('show', f'{voice_commit}:sdkconfig').decode('utf-8')
config_key = re.compile(r'^(?:# )?(CONFIG_\w+)(?:=.*| is not set)$')
overrides = {match[1]: line for line in (PROFILE / 'sdkconfig.usb').read_text(encoding='utf-8').splitlines()
             if (match := config_key.fullmatch(line))}
if args.provisioning:
    overrides.update({key: key + '=' + value for key, value in (
        ('CONFIG_BT_ENABLED', 'y'), ('CONFIG_BT_NIMBLE_ENABLED', 'y'), ('CONFIG_BT_NIMBLE_MAX_CONNECTIONS','1'),
        ('CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL','y'), ('CONFIG_BT_CTRL_BLE_MAX_ACT','2'))})
    overrides['CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL'] = '# CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL is not set'
replace_keys = overrides.keys() | {'CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED'}
lines = [line for line in config.splitlines()
         if not ((match := config_key.fullmatch(line)) and match[1] in replace_keys)]
OUTPUT.mkdir(exist_ok=True)
(OUTPUT / 'sdkconfig').write_text('\n'.join([*lines, *overrides.values(), '']), encoding='utf-8', newline='\n')
(OUTPUT / 'source.json').write_text(json.dumps({'voice_commit': voice_commit, 'driver_commit': VENDOR_VERSION}, indent=2), encoding='utf-8')
print(SOURCE)
