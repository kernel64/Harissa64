#!/usr/bin/env python3
"""16:9 widescreen checks on the console (docs-local/widescreen_plan.md, phase 0).

  python tools/ws_check.py record CORPUS [--only NAME ...] [--frames 4] [--jobs 3]
      Records a scene per case (tests/states.txt) as the game sends it in 16:9:
      h64test --hle --keep-offscreen --rdp-dump (the graphics HLE keeps what lies
      beyond the 4:3 viewport). CORPUS is outside the repo (game data).

  python tools/rt_console.py prepare CORPUS OUT --ws
  python tools/rt_console.py run OUT BACK       (console lock held)
      The console draws each scene 4:3 (960x720) and 16:9 (1280x720) and writes
      the frame the VI shows: cases/<name>/ws43_f<N>.bmp and ws169_f<N>.bmp.

  python tools/ws_check.py score BACK [--baseline OLD/summary.json] [--sheets]
      For each frame: "centre" = % of the 4:3 picture's pixels that differ from
      the 16:9 picture's middle 960 columns (the 3D must match there; what
      differs is 2D moved or a fault), "sides" = % of the 16:9 side columns that
      are not black (the scene goes on there). BACK/summary.json, and with
      --sheets BACK/sheets/<name>.png: 4:3 | 16:9 | difference of the centre.
"""
import argparse
import concurrent.futures
import glob
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
H64TEST = os.path.join(ROOT, 'build-msvc', 'h64test.exe')
sys.path.insert(0, os.path.join(ROOT, 'tests', 'scripts'))
import h64roms
STATES = os.path.join(ROOT, 'tests', 'console', 'data')

# The 16:9 corpus: HUDs, split screens, prerendered backdrops, frames used as
# textures, menus, movies.
WS_CASES = ['ws_sm64', 'ws_mk64_1p', 'ws_mk64_4p', 'ws_oot_pause', 'oot_kokiri', 'ge_2p', 'ge_charsel',
            'dk64_user1', 'pm_house', 're2_street', 'cv64_forest', 'smash_select', 'yoshi_level', 'golf_hole1',
            'tennis_match', 'bte_user1', 'conker_bubble', 'kirby_stage', 'rs_user', 'mp3_stacked',
            'i34_sc_movie', 'sc_mission', 'worms_menu', 'lego_race', 'v8_race', 'iss64_user1', 'f3x_rtyi']

CENTRE_X0, CENTRE_W, WIDE_W, H = 160, 960, 1280, 720
THRESH = 32   # a pixel differs when a channel is more than this apart


def cases():
    out = {}
    for line in open(os.path.join(ROOT, 'tests', 'states.txt'), encoding='utf-8'):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        p = line.split('|')
        out[p[0]] = {'name': p[0], 'rom': p[1], 'state': p[2], 'input': p[4] if len(p) > 4 else ''}
    return out


def record_one(c, a):
    d = os.path.join(a.corpus, c['name'])
    os.makedirs(d, exist_ok=True)
    scene = os.path.join(d, 'scene.rdp')
    first, skip = 0, 0
    if a.ws_patch or a.ws_auto:
        # The patch writes its codes at the first VI: record from a few frames on.
        r = subprocess.run([H64TEST, '--rom', h64roms.find(c['rom']), '--load-state', os.path.join(STATES, c['state']),
                            '--more-frames', '1'], capture_output=True, text=True, errors='replace')
        m = re.search(r'\[state\] loaded: frame (\d+)', r.stdout)
        skip = 4
        first = int(m.group(1)) + skip if m else 0
    cmd = [H64TEST, '--rom', h64roms.find(c['rom']), '--hle', '--ws-patch' if a.ws_patch else '--ws-auto' if a.ws_auto else '--keep-offscreen', '--load-state',
           os.path.join(STATES, c['state']), '--more-frames', str(a.frames + 2 + skip), '--rdp-dump', '%d:%d:%s' % (first, a.frames, scene)]
    if c['input']:
        cmd += ['--input', c['input'], '--input-after-load']
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    rec = [l for l in (r.stdout + r.stderr).splitlines() if l.startswith('[rtdump]')]
    if a.ws_patch or a.ws_auto:
        if '[ws] widescreen patch: on' not in r.stdout and 'guPerspective at' not in r.stdout:
            return '%-16s no widescreen patch for this cartridge' % c['name']
        if a.ws_patch:   # the automatic patch: per view, detected by the HLE (no native mark)
            open(os.path.join(d, 'wsnative.txt'), 'w').write('1')
    if r.returncode or not os.path.exists(scene):
        return '%-16s record failed: %s' % (c['name'], (r.stdout + r.stderr).strip().splitlines()[-1:])
    return '%-16s %s' % (c['name'], rec[-1] if rec else 'recorded')


