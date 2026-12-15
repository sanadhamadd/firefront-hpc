# Report draft: section 3

Draft by Sanad. Target ≈ 0.75 page with one figure. §2 (Alicia) already explains the model, the hash-based random numbers, the landscape from global coordinates and the checksum; this section only covers how the code is parallelised and how we check it. The optimisations (overlap, tile skipping, load balancing) are described in §7 and the GPU port in §8; here they get one sentence each.

---

## 3. HPC implementation

One C11 code base builds every version: serial, OpenMP, MPI + OpenMP, CUDA and OpenACC (`make`, `make omp`, `make mpi`, `make cuda`, `make acc`). All CPU builds use `-O3 -march=native -ffp-contract=off`, so every version must give the serial checksum bit for bit.

**Shared memory (OpenMP).** The cell update is one loop over the rows with `#pragma omp parallel for schedule(static)`. Each step reads the old grid and writes the new one, so no two threads write the same cell and no locks or atomics are needed. The landscape is filled with the same schedule, so each page is first touched by the thread that later updates it. Threads are pinned one per core (`OMP_PROC_BIND=close`, `OMP_PLACES=cores`).

**Distributed memory (MPI).** The ranks form a Cartesian grid (`MPI_Cart_create`): `--decomp strips` cuts the grid into horizontal strips, `--decomp blocks` uses the near-square grid from `MPI_Dims_create`. Each rank allocates only its block plus a one-cell border and builds its landscape and random numbers from global coordinates (§2), so the split never changes the result. Edge neighbours are `MPI_PROC_NULL`. MPI runs with `MPI_THREAD_FUNNELED` and the OpenMP loop inside each rank, which gives the hybrid version (E3) without a second code path.

**Halo exchange.** Each rank needs the cells of its eight neighbours. To avoid diagonal messages the exchange has two phases of blocking `MPI_Sendrecv`: rows go north and south, then columns, including the halo rows just received, go west and east, so corners arrive through a side neighbour. Columns are sent with an `MPI_Type_vector`, without packing by hand.

*Place Figure here:* `docs/img/halo_exchange.png`. **Caption.** Strips vs blocks: a strip rank exchanges two whole rows; a block rank exchanges four shorter edges in two phases (rows, then columns with the halo rows), so corners arrive without diagonal messages.

**Global operations.** The burnt area is summed with `MPI_Allreduce` only every 50 steps, because each reduction synchronises all ranks. The final checksum and counts take one more `MPI_Allreduce`; an optional picture is gathered on rank 0 with `MPI_Gatherv`.

**Optimisations.** Updating any rectangle of cells is one function, so the overlapped exchange (E7, `--overlap 1`) posts non-blocking messages, updates the interior, waits, then updates the boundary ring. Tile skipping (E8, `--skip-tiles T`) loops over T × T tiles and skips those with no fire nearby. Because that leaves the ranks holding the fire with most of the work, `--rebalance K` (E8b) moves the strip boundaries every K steps so each rank gets the same number of computed tiles; the rows that change owner go in one `MPI_Alltoallv` (§7). The GPU versions (§8) call the same cell function (`src/update.h`).

**Timing.** All ranks start the clock after a barrier at the end of a 10-step warm-up. Each rank times halo exchange, cell updates and reductions separately; the `RESULT` line reports the slowest rank and the compute imbalance (slowest over average). These timers are the profile of §6.

**Correctness.** `make test` checks the model and OpenMP with 1–8 threads against the serial checksum. `make test-mpi` checks that every cell has exactly one owner, the halo exchange including corners, and the checksum on 1–8 ranks with strips, blocks, uneven sizes, the hybrid build and `--rebalance`. On the cluster the build job runs both suites and every timed job checks its checksum before its time is used: all MPI runs gave `0xb8683c550fa95bd6` for 8192². Open MPI's default network layer (UCX) crashed at start-up on two nodes, so all MPI jobs use `ob1` with shared memory and TCP (§4).
