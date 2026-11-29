# Changes from upstream woodysoil/XenblocksMiner

TreeMiner is a fork of woodysoil/XenblocksMiner (MIT, declared in upstream README §License).
Protocol knowledge additionally derives from reading jacklevin74/xenminer (unlicensed — **no code
copied from it, ever**) and ops lessons from JozefJarosciak/xgpu (no code copied).

Kernel policy (Phase 1): `src/kernelrunner.cu` and all hashing-path files carry **zero diffs**
on the NVIDIA path — the AMD/ROCm backend adds compile-time branches only, so every
NVIDIA build still preprocesses to the upstream kernel (see the ROCm entry below).

## Change log

- Added `sqlite3` to vcpkg.json (journal dependency).
- Added `src/treeminer/Types.h` — shared journal/submitter contract types.
- `src/journal/` — durable WAL-mode SQLite FindJournal (journal-first invariant); 11-test
  unit suite.
- `src/submit/` — ResponseClassifier, CircuitBreaker, DrainScheduler, SubmissionManager,
  HttpTransport replacing the upstream in-RAM closure queue; 4 unit suites (200+ checks)
  plus a gpage.py-faithful mock server with fault injection (`tests/mockserver/`).
- **Journal-first integration** (`main.cpp`, `DifficultyManager.*`, `MineUnit.cpp`,
  root `CMakeLists.txt`): submit callback now journals the find durably and wakes the
  SubmissionManager; the upstream `BlockSubmitter` worker thread is no longer started
  (its retry loop dropped finds after 5 tries / 10 no-responses). Block counters count
  journaled finds. Difficulty poller feeds `SubmissionManager::observeDifficulty` via
  `globalDifficultyObserver`. `MineUnit` no longer drops XUNI matches when the local
  clock says the window closed mid-batch — the journal parks them instead. Journal db:
  `treeminer-journal.db` in the working directory.
- **Immutable payload capture** (`src/treeminer/PhcAssembler.h`, `MiningCommon.h`,
  `MineUnit.cpp`, `main.cpp`): the PHC string is assembled once at discovery from the batch's
  actual `memory_cost` (now passed through `SubmitCallback`); both CPU Argon2 re-hashes are
  deleted. Fixes upstream's stale-difficulty silent drop (`main.cpp:371-381`) and removes
  ~2 wasted CPU Argon2id runs per find. Salt encoding rule validated against the documented
  legacy salt value.
- **Collision-safe keygen** (`RandomHexKeyGenerator.h`): `mt19937_64` seeded from 256 bits of
  OS entropy + clock + per-instance counter, replacing the single-32-bit-seed `mt19937`.
- **VRAM-pool release on difficulty change** (`ComputeBackend.h`, `CudaBackend.*`,
  `MineUnit.cpp`, `main.cpp`): on a difficulty drop the retained kernel pool starved the
  free-memory estimate, producing a `batch=0` → "Not enough memory" hot spin (observed live:
  46M log lines, mining idle). The backend now releases its buffers and re-measures before
  giving up, and `runMineLoop`'s non-fatal exit backs off 5 s instead of spinning.
- **Persistent difficulty cache** (`DifficultyManager.*`, `main.cpp`): every successful
  difficulty sample is written to `difficulty.cache` (write-then-rename) and seeds
  `globalDifficulty` at startup. Upstream boots at the hardcoded 42069 fallback until the
  server answers — during a server outage that meant mining indefinitely at ~50x the real
  difficulty (observed live: 1.9 kH/s effective vs 92 kH/s at the true difficulty of 1100).
- **Difficulty margin — mining with headroom** (`src/treeminer/MarginPolicy.h`,
  `src/submit/MarginPolicy.cpp`, `SubmissionManager.*`, `MiningCommon.*`, `MineUnit.cpp`,
  `main.cpp`, `StatReporter.cpp`): the server rejects only when the baked-in m is strictly
  below the difficulty *current at submit time*, so a find mined with headroom survives a
  difficulty rise that occurs while it sits in the journal. New `effectiveMiningDifficulty()`
  = `globalDifficulty + globalDifficultyMargin` is the single value the batch sizer, the
  kernel request, and the `m=` in the PHC string all read; a margin change breaks the mine
  loop so the unit rebuilds at the new cost. Three modes (`off` default / `fixed` / `auto`)
  via `difficulty_margin_mode`, `difficulty_margin`, `difficulty_margin_max` in `config.txt`
  or `--difficultyMargin*` flags. **Auto** costs nothing while healthy (breaker closed and
  journal drained) and ramps one step per 300 s of outage, capped — one step per server
  adjustment period, because `manage_difficulty2.py` raises difficulty by at most +1000 KiB
  per 300 s tick, making the ramp track worst-case rise exactly rather than by guesswork.
  Headroom is paid for in hashrate (m IS the Argon2 memory cost), which is why it is off by
  default and zero while healthy.
