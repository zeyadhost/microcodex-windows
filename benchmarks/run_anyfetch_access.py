import argparse
import re
import subprocess
import time
import os
import json
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from collections import Counter

parser = argparse.ArgumentParser()
parser.add_argument('--start', type=int, default=0)
parser.add_argument('--end', type=int)
parser.add_argument('--out')
parser.add_argument('--merge', action='store_true')
args = parser.parse_args()

all_sites = [x.strip() for x in open('C:/Users/Administrator/repos/anyfetch/bench/sites.txt', encoding='utf8') if x.strip()]
result_dir = Path('C:/Users/Administrator/repos/microcodex/benchmarks/results')
outpath = Path(args.out) if args.out else result_dir / 'anyfetch-access-microcodex.json'
bot = re.compile(r'just a moment|access denied|attention required|pardon our interruption|prove your humanity|verify you are human|are you a robot|security check|security verification|client challenge|not a bot|please enable (js|javascript)|enable javascript and cookies|unusual traffic|request unsuccessful|403 forbidden|please hold a moment|authenticating\.\.\.', re.I)


def judge(t):
    if bot.search((t or '')[:3000]):
        return False, 'bot check'
    if len(t or '') < 500:
        return False, f'only {len(t or "")} chars'
    return True, f'{len(t)} chars'


def one(url):
    st = time.time()
    env = os.environ.copy()
    env['PATH'] = r'C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;' + env.get('PATH', '')
    try:
        cp = subprocess.run(['C:/Users/Administrator/repos/microcodex/build/webfetch-cli.exe', '--max-chars', '200000', url], capture_output=True, text=True, encoding='utf8', errors='replace', timeout=45, env=env)
        read, reason = judge(cp.stdout if cp.returncode == 0 else cp.stderr)
    except Exception as e:
        read, reason = False, str(e)[:60]
    return url, read, reason, time.time() - st


def summarize(rows, started=None):
    times = sorted(x[3] for x in rows if x[1])
    med = times[len(times) // 2] if times else 0
    return {'read': sum(x[1] for x in rows), 'completed': len(rows), 'total': len(all_sites), 'median': med, 'seconds': (time.time() - started) if started else 0, 'rows': rows}


def atomic_write(path, data):
    tmp = path.with_suffix(path.suffix + '.tmp')
    tmp.write_text(json.dumps(data, ensure_ascii=False), encoding='utf8')
    os.replace(tmp, path)


if args.merge:
    rows = []
    for chunk in sorted(result_dir.glob('anyfetch-access-chunk-*.json')):
        rows.extend(json.loads(chunk.read_text(encoding='utf8'))['rows'])
    rows.sort(key=lambda row: all_sites.index(row[0]))
    out = summarize(rows)
    atomic_write(outpath, out)
    print('microcodex: read', out['read'], 'of', len(rows), 'median', round(out['median'], 2))
    print(Counter(x[2].split()[0] if not x[1] else 'read' for x in rows).most_common(8))
    raise SystemExit

end = args.end if args.end is not None else len(all_sites)
sites = all_sites[args.start:end]
st = time.time()
rows = []
with ThreadPoolExecutor(min(15, len(sites))) as ex:
    futures = [ex.submit(one, url) for url in sites]
    for fut in as_completed(futures):
        rows.append(fut.result())
        print(len(rows), '/', len(sites), flush=True)

out = summarize(rows, st)
atomic_write(outpath, out)
print('microcodex chunk: read', out['read'], 'of', len(rows), 'median', round(out['median'], 2), 'seconds', round(time.time() - st, 1))
