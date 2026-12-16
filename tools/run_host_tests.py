"""Run the actual firmware core and command parsers with a native C compiler."""
from pathlib import Path
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
compiler = next((shutil.which(name) for name in ('cc','gcc','clang') if shutil.which(name)), None)
if compiler:
    command = [compiler]
elif importlib.util.find_spec('ziglang'):
    command = [sys.executable, '-m', 'ziglang', 'cc']
else:
    raise SystemExit('Install GCC/Clang, or run: python -m pip install ziglang')

cases = (
    ('test_presence_core.c', 'components/presence_client/presence_core.c'),
    ('test_presence_migration.c', 'components/presence_client/presence_core.c'),
    ('test_mqtt_presence_control.c', 'components/mqtt_relay/mqtt_presence_control.c'),
)
with tempfile.TemporaryDirectory(prefix='ble-presence-tests-') as directory:
    for test, implementation in cases:
        output = Path(directory) / (Path(test).stem + ('.exe' if os.name == 'nt' else ''))
        subprocess.run(command + ['-Wall','-Wextra','-Werror','-fsanitize=undefined',
            '-I',str(root/'components/presence_client/include'),
            '-I',str(root/'components/mqtt_relay/include'),str(root/'test'/test),
            '-I',str(root/'components/ble_presence_service/include'),
            str(root/implementation),'-o',str(output)], check=True, timeout=180)
        subprocess.run([str(output)], check=True, timeout=15)
