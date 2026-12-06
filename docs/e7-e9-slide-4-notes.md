# Slide 4 · MPI halo exchange across nodes

The editable slide shows the completed E7 before/after comparison from
`results/tables/e7_summary.csv`. The chart compares blocking and overlap
runtime at 32 ranks × 1 thread with block decomposition, using the median
of five paired repetitions. One-node runs use haskell; two-node runs use
haskell and julia with 16 ranks per node.

## Speaker notes · about 50 seconds

The 32-rank, one-node blocking solver took 2.597 seconds; overlap took
2.723 seconds, so overlap was 4.87% slower there. Across two nodes,
blocking took 3.131 seconds and overlap took 2.690 seconds, a 14.07%
reduction. The paired runs were performed in the same allocation.

At 32 ranks across two nodes, blocking halo time was 0.897 seconds and
overlap wait time was 0.359 seconds. Across the complete verified sweep,
overlap did not improve every configuration: it helped at 8 ranks on both
one and two nodes, at 16 ranks across two nodes, and at 32 ranks across two
nodes. These timers include waiting for neighbours and the two nodes used
TCP, so they also capture communication and placement effects.

The overlap mode posts the row exchange and computes the interior while
those messages are in flight. It then finishes the row exchange, forwards
the corner values with the columns, and updates the boundary. Both modes
passed the same checksum (`0xb8683c550fa95bd6`) before timing. The result
shows that overlap is valuable across nodes, but it is not a universal
speedup: posting and boundary work can offset savings within a one-node
allocation.
