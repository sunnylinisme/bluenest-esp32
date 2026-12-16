import json
from pathlib import Path
import re
import subprocess
import pytest

ROOT = Path(__file__).resolve().parents[2]
PORTAL = ROOT / 'components' / 'portal_http'


def test_portal_has_traditional_chinese_language_and_no_korean_ui():
    html = (PORTAL / 'portal.html').read_text(encoding='utf-8')
    script = (PORTAL / 'portal.js').read_text(encoding='utf-8')
    assert '<html lang="zh-Hant">' in html
    assert not re.search(r'[가-힣]', html + script)
    for text in ('儲存並連線', '新增手機配對', '重設網路設定'):
        assert text in html


@pytest.mark.parametrize(('key', 'expected'), [
    ('save failed', '設定儲存失敗'),
    ('out of memory', '記憶體不足'),
    ('AP interface required', '設定 Wi-Fi'),
    ('mqtt broker is not connected', 'MQTT 伺服器尚未連線'),
    ('enrollment failed', 'iPhone 配對失敗'),
])
def test_api_errors_are_translated_at_runtime(key, expected):
    script = r'''
const fs = require('fs');
const element = {dataset: {}, addEventListener() {}, textContent: ''};
global.document = {getElementById: () => element};
global.fetch = async () => ({ok:false,statusText:'Error',json:async()=>({error:KEY})});
eval(fs.readFileSync(SOURCE, 'utf8'));
api('/api/config').catch(error => process.stdout.write(error.message));
'''.replace('KEY', json.dumps(key)).replace('SOURCE', json.dumps(str(PORTAL / 'portal.js')))
    result = subprocess.run(['node', '-e', script], capture_output=True,
                            encoding='utf-8', check=True, timeout=5)
    assert expected in result.stdout
