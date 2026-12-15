# FireFront-HPC: parallel wildfire spread simulation

**Group 01 · Part 2 final report** — Sanad Hamad, Alejandro Serrano Sánchez, Alicia Mueller Reglero, Khadeja Nehad Adel Youssef Abdelazeem, Rodrigo Martínez Casau

Repository: https://github.com/sanadhamadd/firefront-hpc (tag `v1.0-final`). Every number below comes from `results/tables/`; `REPRODUCE.md` lists the commands, modules and job scripts.

## 1. Problem and motivation

FireFront-HPC simulates how a wildfire spreads across a landscape. Spain had one of its worst fire seasons in 2025, and fire-spread forecasts are only useful if they are both fine-grained and fast. Two things make the problem expensive. First, resolution: going from 100 m to 25 m cells multiplies the number of cells by 16, and because the fire needs about 4× more time steps to cover the same distance, the work for the same simulated time grows by about 64×. Second, uncertainty: wind and humidity are not known exactly, so a useful forecast runs hundreds of weather scenarios, not one.

We model the fire as a cellular automaton on a raster grid. Its update is simple and local, like a stencil code, which makes it a clean test case for the HPC techniques of this course: thread parallelism, domain decomposition, halo exchange and the balance between computation and communication.

**Size of the problem.** Our test case is an 8192 × 8192 grid (67 million cells of 25 m, a 205 × 205 km area) for 400 time steps: about 27 billion cell updates and 0.67 GB of data. The serial program needs 82 s for it. All of Spain at 25 m would be about 8 × 10⁸ cells per scenario.

**Expected challenges.** (1) A halo exchange every step with small messages (one 8192-cell row is 8 KB), so latency and the choice of decomposition matter. (2) A branch-heavy kernel: each cell checks eight neighbours with data-dependent branches, which limits vectorisation. (3) Irregular work: the fire covers only a few percent of the grid. (4) Results must be identical for any number of threads or ranks, on a shared cluster where timings are noisy.

**Success criteria** (set in the proposal). Every parallel version reproduces the serial result bit for bit; all experiments can be rerun from `REPRODUCE.md`; the main bottleneck is explained with timer or counter evidence; and, as a performance goal, at least 60 % parallel efficiency on 32 cores.

## 2. Application architecture

**Model.** Every cell holds a state byte (unburnt; burning for 1…B steps; or burnt), a fuel load and an elevation. At each step, every burning neighbour *d* of an unburnt cell contributes an ignition probability

p_d = min(1, p₀ (1 − H) · fuel · f_wind,d / dist_d · f_slope,d),

and the cell ignites with probability p = 1 − ∏_d (1 − p_d). Here H is the humidity, f_wind = exp(c_w V (cos θ − 1)) is largest when the fire spreads straight downwind (V is the wind speed, θ the angle between the wind and the direction of spread), and f_slope = exp(c_s Δh / (dist · cell size)) favours spread uphill. A burning cell burns for B = 3 steps and then burns out. Defaults: p₀ = 0.8, H = 0.2, wind 6 m/s towards the east, 25 m cells, and a three-cell river with no fuel that acts as a firebreak. Timed runs start the fire at 16 points placed from the seed (`--ignitions 16`), so that a meaningful part of the grid is active.

<figure><img src="../../docs/img/c_fire_front.png"><figcaption>Output of the serial code (400 × 400 cells, one ignition, wind towards the east). The fire spreads mainly downwind and stops at the river (blue).</figcaption></figure>

**Algorithm.** The update is *dense*: every cell is visited at every step, and the new state is written to a second buffer (double buffering), so the result does not depend on the order of the updates. The wind and slope factors are pre-computed in small tables, so the inner loop contains no `exp()` call. Far from the fire, a cell update reads one state byte and the fuel value (4 B) and writes one state byte, about 6 bytes per update; this count is used for the roofline bound in sections 4 and 6.

**Reproducibility by design.** Three choices make the result independent of how the grid is split. (1) Random numbers come from a SplitMix64 hash of (seed, global cell index, step) instead of a random-number stream, so each cell's random draw is the same whichever thread or rank updates it. (2) Fuel and elevation are smooth noise computed from the global cell position and the seed, so each process builds its own part of the landscape without reading a file. (3) The grid has a one-cell border, so the same update loop works for the whole grid or for one rank's block with halo cells. All builds use `-ffp-contract=off`, so the floating-point operations are the same in every version.