- **First-observation un-park** (`SubmissionManager::observeDifficulty`): un-parking was
  gated on a strict difficulty *decrease*, but a freshly started process has no previous
  observation to compare against — so records parked before a restart stayed parked even when
  already valid at the current floor, waiting for a later decrease that may never come while
  difficulty trends upward. The first observation of a process now un-parks too. Found by
  reading the code, then reproduced in `tests/chaos/`.
- **Stats: margin and accepted-yield** (`MiningCommon.h` `TreeminerStats`, `StatReporter.cpp`):
  `/stats` now reports `marginInEffect`, `effectiveDifficulty`, `marginMode`, `serverState`,
  `outageMs`, `drainRatePerSecond` and the journal state counts, plus `acceptedYieldRatio` /
  `acceptedYieldHashrate` beside raw hashrate — raw H/s flatters a miner that is parking or
  losing finds. Yield is computed over *resolved* finds only, so an in-progress drain does not
  read as loss, and is reported as null (not 0%) until something resolves. The provider is a
  `std::function` set by `main()`, so the stats path keeps no journal/submitter headers and
  never shares fate with the submitter thread.
- **Chaos gate: difficulty rise during outage** (`tests/chaos/`): PLAN §6 case 3 as an
  automated CTest target driving the real `FindJournal` (SQLite on disk) and the real
  `SubmissionManager` against a scripted `gpage.py`-faithful server, with injected clocks so a
  multi-hour outage runs in milliseconds. Covers: outage → finds durable and breaker open;
  +3000 rise → 401 → `ParkedDifficulty` (never dead, never quarantined); fall → un-park →
  drain → `/get_block`-confirmed `Acked`; the same run under auto margin, where the headroom
  find clears the risen floor outright; and parked finds surviving a process restart.
- **XUNI head-of-line blocking fix** (`IFindJournal::fetchEligibleOfKind`, `FindJournal.*`,
  `SubmissionManager::submitStep_`, `FakeJournal.h`): the drain used to take ONE mixed
  oldest-first `LIMIT fetch_limit` slice of Pending rows. XUNI is journaled Pending whenever
  found — including outside the :55–:05 window, when it is not submittable — so 16+ queued
  XUNI ahead of a XEN11 backlog produced a slice with nothing selectable: the drain reported
  Idle and submitted NO XEN11 until the next window (up to ~50 min) against a healthy server.
  Symmetrically, a XEN11 backlog deeper than the slice hid any window-closing XUNI from the
  preemption rule. The step now fetches per kind (XUNI only while the window is open) and
  lets DrainScheduler prioritize over what actually exists. Regression tests cover both
  starvation directions (`test_submission_manager.cpp`) plus the SQL filter semantics
  (`FindJournalTests.cpp: fetch_eligible_of_kind`).
- **Fallback sink — journal write failures no longer drop finds** (`src/journal/FallbackSink.*`,
  `main.cpp`, `tests/unit/journal/FallbackSinkTests.cpp`): the one remaining hole in the
  journal-first invariant was `FindJournal::append()` throwing (SQLITE_BUSY past the 5 s
  timeout, stale lock, WAL corruption, quota) — the find was logged and dropped. Now it falls
  into an append-only fsync'd JSONL sink (`<journal_path>.fallback.jsonl`, mode 0600, pure
  std, no new deps in the journal lib) whose failure domain is deliberately disjoint from
  SQLite's; the next boot drains the sink back into the journal before recovery (idempotent
  by UNIQUE key, malformed lines skipped and counted, file renamed to `.imported` after a
  clean pass, left in place for retry otherwise). Honest limit, stated in the header: the
  sink shares the disk with SQLite, so total-disk death still loses the find — both failures
  together now log at the loudest severity. 5-case unit suite drives the real FindJournal.
