"""Render a private, self-contained cost report without changing the live miner."""
import argparse
from collections import defaultdict
from contextlib import closing
from datetime import datetime, timedelta, timezone
import json
import math
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
from urllib.request import urlopen


def collect(journal, now, rig, power):
    start = now - timedelta(hours=24)
    hourly = [0] * 24
    totals = {'XEN11': 0, 'XUNI': 0}
    address = rig['identity']['address']
    if not address:
        raise ValueError('Missing payout address')
    with closing(sqlite3.connect(journal.resolve(strict=True).as_uri()+'?mode=ro',
                                uri=True, timeout=2)) as db:
        # confirmed_at, not found_at, determines the acceptance window.
        rows = db.execute("""SELECT kind, confirmed_at FROM finds
            WHERE status='Acked' AND confirmed_at >= ? AND confirmed_at < ?
            AND account = ? COLLATE NOCASE""",
            (start.strftime('%Y-%m-%dT%H:%M:%SZ'), now.strftime('%Y-%m-%dT%H:%M:%SZ'), address))
        for kind, timestamp in rows:
            if kind not in totals:
                continue
            stamp = datetime.fromisoformat(timestamp.replace('Z', '+00:00'))
            idx = int((stamp-start).total_seconds() // 3600)
            if 0 <= idx < 24:
                totals[kind] += 1
                hourly[idx] += 1
    rates = defaultdict(float)
    for stream in rig['gpus']:
        rates[int(stream['index'])] += stream['hashrate']
    cards = []
    for index, rate in sorted(rates.items()):
        watts = power.get(index)
        cards.append(dict(index=index, rate=rate, watts=watts))
    return dict(at=now.isoformat(), hourly=hourly, counts=totals, cards=cards,
                ready=rig['engine']['ready'], rate=rig['engine']['total_hashrate'])


def gpu_power():
    result = subprocess.check_output(['nvidia-smi','--query-gpu=index,power.draw',
                                      '--format=csv,noheader,nounits'], text=True, timeout=5)
    power = {}
    for row in result.splitlines():
        index, value = row.split(',')
        try:
            watts = float(value)
        except ValueError:
            continue
        if math.isfinite(watts) and watts > 0:
            power[int(index)] = watts
    return power


def publish(data, output):
    template = Path(__file__).with_name('report.html').read_text()
    payload = json.dumps(data, allow_nan=False).replace('<', r'\u003c')
    with tempfile.NamedTemporaryFile('w', dir=output.parent, delete=False) as f:
        temp = Path(f.name)
        try:
            f.write(template.replace('__DATA__', payload))
            f.flush()
            os.fsync(f.fileno())
        except BaseException:
            temp.unlink()
            raise
    try:
        temp.replace(output)
    finally:
        temp.unlink(missing_ok=True)


if __name__ == '__main__':
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('journal', type=Path)
    args.add_argument('output', type=Path)
    args.add_argument('--supply', type=float)
    args.add_argument('--delivery', type=float)
    args.add_argument('--rate-note', default='Verify both rates against your current bill.')
    opts = args.parse_args()
    with urlopen('http://127.0.0.1:42069/api/rig', timeout=4) as response:
        rig = json.load(response)
    data = collect(opts.journal, datetime.now(timezone.utc).replace(microsecond=0), rig, gpu_power())
    data.update(supply=opts.supply, delivery=opts.delivery, note=opts.rate_note)
    publish(data, opts.output)
