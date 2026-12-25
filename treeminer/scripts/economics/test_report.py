from pathlib import Path
import sqlite3
import subprocess
from tempfile import TemporaryDirectory
import unittest

from report import collect, publish
from datetime import datetime, timezone


class ReportTest(unittest.TestCase):
    def test_window_and_privacy(self):
        with TemporaryDirectory() as tmp:
            path = Path(tmp)/'finds.db'
            db = sqlite3.connect(path)
            db.execute('CREATE TABLE finds(kind,status,confirmed_at,account)')
            db.executemany('INSERT INTO finds VALUES (?,?,?,?)', [
                ('XEN11','Acked','2026-01-01T00:00:00Z','walletABC'),
                ('XUNI','Acked','2026-01-01T23:59:59Z','walletabc'),
                ('XUNI','Pending','2026-01-01T12:00:00Z','walletabc'),
                ('XUNI','Acked','2026-01-02T00:00:00Z','walletabc'),
                ('XUNI','Acked','2026-01-01T12:00:00Z','other')])
            db.commit()
            db.close()
            rig = dict(identity=dict(address='walletabc'),
                       gpus=[dict(index=0,hashrate=500)]*2,
                       engine=dict(ready=True,total_hashrate=1000))
            data = collect(path, datetime(2026,1,2,tzinfo=timezone.utc), rig, {0:120})
            self.assertEqual(data['hourly'], [1]+[0]*22+[1])
            self.assertEqual(data['counts'], {'XEN11':1,'XUNI':1})
            self.assertEqual(data['cards'], [dict(index=0,rate=1000,watts=120)])
            output = Path(tmp)/'index.html'
            publish(data,output)
            self.assertNotIn('walletabc',output.read_text().lower())
            self.assertEqual(output.stat().st_mode & 0o777, 0o600)

    def test_calculation(self):
        page = Path(__file__).with_name('report.html').read_text()
        js = page[page.index('function economics'):page.index('function update')]
        subprocess.run(['node','-'],text=True,check=True,input=js+"""
          const assert=require('assert');
          const rig={cards:[{watts:150},{watts:150}],ready:true};
          const gpu=economics(rig,12,8,null,3);
          assert(Math.abs(gpu.cost-1.44)<1e-8);
          assert.strictEqual(gpu.net,null);
          assert.strictEqual(economics(rig,12,8,10,0).net,-2);
          assert.strictEqual(economics(rig,12,8,10,5).net,3);
          assert.strictEqual(economics(rig,null,8,10,5).net,null);
          rig.cards[0].watts=null;
          assert.strictEqual(economics(rig,12,8,null,2).cost,null);
        """)