- **Fallback sink — find-loss fixes** (`src/journal/FallbackSink.*`, `main.cpp`,
  `tests/unit/journal/FallbackSinkTests.cpp`), superseding the import/archive details above:
  (1) the sink is no longer drained only at boot — a `FallbackImporter` thread re-imports it
  every 30 s while anything is on disk (backing off to 4 min while the journal keeps
  refusing) and immediately after any successful journal write, so a find captured during
  an SQLite outage is submitted while its difficulty is still current instead of weeks
  later at the next restart; (2) whole-record appends are serialised (process-wide lock plus
  `flock`), a torn tail no longer swallows the next record, and an import first renames the
  sink to `<sink>.importing.<stamp>` so a record appended during an import can never land in
  a file that is about to be archived; (3) archives are never deleted or overwritten — each
  pass archives to `<sink>.imported.<UTC stamp>` — and malformed lines are copied to
  `<sink>.malformed.<stamp>`, reported at error level, and make the pass not clean;
  (4) `append()` fails if the parent-directory fsync of a newly created sink fails (retried
  on every later append), so "captured" means durable. Suite is now 13 cases (12 on Windows).
  Not ported to `rust/` yet.
- **Configurable journal path** (`main.cpp`): PLAN §5's `journal_path` config key implemented —
  `journal_path` in `config.txt` or `--journalPath` on the command line; default unchanged
  (`treeminer-journal.db`, CWD-relative) for drop-in compatibility. Startup now logs the
  RESOLVED absolute journal path: a miner launched from an unexpected working directory
  (systemd `WorkingDirectory`, HiveOS wrappers) silently opened a fresh empty journal and
  stranded every previously queued find in the orphaned file — the log line turns that
  from a mystery into an instant diagnosis, and the config key removes the hazard.
- **LAN-reachable local console** (`LocalServer.*`, `main.cpp`): the read-only miner
  dashboard listens on `0.0.0.0:42069` by default so operators can open it from any
  device on their network (all routes are read-only stats; no keys or secrets served).
  `--dashboard-bind 127.0.0.1` / the `dashboard_bind` config key restore a private
  console. IP literals are validated at startup, IPv6 browser URLs are bracketed, and
  the startup message prints the actual reachable LAN URL, not the bind address.
- **Crash hardening (live segfaults Aug 12–13):** TUI and ConsoleLog no longer write
  `std::cout` unlocked (libc near-null deref under `--display terminal`); SIGINT/SIGTERM
  only flip `running` (Crow/`cv` from the handler was async-signal-unsafe); dashboard
  thread is joined on shutdown instead of detached; file logger uses `localtime_r`.
- **CUDA 13 toolchain + GPU first-blocks re-enabled** (`HashApiTypes.h`, `MineUnit.cpp`,
  CUDA 13 build lane): the invalid-digest bug that forced GPU first-blocks OFF
  (commit `12e241c`) was an **nvcc 11.5 miscompilation**, not a kernel logic error — a
  line-by-line RFC trace found no UB, and the identical kernel built with CUDA 13.3
  matches the CPU reference on real sm_86 hardware and passes live server verification
  (XUNI accepted HTTP 200). `kGpuFirstBlocksEnabled = true` again; the startup CPU/CUDA
  self-test exercises this exact flag and refuses to mine on mismatch, so a regressive
  toolchain fails closed at launch instead of mining unsubmittable finds. Side effect:
  host CPU load roughly halves (first-block hashing returns to the GPU), which matters on
  this rig — sustained CPU load correlates with the Aug 13–14 host reset storm. The
  CUDA 13 lane is single-compiler (system g++-11 for host and device host-code), killing
  the nvcc-11.5 g++-10 split and the `XENBLOCKS_STATIC_LIBSTDCXX=OFF` escape hatch.
- **Operator deploy kit** (`deploy/`): systemd unit (journal-first flags, `Restart=always`,
  `--display logs` enforced, core dumps enabled), boot fallback supervisor, GPU
  persistence/power-limit unit, crash diagnosis + hardware-guard scripts, and an
  unattended-upgrades blacklist (`51-treeminer-no-auto-driver`) so NVIDIA driver/kernel
  updates are deliberate operator actions — an automatic 2 AM driver swap mid-mining
  (2026-08-11) preceded the reset storm and the NVML mismatch that broke `nvidia-smi`.