def record(a):
    all_cases = cases()
    names = a.only or WS_CASES
    todo = [all_cases[n] for n in names if n in all_cases]
    for n in names:
        if n not in all_cases:
            print('%-16s not in tests/states.txt' % n)
    os.makedirs(a.corpus, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for text in ex.map(lambda c: record_one(c, a), todo):
            print(text, flush=True)
    return 0


def load(path):
    from PIL import Image
    import numpy as np
    return np.asarray(Image.open(path).convert('RGB')).astype(np.int16)


def score_pair(p43, p169):
    import numpy as np
    a, b = load(p43), load(p169)
    h = min(a.shape[0], b.shape[0])
    w = min(a.shape[1], CENTRE_W)
    if b.shape[1] < CENTRE_X0 + w:
        return None, None
    ca = a[:h, :w]
    cb = b[:h, CENTRE_X0:CENTRE_X0 + w]
    diff = np.abs(ca - cb).max(axis=2) > THRESH
    sides = np.concatenate([b[:h, :CENTRE_X0], b[:h, CENTRE_X0 + CENTRE_W:]], axis=1)
    lit = sides.max(axis=2) > 16
    res = {'centre': round(100.0 * diff.mean(), 2), 'sides': round(100.0 * lit.mean(), 2)}
    return res, (a[:h], b[:h], diff)


def sheet(path, a, b, diff):
    from PIL import Image
    import numpy as np
    h = a.shape[0]
    out = Image.new('RGB', (a.shape[1] + b.shape[1] + a.shape[1], h), (40, 40, 40))
    out.paste(Image.fromarray(a.astype(np.uint8)), (0, 0))
    out.paste(Image.fromarray(b.astype(np.uint8)), (a.shape[1], 0))
    dm = np.zeros((h, a.shape[1], 3), np.uint8)
    dm[..., 0] = diff[:, :a.shape[1]] * 255
    base = (a.mean(axis=2) * 0.3).astype(np.uint8)
    dm[..., 1] = np.where(diff[:, :a.shape[1]], 0, base)
    dm[..., 2] = dm[..., 1]
    out.paste(Image.fromarray(dm), (a.shape[1] + b.shape[1], 0))
    out = out.resize((out.width // 2, h // 2))
    out.save(path)


def score(a):
    summary = {}
    base = json.load(open(a.baseline)) if a.baseline else {}
    if a.sheets:
        os.makedirs(os.path.join(a.back, 'sheets'), exist_ok=True)
    for d in sorted(glob.glob(os.path.join(a.back, 'cases', '*'))):
        name = os.path.basename(d)
        frames = {}
        last = None
        for p43 in sorted(glob.glob(os.path.join(d, 'ws43_f*.bmp')), key=lambda s: int(re.search(r'_f(\d+)', s).group(1))):
            f = re.search(r'_f(\d+)', p43).group(1)
            p169 = os.path.join(d, 'ws169_f%s.bmp' % f)
            if not os.path.exists(p169):
                continue
            res, imgs = score_pair(p43, p169)
            if res:
                frames[f] = res
                last = imgs
        if not frames:
            print('%-16s no picture pairs' % name)
            continue
        summary[name] = frames
        centre = max(v['centre'] for v in frames.values())
        sides = min(v['sides'] for v in frames.values())
        line = '%-16s centre %6.2f %%  sides %6.2f %%  (%d frames)' % (name, centre, sides, len(frames))
        if name in base:
            oc = max(v['centre'] for v in base[name].values())
            os_ = min(v['sides'] for v in base[name].values())
            line += '   was centre %6.2f sides %6.2f' % (oc, os_)
        print(line)
        if a.sheets and last:
            sheet(os.path.join(a.back, 'sheets', name + '.png'), *last)
    json.dump(summary, open(os.path.join(a.back, 'summary.json'), 'w'), indent=1)
    return 0


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('record')
    r.add_argument('corpus')
    r.add_argument('--only', action='append', default=[])
    r.add_argument('--frames', type=int, default=4)
    r.add_argument('--jobs', type=int, default=3)
    r.add_argument('--ws-patch', action='store_true', help="with the game's 16:9 patch (h64test --ws-patch)")
    r.add_argument('--ws-auto', action='store_true', help='with the automatic guPerspective patch (h64test --ws-auto)')
    s = sub.add_parser('score')
    s.add_argument('back')
    s.add_argument('--baseline')
    s.add_argument('--sheets', action='store_true')
    a = ap.parse_args()
    return record(a) if a.cmd == 'record' else score(a)


if __name__ == '__main__':
    sys.exit(main())