**Verification.** At the end of a run, the program computes a checksum: a wrapping 64-bit sum of a hash of (global cell index, final state) over all cells. The sum does not depend on the order of addition, so any split of the grid gives the same value if and only if every cell ends in the same state. Every parallel run must reproduce the serial checksum (`0xb8683c550fa95bd6` for the test case) before its time is used. `make test` also checks plausibility: the same seed gives the same result, burnt cells never decrease, a damp fire goes out, wind pushes the fire downwind and the fire does not cross the river. These are sanity checks, not a physical validation of the model.

**Code structure.** One C11 code base builds the serial, OpenMP and MPI + OpenMP versions (`make`, `make omp`, `make mpi`).

| Component | Role |
|---|---|
| `params.c` | command-line options and defaults |
| `landscape.c` | synthetic fuel and elevation from global coordinates |
| `rules.h`, `rng.h` | wind/slope tables; hash-based random numbers |
| `sim.c` | state grids, the cell update, timers, checksum, snapshots |
| `decomp.c`, `halo.c` | MPI process grid and halo exchange (section 3) |
| `main.c` | time loop, warm-up, the `RESULT` line |

Each run prints one `RESULT key=value` line with the configuration, the timings, the checksum and the git commit. Python scripts in `tools/` parse these lines into CSV tables and plots. A NumPy prototype (`tools/prototype/`) was used to test the rules before the C code.

## 3. HPC implementation

One C11 code base builds every version: serial, OpenMP, MPI + OpenMP, CUDA and OpenACC (`make`, `make omp`, `make mpi`, `make cuda`, `make acc`). All CPU builds use `-O3 -march=native -ffp-contract=off`, so every version must give the serial checksum bit for bit.

**Shared memory (OpenMP).** The cell update is one loop over the rows with `#pragma omp parallel for schedule(static)`. Each step reads the old grid and writes the new one, so no two threads write the same cell and no locks or atomics are needed. The landscape is filled with the same schedule, so each page is first touched by the thread that later updates it. Threads are pinned one per core (`OMP_PROC_BIND=close`, `OMP_PLACES=cores`).

**Distributed memory (MPI).** The ranks form a Cartesian grid (`MPI_Cart_create`): `--decomp strips` cuts the grid into horizontal strips, `--decomp blocks` uses the near-square grid from `MPI_Dims_create`. Each rank allocates only its block plus a one-cell border and builds its landscape and random numbers from global coordinates (§2), so the split never changes the result. Edge neighbours are `MPI_PROC_NULL`. MPI runs with `MPI_THREAD_FUNNELED` and the OpenMP loop inside each rank, which gives the hybrid version (E3) without a second code path.

**Halo exchange.** Each rank needs the cells of its eight neighbours. To avoid diagonal messages the exchange has two phases of blocking `MPI_Sendrecv`: rows go north and south, then columns, including the halo rows just received, go west and east, so corners arrive through a side neighbour. Columns are sent with an `MPI_Type_vector`, without packing by hand.

<figure><img src="../../docs/img/halo_exchange.png"><figcaption>Strips vs blocks: a strip rank exchanges two whole rows; a block rank exchanges four shorter edges in two phases (rows, then columns with the halo rows), so corners arrive without diagonal messages.</figcaption></figure>

**Global operations.** The burnt area is summed with `MPI_Allreduce` only every 50 steps, because each reduction synchronises all ranks. The final checksum and counts take one more `MPI_Allreduce`; an optional picture is gathered on rank 0 with `MPI_Gatherv`.

**Optimisations.** Updating any rectangle of cells is one function, so the overlapped exchange (E7, `--overlap 1`) posts non-blocking messages, updates the interior, waits, then updates the boundary ring. Tile skipping (E8, `--skip-tiles T`) loops over T × T tiles and skips those with no fire nearby. Because that leaves the ranks holding the fire with most of the work, `--rebalance K` (E8b) moves the strip boundaries every K steps so each rank gets the same number of computed tiles; the rows that change owner go in one `MPI_Alltoallv` (§7). The GPU versions (§8) call the same cell function (`src/update.h`).

**Timing.** All ranks start the clock after a barrier at the end of a 10-step warm-up. Each rank times halo exchange, cell updates and reductions separately; the `RESULT` line reports the slowest rank and the compute imbalance (slowest over average). These timers are the profile of §6.

**Correctness.** `make test` checks the model and OpenMP with 1–8 threads against the serial checksum. `make test-mpi` checks that every cell has exactly one owner, the halo exchange including corners, and the checksum on 1–8 ranks with strips, blocks, uneven sizes, the hybrid build and `--rebalance`. On the cluster the build job runs both suites and every timed job checks its checksum before its time is used: all MPI runs gave `0xb8683c550fa95bd6` for 8192². Open MPI's default network layer (UCX) crashed at start-up on two nodes, so all MPI jobs use `ob1` with shared memory and TCP (§4).