- **Multi-warp occupancy experiment (default OFF):** `argon2_kernel_oneshot` can pack N
  independent hashes per CUDA block (`--warpsPerBlock` / Hash API `warps_per_block`, 1–16).
  Default remains Woody's one-warp-per-block launch. N>1 is fail-closed at startup via
  `runWarpsPerBlockGolden` (same first-blocks, warps=1 vs N must match). Do not enable on
  the live `treeminer.service` until `scripts/occupancy_canary.sh` is green on that box.
- **GPU-free kernel enablers:** host-generated indexed-half ref table
  (`--precomputedRefs`, default off; separate `argon2_kernel_oneshot_precomputed` kernel),
  committed CPU first-block 2 KiB goldens (`tests/unit/hashapi/goldens/`), skip-bad-GPU
  (`cudaErrorNoKernelImageForDevice` skips that card instead of killing the process),
  toolkit PTX fallback when local CC exceeds nvcc max, and a host hit-buffer ownership
  model for device-side finalize (`HostHitBuffer` — not wired into the kernel yet).
- **AMD ROCm backend** (`src/gpu/GpuRuntime.h`, `src/gpu/GpuTelemetry.*`, `CMakeLists.txt`,
  `CMakePresets.json`, `kernelrunner.cu`, `StatReporter.cpp`, `HashApiTypes.h`,
  `main.cpp`): the miner now builds for AMD cards through HIP, selected with
  `-DTREEMINER_GPU_BACKEND=HIP`. NVIDIA remains the default and its build is unchanged —
  `GpuRuntime.h` maps the ~25 CUDA runtime calls onto their HIP equivalents only when
  `TREEMINER_GPU_HIP` is defined, and every kernel-level difference is behind the same
  guard. Three real differences: (1) an Argon2 lane is 32 threads but gfx9/CDNA wavefronts
  are 64, so shuffles are pinned to an explicit 32-lane width (`TM_SHFL`/`TM_SHFL_XOR`)
  instead of relying on the implicit warp width; (2) the hand-written PTX `g()` cannot be
  assembled by the AMD compiler, so ROCm uses the existing C++ `g1()` form; (3) power and
  utilization come from ROCm SMI rather than NVML, behind a vendor-neutral
  `gputelemetry::TelemetrySession` (optional — a missing ROCm SMI only disables those
  gauges). `kGpuFirstBlocksEnabled` stays `false` on ROCm until the first-blocks kernel is
  confirmed against the CPU reference on real AMD hardware; the startup CPU/GPU self-test
  probes it and reports the result either way, and still refuses to mine on mismatch.
  gfx targets are auto-detected via `amdgpu-arch`/`rocminfo` with a fat-binary fallback.
  Verified on an RX 7900 XTX (gfx1100, ROCm 7.2): startup CPU/GPU self-test passes on both
  first-block paths, `hash-one` digests match the CPU reference byte for byte, 27/27 CTest
  suites pass, and the miner sustains ~5.2 kH/s at difficulty 42069 / ~3.3 kH/s at 60000.
  Kernel also compiles clean for gfx906/gfx90a/gfx942/gfx1030.
- **GPU first-blocks decided per device, not per build** (`MiningCommon.*`, `MineUnit.cpp`,
  `main.cpp`): `kGpuFirstBlocksEnabled` is now only the default. The startup self-test
  already probed the GPU first-blocks path; it now records the verdict per device and
  `MineUnit` reads it when building each batch. A device that matches the CPU reference
  uses the fast path; one that does not keeps first blocks on the CPU rather than being
  trusted on a build-time guess. NVIDIA behaviour is unchanged (the constant is `true`, the
  self-test gates mining on it, a mismatching device is still skipped).
- **ROCm VRAM headroom** (`hashapi/HashApiTuning.cpp`): ROCm satisfies an over-large device
  allocation from host (GTT) memory instead of failing it, so the batch estimator's 100 MiB
  cushion silently produced a pool that ran across PCIe — measured at difficulty 60000 on a
  24 GiB gfx1100, batch 410 held 3.1 kH/s and batch 415 collapsed to 0.5 kH/s
  (`--auto-batch-size` picked 415 and got 0.2 kH/s). The HIP path now reserves at least
  1 GiB or 1/16th of free VRAM; auto-batch selects 391 and holds 3.3 kH/s. CUDA is unchanged.
- **Buildable without vcpkg** (`flake.nix`, `CMakeLists.txt`, `src/journal/`, test CMake):
  dependency lookups accept the upstream CMake config or pkg-config files alongside vcpkg's
  `unofficial-*` exports (argon2, SQLite, Crypto++, secp256k1). `flake.nix` provides a ROCm
  dev shell with the HIP toolchain and every library the miner links.
