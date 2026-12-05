#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""中文：生成繁体界面字典 components/kiiko_locale/ui_locale_hant.inc。
扫描固件源码里含中文的字符串字面量，用 OpenCC（s2tw：字表+词组+台湾异体）转换；
运行时逐字表覆盖一般情况，只有逐字转换与 OpenCC 结果不同的界面字面量才存整句覆盖。

English: generate components/kiiko_locale/ui_locale_hant.inc for the Traditional UI. Scan
firmware string literals that contain Han text, convert them with OpenCC data (s2tw: characters,
phrases and Taiwan variants). The runtime per-character table handles the general case; only
literals whose per-character result differs from OpenCC are stored as whole-string overrides.

Usage: python3 tools/gen_ui_hant.py /path/to/OpenCC/data/dictionary
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCAN = [ROOT / 'main', ROOT / 'components', ROOT / 'boards']
SKIP_DIRS = {'epdiy', 'esp_tinyusb', 'espressif__esp_tinyusb', 'jpegdec', 'tests'}
OUT = ROOT / 'components/kiiko_locale/ui_locale_hant.inc'

# 界面里更自然的台湾默认字（逐字回退用）。/ Natural Taiwan defaults for the per-character fallback.
CHAR_PREFER = {'台': '台', '里': '裡', '只': '只', '干': '干', '系': '系', '准': '准', '杰': '傑',
               '么': '麼', '征': '徵', '历': '歷', '松': '鬆', '借': '借', '于': '於', '佣': '傭',
               '钟': '鐘', '后': '後', '复': '複', '发': '發', '面': '面', '范': '範', '划': '劃'}
# 台湾常用写法的整体修正。/ Whole-output fixes toward common Taiwan usage.
OUTPUT_FIX = [('臺', '台'), ('瞭解', '了解'), ('後臺', '後台')]


def load_dict(path):
    table = {}
    for line in path.read_text(encoding='utf-8').splitlines():
        if not line or line.startswith('#'):
            continue
        key, _, values = line.partition('\t')
        if values:
            table[key] = values.split(' ')[0]
    return table


EXTRA_FILES = ['main/apps/app_readest.c', 'main/book/book_readest_sync.c',
               'main/apps/app_cloud_sync.c', 'main/book/book_xteink_sync.c']


def literals():
    """界面字面量白名单：英文字典的全部键（作者审定的系统文案）＋ Readest/云同步页。
    UI allowlist: every English-catalog key (vetted system text) plus the Readest/cloud pages."""
    import json
    sys.path.insert(0, str(ROOT / 'tools'))
    import gen_ui_locale
    found = set(json.loads((ROOT / 'components/kiiko_locale/locales/en.json').read_text()))
    han = re.compile(r'[\u3400-\u9fff]')
    for name in EXTRA_FILES:
        for value in gen_ui_locale.literals((ROOT / name).read_text()):
            if han.search(value):
                found.add(value)
    return found


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    data = Path(sys.argv[1])
    chars = load_dict(data / 'STCharacters.txt')
    phrases = load_dict(data / 'STPhrases.txt')
    tw = load_dict(data / 'TWVariants.txt')
    longest = max(len(k) for k in phrases)

    def char_one(c):
        t = CHAR_PREFER.get(c, chars.get(c, c))
        return tw.get(t, t)

    def by_char(s):
        return ''.join(char_one(c) for c in s)

    def opencc(s):
        out, i = [], 0
        while i < len(s):
            for n in range(min(longest, len(s) - i), 1, -1):
                piece = s[i:i + n]
                if piece in phrases:
                    out.append(''.join(tw.get(c, c) for c in phrases[piece]))
                    i += n
                    break
            else:
                out.append(char_one(s[i]))
                i += 1
        result = ''.join(out)
        for old, new in OUTPUT_FIX:
            result = result.replace(old, new)
        return result

    # 逐字表：仅 BMP→BMP 且 UTF-8 等长，运行时原地替换。/ BMP-to-BMP equal-length pairs for in-place runtime replacement.
    pairs = {}
    for simp in set(chars) | set(CHAR_PREFER):
        if len(simp) != 1:
            continue
        trad = char_one(simp)
        if len(trad) == 1 and trad != simp and ord(simp) < 0x10000 and ord(trad) < 0x10000 \
                and len(simp.encode()) == len(trad.encode()):
            pairs[ord(simp)] = ord(trad)

    def runtime(s):
        return ''.join(chr(pairs.get(ord(c), ord(c))) for c in s)

    allow = literals()
    import json
    vetted = set(json.loads((ROOT / 'components/kiiko_locale/locales/en.json').read_text()))
    extra = sorted((v for v in allow if v not in vetted), key=lambda v: v.encode())
    overrides = {}
    for raw in sorted(allow):
        # 只处理不含转义的字面量；含转义的保持逐字。/ Keep literals with escapes on the per-character path.
        if '\\' in raw or '\n' in raw:
            continue
        want = opencc(raw)
        if want != runtime(raw) and len(want.encode()) == len(raw.encode()):
            overrides[raw] = want

    def c_string(s):
        return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'

    lines = ['/* SPDX-License-Identifier: Apache-2.0',
             ' * 生成文件，勿手改：python3 tools/gen_ui_hant.py <OpenCC/data/dictionary>',
             ' * Generated; do not edit. Conversion data: OpenCC (Apache-2.0), s2tw.',
             ' */',
             '// 逐字简→繁（UTF-8 等长）。/ Per-character simplified-to-traditional pairs (equal UTF-8 length).',
             'static const uint16_t s_hant_chars[][2] = {']
    items = sorted(pairs.items())
    for i in range(0, len(items), 8):
        lines.append('    ' + ' '.join('{0x%04x,0x%04x},' % kv for kv in items[i:i + 8]))
    lines.append('};')
    lines.append('// 词组修正：逐字结果不同的界面字面量整句覆盖（按 strcmp 排序）。')
    lines.append('// Phrase fixes: whole-literal overrides where per-character output differs (strcmp order).')
    lines.append('static const ui_locale_pair_t s_hant_pairs[] = {')
    for key in sorted(overrides, key=lambda s: s.encode()):
        lines.append('    {%s,%s},' % (c_string(key), c_string(overrides[key])))
    if not overrides:
        lines.append('    {"", ""},')
    lines.append('};')
    lines.append('// 英文字典以外、也要转繁体的界面字面量（按 strcmp 排序）。')
    lines.append('// UI literals outside the English catalog that also convert (strcmp order).')
    lines.append('static const char *const s_hant_extra[] = {')
    for key in extra:
        lines.append('    %s,' % c_string(key))
    if not extra:
        lines.append('    "",')
    lines.append('};')
    OUT.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    print(f'{len(pairs)} character pairs, {len(overrides)} phrase overrides -> {OUT.relative_to(ROOT)}')


if __name__ == '__main__':
    main()