## 4. Experimental methodology

**Cluster.** All timed runs ran on the SciTech cluster through Slurm (`sbatch`/`srun`). We used two compute nodes: *haskell*, with 2 × AMD EPYC 9755 (Zen 5, 128 cores each, 2 hardware threads per core), and *julia*, with 2 × AMD EPYC 9745. Each socket is one NUMA domain, and its cores are grouped in 8-core chiplets that each have their own 32 MB L3 cache. The student QOS limits us to 64 CPUs, i.e. **32 physical cores**, at a time, so two-node runs use 2 × 16 cores.

**Software.** GCC 13.2.0 with `-O3 -march=native -ffp-contract=off`; Open MPI 4.1.6 built with the same GCC. Open MPI's default network layer (UCX) crashed at start-up in some two-node runs, so all MPI runs use the `ob1` layer with shared memory within a node and TCP between nodes, on one node too, so that all MPI timings use the same path.

**Workload.** Unless stated otherwise, every run uses the 8192 × 8192 grid, 400 steps, 16 ignition points and seed 42. The first 10 steps are an untimed warm-up, so 390 steps are timed.

**Placement.** OpenMP threads are pinned one per core (`OMP_PROC_BIND=close`, `OMP_PLACES=cores`) on one socket; MPI ranks are bound to cores (`srun --cpu-bind=cores`, `--hint=nomultithread`). Memory is initialised by the threads that use it (first touch); `numastat` confirmed that all pages were on the socket of our cores. One-node runs use haskell; two-node runs use haskell and julia.

**Measurements.** Wall time is measured with a monotonic clock around the timed steps; for MPI runs, after a barrier, and the reported time is that of the slowest rank. From it we derive:

- **speed-up** = serial E1 median (81.95 s) / time, and **parallel efficiency** = speed-up / physical cores;
- **throughput** in million cell updates per second (MCUPS);
- for MPI: the time in halo exchange, in cell updates and in reductions, each as the maximum over the ranks, and the **compute imbalance** (slowest rank's compute time / average);
- **weak-scaling efficiency** = time on 1 core / time on N cores at constant cells per core;
- **memory bandwidth** with the STREAM triad benchmark on the same 32 cores, used as a roofline bound (bandwidth / 6 B per update).

Because phase maxima can come from different ranks, they cannot be added up to give the wall time. The halo time also includes time spent waiting for a slower neighbour.

**Experiments.**

| # | Question | Configurations | Reps |
|---|---|---|---|
| E1 | Baseline | serial, 1 core | 3 |
| E2 | Strong scaling | OpenMP 1–32 threads (+ 64 on hyper-threads); MPI 1–32 ranks | 3 |
| E3 | Hybrid split | 32 cores as 8 × 4, 16 × 2, 32 × 1 ranks × threads; 1 and 2 nodes | 3 |
| E4 | Weak scaling | 1024² cells per core on 1, 4, 16, 32 cores | 3 |
| E5 | Sensitivity: decomposition | strips vs blocks, 1–32 ranks, 1 and 2 nodes | 3 |
| E6 | Sensitivity: grid size | 2048²–16384² at 32 threads, with and without fire spread | 3 |
| E7 | Optimisation | blocking vs overlapped halo exchange, 4–32 ranks, 1 and 2 nodes | 5 pairs |
| E8 | Optimisation 2 | skip tiles with no fire (`--skip-tiles T`): serial, 32 threads, MPI 8–32 ranks; T = 8–128 | 3 |
| E8b | Load balancing | `--rebalance 25` vs fixed strips and blocks, with `--skip-tiles 32`, 8–32 ranks, 1 and 2 nodes | 1 |
| E9 | Profiling | application and MPI timers in every run; `perf stat` attempted (not available on the nodes) | — |
| E10 | Additional technology | OpenACC on 32 CPU cores vs best 32-core CPU run; CUDA built but not timed | 3 |
| — | Memory bandwidth | STREAM triad, 1–32 threads | 3 |

**Repetitions and noise.** Each Slurm job runs one repetition, so repetitions get independent allocations, and every job is limited to 10 minutes. We report the median with the minimum and maximum. Our own timed jobs never ran at the same time (`--dependency=singleton`), but the partition lets other users' jobs share cores (`OverSubscribe=FORCE:2`) and this cannot be turned off; each job therefore logs the load and the other jobs on its node at the start and end. For E7, blocking and overlap run in the same allocation with alternating order, so both modes see the same conditions.

**Limitations.** (1) Slurm chooses which 32 cores a job gets; the first OpenMP jobs got cores 14–45, later ones 0–19 and 21–32, and chiplet boundaries then fall differently, so we only compare runs that used the same core set. (2) Two-node runs use TCP, not the faster UCX path, so they show a pessimistic communication cost. (3) The same two-node configuration (32 ranks, blocks) took 4.56 s in the E5 campaign and 3.13–3.14 s in the later E3 and E7 campaigns, with the same MPI code and transport. We did not identify the cause, so two-node results are compared only within one campaign. Placement and node load matter on one node too: the 32-thread run without skipping took 3.24 s in E2 (cores 14–45, other jobs on the node) but 2.36 s in the E8 campaign (cores 0–31, four whole chiplets, a quiet node); E8 therefore compares before and after only within the same job. (4) The 32-core limit means our largest runs use one eighth of a node.

All commands, module versions and job scripts are in `REPRODUCE.md`; every `RESULT` line carries the git commit of the binary that produced it.

## 5. Results

Results are medians of three runs per configuration. Brackets and figure bars show the observed minimum and maximum.

**E1/E2 · Baseline and strong scaling.** The serial E1 baseline was **81.95 s** [80.69–82.11]. At 32 physical cores, OpenMP took **3.24 s** [3.23–3.25], a **25.3×** speed-up over E1 and **79%** efficiency. Using 64 threads on the same 32 cores raised runtime to 3.50 s [3.49–3.52]. Figure 3 shows the speed-up falling below ideal as the core count rises.

![OpenMP speed-up against serial E1](../../results/figures/speedup_vs_cores.png)

*Figure 3. OpenMP speed-up over E1. The star shows two threads per physical core.*

**STREAM/E6 · Bandwidth and grid size.** STREAM triad reached **68.0 GB/s** [67.4–68.0] on 32 physical cores. At 32 threads, the four E6 grids from 2048² to 16384² had median throughputs of 7,811–8,179 million cell updates/s, a spread of less than 5%. The sweep with fire spread disabled showed the same pattern. Throughput therefore does not depend on whether the grid fits in cache, so the kernel is not limited by memory bandwidth at 32 cores; we could not confirm this with hardware counters because `perf` was not available on the nodes (job 43105).

**E3 · Hybrid split.** With 32 physical cores, the best one-node median was **2.694 s** [2.612–2.801] with 8 ranks and 4 threads per rank. For each fixed split, two nodes took **14.4–23.2% longer** than one. Median halo time rose for all three splits.

**E4 · Weak scaling.** With 1024² cells per physical core, runtime rose from **1.120 s** [1.096–1.316] on one core to **1.895 s** [1.867–2.505] on 32 cores. Figure 4 shows efficiency falling to **59.1%** at 32 cores. Each grid matched its own serial reference checksum.

![Weak-scaling runtime and efficiency](../../results/figures/e4_report.png)

*Figure 4. Median runtime and efficiency at fixed cells per core. Runtime bars show min–max, and dashed lines show ideal scaling.*

**E5 · MPI decomposition.** On one node with 32 ranks, blocks took **2.62 s** [2.58–2.85], versus **2.72 s** [2.62–2.76] for strips. At 32 ranks on two nodes, blocks still had the lower median within E5, at **4.56 s** [4.43–5.66] versus **4.98 s** [4.86–6.02]. On two nodes, both layouts spent about half the runtime in halo exchange, including time waiting for other ranks. E3 was a separate measurement campaign (§4).

## 6. Bottleneck Analysis

We used monotonic application timers to measure the simulation loop and its
MPI exchange, cell update and periodic count reductions. At 400 steps the
first 10 were warm-up. Each phase was summed on each rank and reported as
the maximum across ranks. Compute imbalance is the maximum rank compute
time divided by the average. Phase maxima can occur on different ranks, so
they cannot be stacked to reconstruct wall time.

The completed blocking E5 experiments show that the dominant cost changes
with node count. For 32 single-threaded ranks with block decomposition,
median time increased from 2.62 s on haskell to 4.56 s across haskell and
julia. At that configuration, maximum-rank halo time was approximately
0.29 s on one node and 2.20 s on two nodes. Across the two-node E5 sweep, the
halo-time-to-runtime ratio ranged from 43% to 56%, and compute imbalance rose
to about 1.5 compared with about 1.05 on one node. The count-reduction phase
was much smaller. The independently timed 8-rank julia control was close to
the haskell result (10.72 s versus 10.54 s), so the node CPU difference alone
offers little explanation for the two-node penalty. See
`results/tables/e5_summary.csv`, `results/figures/e5_efficiency_halo.png` and
`results/raw/e5_checks/`.

The two-node jobs used TCP after startup failures with the default UCX PML.
The timers support exposed halo communication and neighbor waiting as a
major two-node bottleneck. They cannot distinguish network transfer time
from waiting for ranks that reach the exchange later. The limited UCX runs
that started were faster at eight ranks, but mixed startup reliability
prevents a controlled sweep across transports. The one-node case spent
most of its time updating cells, and these timers alone cannot determine
whether memory bandwidth or instruction throughput limits that kernel.

Across the verified E7/E9 block-decomposition sweep, exposed communication
was highest across nodes. The medians for 32 ranks on two nodes were 0.897 s
for blocking `t_halo` and 0.368 s for overlap `t_halo`, versus 0.302 s and
0.380 s on one node. The two-node overlap wait was 0.359 s, lower than the
blocking exchange, while overlap interior updates were 5.037 s for 16 ranks
and 2.637 s for 32 ranks. Compute imbalance did not improve consistently:
the overlap median was 1.090 at 32 ranks across two nodes and 1.139 on one
node. Count-reduction maxima remained at or below 0.202 s. One rank-0 `perf`
probe (job 43105) failed because `perf` was not present on the allocated node.
E9 is therefore reported from the all-rank application timers rather than
hardware-counter observations.

## 7. Optimization

The blocking implementation exchanges north/south rows, then east/west
columns that include the newly received rows. We targeted the halo exchange
because E5 showed high exposed communication cost across nodes. The overlap
mode posts receives and sends for the first phase, updates the interior
from the old state into the new state, then waits for the requests. When
there are both row and column neighbors, it posts columns only after rows
arrive, so the columns still forward the diagonal corner cells. It waits
before updating the boundary ring. A narrow block with an empty interior
updates its entire local grid once after communication. MPI calls stay on
the main thread.

Local tests with Open MPI 4.1.6 matched the serial checksum across both
decompositions at 1, 2, 3, 4, 6 and 8 ranks and compared halo cells and
snapshots. The SciTech correctness gate requires both modes to reproduce checksum
`0xb8683c550fa95bd6` before each paired job takes timings. The benchmark
uses the same binary and Slurm allocation for both modes. Execution order
alternates across five repetitions per configuration. The timers distinguish
interior and boundary work, MPI posting, and completion wait. End-to-end
runtime captures any additional OpenMP worksharing and communication
bookkeeping.

The complete checksum-verified SciTech sweep contains five repetitions for
each of seven block-decomposition configurations. At 4 ranks on one node, the
median runtime improved from 19.173 s blocking to 18.420 s overlap (3.93%
reduction, 1.041×). At 8 ranks the improvement was 5.46% on one node and
5.87% across two nodes. At 16 ranks, one-node overlap was 1.17% slower
(4.877 s to 4.934 s), while two-node overlap improved 7.70% (5.599 s to
5.168 s). At 32 ranks, one-node overlap was 4.87% slower (2.597 s to
2.723 s), whereas two-node overlap improved 14.07% (3.131 s to 2.690 s).
The complete range was blocking 18.550–19.237 s versus overlap 17.913–18.893 s
at 4 ranks, and blocking 3.082–3.145 s versus overlap 2.598–2.849 s at
32 ranks across two nodes.

The block layout overlaps the row phase only. Column exchange still
depends on the completed rows. MPI progress during interior work depends
on the runtime and transport. A smaller wait can coexist with unchanged
wall time or a regression if posting and boundary work consume the savings.
Progress polling or independent corner messages are follow-up experiments
if the measured wait remains high.

**Second optimisation: skipping tiles without fire (E8).** E7 attacked communication. The E2 and E6 results point at a different target: throughput does not depend on the grid size, yet in our runs almost all cells are unburnt with no burning neighbour, and the update only copies their state. `--skip-tiles T` cuts each rank's block into T × T tiles and skips every tile that has no burning cell in it or on its one-cell rim. Such cells cannot change and draw no random number, so the result stays bit for bit the same (checksum `0xb8683c550fa95bd6` in all 63 runs). Each before/after pair ran in the same Slurm job or allocation.

The gain is large: the serial run drops from 86.85 s to 1.45 s (**60×**), 32 OpenMP threads from 2.36 s to 0.22 s (10.7×, T = 64), and the fastest configuration, 32 MPI ranks on one node, needs **0.147 s**, 590 times less than the serial run without skipping. The tile size matters: with T = 8 only 0.3 % of the tile updates are computed, but bookkeeping for a million tiles makes the run slightly slower than no skipping at all; T = 64 is best (2.6 % computed); with T = 128, too many quiet cells are computed again (6.7 %).

<figure><img src="../../results/figures/e8_before_after.png"><figcaption>Time without (blue) and with tile skipping (T = 32) for the 8192² problem, median of 3 with min–max; numbers are the speed-ups. Log scale.</figcaption></figure>

**The bottleneck moves.** Once the work is gone, the program no longer scales. With skipping, OpenMP gains only 5× from 1 to 8 threads (1.42 → 0.28 s) and nothing beyond (0.32 s at 16, 0.28 s at 32 threads): about 0.7 ms per step remain, and fixed costs per step (starting the parallel loop, checking every tile, the serial end-of-step bookkeeping) are a large part of it; we did not time them separately. With MPI the speed-up falls as ranks are added (26× at 8, 20× at 16, 16× at 32 ranks, 5× on two nodes), because the fire burns in a few places: the compute imbalance rises from 1.05–1.09 to 1.8, 2.5 and 3.2, and ranks without fire wait in the halo exchange, which grows from 7–21 % to 79–96 % of the run. This confirms hypothesis 4 of the proposal. 

**Third optimisation: load balancing (E8b).** To give back what the imbalance takes, `--rebalance K` moves the strip boundaries every K steps. Each rank counts the work of every row (1 for a computed tile, 0.02 for a skipped one); rank 0 cuts the rows into strips of equal work and, if the busiest rank has more than 5 % above the average, the rows that change owner move in one `MPI_Alltoallv` with their fuel and elevation. The result stays bit for bit the same (all 12 cluster runs gave `0xb8683c550fa95bd6`). On the cluster (jobs 46978–46981, one repetition, `--skip-tiles 32 --rebalance 25`), rebalancing cut the compute imbalance at 32 ranks from 2.45 to 1.32 on one node and from 2.64 to 1.41 on two, and the slowest rank's compute time from 0.109 s to 0.074 s. The total time, however, rose from 0.119 s to 0.345 s on one node: with tile skipping the whole run takes about 0.1 s, so moving up to 16,500 rows in 16 rebalances (0.20 s) costs more than the imbalance it removes. Rebalancing pays only when a run is long compared with one migration — larger grids, more steps or a larger K — so we leave it off by default (`results/tables/e8b_summary.csv`).

## 8. Technology exploration

The same update runs as serial C, OpenMP, MPI, MPI+OpenMP, and, for this section, on a GPU. The GPU port is experiment E10. One kernel advances every cell, the two state grids are swapped on the device, and fuel and elevation are uploaded once. The random number is a hash of the seed, the cell and the step, so the device keeps no generator state. `nvcc --fmad=false` is the same rule as `-ffp-contract=off` on the CPU: the checksum has to match serial bit for bit (`0xb8683c550fa95bd6` on the E1 problem). OpenACC is the second version of that kernel. Because the GPU queue did not run our CUDA job, OpenACC on 32 cores is the measured fallback.

Speed-up is against the serial E1 median, 81.95 s. The fastest one-node CPU result is not OpenMP. It is MPI with 32 ranks in blocks, 2.62 s, 31.3×. A useful GPU time has to beat that, not the serial run. `t_kernel` is the device time of the timed steps. `t_with_copies` adds the single upload and the single download; there is no copy per step.

| Version | Time | Speed-up | Effort | Portability | What limits it |
|---|---:|---:|---|---|---|
| Serial | 81.95 s | 1 | the reference | any C compiler | one core |
| OpenMP, 32 threads | 3.24 s | 25.3× | a parallel loop | OpenMP | memory bandwidth, and the 32-core user cap |
| MPI, 32 ranks, blocks, 1 node | 2.62 s | 31.3× | domain split and halo | MPI | halo latency; two nodes over TCP are slower (4.56 s) |
| Hybrid, 8 ranks × 4 threads, 1 node | 2.69 s | 30.4× | both of the above | MPI and OpenMP | the same halo; overlap does not remove it |
| CUDA, RTX 6000 Ada | not measured | — | one kernel, the rule reused | NVIDIA GPU, CUDA | device bandwidth once the grid is resident; the two copies are extra |
| OpenACC, same GPU | not measured | — | pragmas on that loop | NVIDIA compiler | the same bandwidth, if the compiler keeps the floating-point order |
| OpenACC, 32 CPU cores | 13.13 s | 6.24× | the same source, no GPU | the NVIDIA compiler, no device | the multicore loop did not use the 32 cores well: slower than OpenMP (3.24 s) and than MPI (2.62 s) |

The CPU table is already enough to see the shape of the problem. Past 32 cores on one node the gain is in the halo, not in more threads: hybrid is slightly slower than pure MPI. The only E10 number measured so far is OpenACC on 32 cores of haskell (jobs 36550, 36551, 36552, median of 3, min 13.07 s, max 13.24 s). It reproduces the serial checksum and is 6.24× faster than the serial 81.95 s, but it is five times slower than the best one-node CPU result, 2.62 s. `t_kernel` and `t_with_copies` are the same, because this run never leaves the CPU. The CUDA version is written with the same checksum gate, but it never ran on the cluster: the two Ada GPUs were taken while job 36548 waited, and the build through the course container (`cuda-exec`, merged on 15 Dec) came after our results freeze. Hypothesis 5 is therefore not tested. 

## 9. Conclusions

One C code base runs serial, OpenMP, MPI, hybrid and GPU builds, and every timed run reproduced the serial checksum (`0xb8683c550fa95bd6`). On one node, 32 MPI ranks in blocks were the fastest dense version (2.62 s, 31× the serial 81.95 s); OpenMP reached 25× and the hybrid split 30×.

**Hypotheses.** (1) *Memory bandwidth limits thread scaling:* **not supported** — throughput stays at 7,800–8,200 million updates per second from 2048² to 16384² (E6), below the STREAM bound; hardware counters could not confirm it (`perf` was not available). (2) *Strips beat blocks:* **refuted** — blocks were slightly faster at every rank count (E5). (3) *Overlap gains little without forced progress:* **partly supported** — 6–14 % on two nodes, −5 % to +5 % on one (E7). (4) *Skipping inactive tiles gives the largest speed-up:* **supported** — 60× on one core, 0.147 s on 32 ranks (E8). Load balancing evened the work (imbalance 2.45 → 1.32 at 32 ranks) but cost more than it saved on our 0.1-s runs (E8b). (5) *The GPU wins only if the grid stays resident:* **not tested** — the CUDA build was not timed (§8).

**Bottlenecks.** Two limits remain: the halo exchange between nodes over TCP (efficiency 0.47–0.60 on two nodes) and, once tile skipping removes most of the work, load imbalance (up to 3.2). Overlap addresses the first only partly; `--rebalance` removes most of the second, but only pays when runs are long compared with one row migration (§7). For larger studies, the right layout is one simulation per node and many independent simulations across nodes (EuroHPC plan).

<div class="pb"></div>

## EuroHPC scale-up plan: daily wildfire-spread ensembles for Spain

**Goal.** A fire-spread forecast is only useful if it covers the uncertainty in the weather and in where a fire starts. The goal at scale is a **daily ensemble for mainland Spain at 25 m**: about 1,000 possible ignition points under 20 weather scenarios, i.e. 20,000 simulations per day during the fire season, combined into a map of the probability that each cell burns. Our course runs used one 205 × 205 km grid and 32 cores; this plan takes the measured throughput of that code to a EuroHPC system.

**Target system.** MareNostrum 5 at BSC (Barcelona), a EuroHPC system in Spain. Its general-purpose partition has 112 cores per node (2 × 56-core Intel Xeon), and its accelerated partition has 4 NVIDIA H100 GPUs per node, which our CUDA port could use without changes. LUMI-C (AMD EPYC, 128 cores per node) is closer to our test cluster's CPUs, but LUMI's GPUs are AMD, so the CUDA version would need porting. Node sizes must be checked against the current call documentation.

**Problem size.**

| Quantity | Value | Source |
|---|---|---|
| Area | ≈ 500,000 km² (mainland Spain) | assumption |
| Cells at 25 m | 8.0 × 10⁸ (1,600 per km²) | from the area |
| Memory per simulation | ≈ 8 GB (10 bytes per cell) | from our data layout (§2) |
| Steps per simulation | 2,000 (a fire moves at most one cell per step, so up to 50 km) | assumption |
| Cell updates per simulation | 1.6 × 10¹² | cells × steps |

**Measured throughput.** On our cluster one core performs **312 million cell updates per second** in the MPI version (32 ranks, blocks, one node, efficiency 0.98), the same as the serial code (319 million). Throughput stays at 7,800–8,200 million updates per second on 32 cores for every grid size from 2048² to 16384² (E6), so the kernel is not limited by memory bandwidth at 32 cores and the speed should carry over to a larger grid. We could not confirm this with hardware counters, because `perf` was not available on the nodes (job 43105). Assuming the same speed per core on MareNostrum 5 and 90 % efficiency on a full 112-core node (we measured 0.98 on 32 cores; the rest is an assumption to be checked), one node performs 3.1 × 10¹⁰ updates per second.

**How the work is laid out.** Our results decide the layout:
- **One simulation per socket, MPI ranks inside it.** 8 GB fits easily on one node, so no simulation needs to cross nodes. Inside a node MPI with blocks scaled almost ideally (efficiency 0.94–1.01 up to 32 ranks, E5).
- **The ensemble across nodes.** Simulations are independent, so many nodes run different simulations at the same time and only the final burn maps are combined. This avoids the cost we measured between nodes: efficiency fell to 0.47–0.60 on two nodes, with 43–56 % of the run in the halo exchange (E5). Overlap recovered only 6–14 % of that (E7).
- **Tile skipping on.** Most of the grid is far from the fire. Skipping those tiles made 32 OpenMP threads 10.7× faster with the same result (E8, 2.6 % of tiles computed). The gain shrinks as fires grow, so we budget without it and treat it as savings.

**Node-hour estimate.**

| | Work | Node-hours |
|---|---|---|
| One simulation | 1.6 × 10¹² updates / 3.1 × 10¹⁰ per s = 51 s | 0.014 |
| One day (20,000 simulations) | | **≈ 280** (under 3 h on 100 nodes) |
| One-month pilot (30 days) | | ≈ 8,500 |
| One fire season (120 days) | | **≈ 34,000** |
| Season with tile skipping (assume 5×, measured 10.7×) | | ≈ 7,000 |

At 10 m resolution the work grows 15.6× (6.25× more cells, 2.5× more steps) and a simulation needs about 50 GB, which still fits on one node: about 4,400 node-hours per day, so a season at 10 m would need a much larger allocation.

**Access route.**
1. **Benchmark Access** (≈ 100 node-hours): build with the system's compilers and MPI, check the serial checksum, measure the speed per core and the scaling to 112 cores, test one 8 × 10⁸-cell simulation, and run the CUDA version on one H100 node. This replaces our assumptions with measured numbers.
2. **Development or Regular Access**, depending on size: the one-month pilot (≈ 8,500 node-hours, or less with tile skipping), then a full season (≈ 34,000 node-hours without tile skipping).

**GPU option.** The OpenACC version on CPU cores ran the E1 problem in 13.13 s (E10), but the CUDA version was not measured on our cluster (§8), so we make no GPU estimate. The first Benchmark Access step is therefore one CUDA run on an H100 node: if it beats a 112-core CPU node, the accelerated partition is the better target, with four simulations per node at once.

**Libraries at scale.** Our course code generates its own landscape and writes one checksum, which kept it small and testable. A production run would replace those parts with standard libraries: **GDAL** to read and reproject the real fuel and elevation rasters, **parallel HDF5** (or NetCDF-4) to write the burn-probability maps from all ranks into one file, **Zoltan** or **ParMETIS** for load balancing when a simulation spans many ranks (instead of our one-dimensional `--rebalance`), and **Random123**, a counter-based generator built on the same idea as our hash of (seed, cell, step), so results stay independent of the split. The spread rates themselves would come from the Rothermel model as implemented in the US Forest Service's **Behave** library, not from our simplified rule.

**Risks.**
- **Speed per core on another CPU** is assumed, not measured. Benchmark Access measures it first.
- **Load imbalance with tile skipping:** with MPI the ranks that hold the fire do all the work (imbalance up to 3.2, E8). One simulation per socket with OpenMP tiles, which are handed out dynamically, avoids most of it. For simulations that do span ranks, `--rebalance` moves the strip boundaries with the fire (E8b); it keeps the checksum, but we have not measured its gain on the cluster.
- **Real data:** our landscape is synthetic. Real fuel maps and terrain (e.g. Copernicus land cover, IGN elevation) have to be prepared and split, and the model has to be calibrated against past fires before its maps mean anything.
- **Output:** storing every simulation (0.8 GB of states each) would cost more than computing it, so each node adds its results into one burn-probability map. We did not measure output cost.

**Summary:** A daily Spain-wide ensemble at 25 m (20,000 simulations) needs about 280 node-hours on MareNostrum 5, about 34,000 node-hours for a 120-day fire season, roughly 5× less with tile skipping.

## Reproducibility

Clone the repository at tag `v1.0-final` and follow `REPRODUCE.md`: section 0 is a one-minute local check (`make test`, `make test-mpi`), section 3 the cluster build and correctness gate, section 5 one entry per experiment (E1–E10, E8b) with its job scripts, and section 6 rebuilds every table and figure from the committed logs in `results/raw/`. Each `RESULT` line records the commit, compiler, ranks, threads, timers and checksum of the run.