- (planned) Strip/disable MQTT, marketplace, and telemetry paths in the Phase 1 default binary.
- **Rust host protocol crate** (`treeminer/rust/crates/treeminer-protocol`): 1:1 port of
  `ResponseClassifier`, `PhcAssembler` (unpadded PHC base64), `MarginPolicy`, and
  `xuniWindowAt`. Zero GPU, `unsafe_code` denied in protocol/journal/submit. C++ miner is
  unchanged; the orchestrator crate replaces remaining host code behind the current process.
- **Rust journal crate** (`treeminer/rust/crates/treeminer-journal`): 1:1 port of
  `FindJournal` + `FallbackSink`. Same schema, WAL + `synchronous=FULL`, journal-first
  COMMIT, JSONL fallback with fsync. 17 unit tests port the C++ journal suites. Not wired
  into `xenblocksMiner` yet.
- **Rust submit crate** (`treeminer/rust/crates/treeminer-submit`): 1:1 port of
  `CircuitBreaker`, `DrainScheduler`, and `SubmissionManager`. Transport is a trait (no
  cpr/Crow). Tests drive `run_once` with injectable clocks; a Tokio current-thread worker
  hosts the drain loop. Same pending/acked/parked/dead state machine, lying-200
  confirmation, and fatal journal-error boundary. Not wired into `xenblocksMiner` yet.
- **Rust hash crate** (`treeminer/rust/crates/treeminer-hash`): C ABI around Hash API
  `hash-batch` (`src/hashapi/treeminer_hash.h`). Cargo tests link a C stub; production
  `treeminer_hash.cpp` dispatches to `CpuHashBackend` / `CudaHashBackend` (kernel stays
  `kernelrunner.cu`). Validation and matching ported 1:1. Optional CMake target
  `treeminer_hash` (`-DTREEMINER_BUILD_HASH_FFI=ON`, default OFF) builds
  `libtreeminer_hash.so` for Rust `--features cuda`. That library is **not** linked into
  `xenblocksMiner`.
- **Rust orchestrator crate** (`treeminer/rust/crates/treeminer-orchestrator`): host process
  that replaces the *role* of `main.cpp` for journal-first capture, recover, drain, and
  Hash API CLI (`hash-one` / `hash-batch`). Binary `treeminer` now also has a
  journal-first `mine` loop (hash-batch → capture → drain) using the hash FFI stub
  in Cargo tests. `--features cuda` is the GPU canary (`mine --backend cuda --donotupload`
  on a separate journal). HTTP via `std::net` (not cpr/ureq); config.txt + argv without Boost;
  no Crow/TUI FFI. Live GPU process stays `xenblocksMiner`. Not wired into systemd.
- **Wrong-difficulty guard** (`src/submit/SubmissionManager`, council review 2026-11): three
  gates in front of every `/verify`, because the pool operator bans addresses that sustain
  wrong-difficulty submissions. (1) Hard floor `--minSubmitDifficulty` (default 10000, 0
  disables): a find below it is parked locally and never sent, whatever was last observed.
  (2) Freshness: an observation older than 3 s triggers `GET /difficulty` before the submit;
  a failed refresh means no submit. (3) Hold: a wire 401 "difficulty too low", or any
  unrecognized 401, pauses all submissions for 60 s, doubling per consecutive 401 up to 1 h,
  reset by an accepted submit. `/stats` gains `wire_difficulty_401_total`,
  `floor_blocked_total`, `difficulty_refreshes_total`, `difficulty_refresh_failures_total`
  and `wire_401_hold_remaining_ms` under `submissions`.
- **Recent hashrate and windowed yield** (council review 2026-11): `treeminer::RollingRate`
  (`src/treeminer/RollingRate.h`) tracks each stream's rate over the last 60 s. `/api/rig`
  `hashrate` / `total_hashrate` / `gpu_hashrate` now report that recent rate, with the
  since-start figure under `average_hashrate`; `/stats` adds `recentHashrate` (top level and
  per stream) and drops streams silent for 2 minutes. `acceptedYieldRatio` covers finds found
  in the last 7 days (`FindJournal::outcomesSince`), with the old all-time figure under
  `acceptedYieldRatioLifetime`. `submissions.server_rejection_rate_pct` counts only what the
  server actually refused.
