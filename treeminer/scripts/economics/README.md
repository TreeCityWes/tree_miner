# Mining economics report

Run with Python 3.10+, NVIDIA SMI, the local miner API on port 42069 and read access to the journal. The output directory must already exist. Use a private directory outside the checkout.

```sh
python3 report.py /path/to/treeminer-journal.db ~/economics.html --supply 12 --delivery 8
python3 -B -m unittest test_report
```

Both example rates are in cents per kWh. Use the marginal supply and delivery rates on your bill, including variable riders and tax. Omit fixed charges you would pay anyway. Update estimates when rates change. The tests also need Node.js.

Each invocation replaces the HTML file atomically. Reopen it to see new readings. Schedule the command at five-minute intervals for regular snapshots. Do not publish the generated report. It contains aggregate production data. Payout and wall energy entries are temporary browser inputs.

Confirmations are counted by UTC confirmation time for the configured wallet. A single instantaneous board-power sample per GPU gives a constant-load projection. Rates are summed across streams. Check the device indices if using remapped GPUs. For income after electricity, enter actual wall energy and realized USD payouts from the same period. Other operating costs are excluded.
