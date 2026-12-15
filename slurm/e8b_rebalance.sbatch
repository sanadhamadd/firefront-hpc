#!/bin/bash
# E8b load balancing: does --rebalance give the imbalance from tile skipping back?
# Same problem as E1/E5/E8: 8192 x 8192, 400 steps, 16 ignitions, seed 42, blocking halo
# exchange, one thread per rank, --skip-tiles $TILE. One repetition per job; in it the same
# binary runs three times in the same allocation: blocks (the E8 setting), strips, and
# strips with --rebalance $K. The order turns with the repetition. All three must print
# the E1 checksum. Look at t_total, t_compute, imbalance and t_rebalance.
#
# This script builds nothing: run slurm/build.sbatch first. Submit all configurations
# with slurm/submit_e8b.sh, or one by hand, e.g. 32 ranks on one node:
#   sbatch --nodes=1 --ntasks=32 --ntasks-per-node=32 --nodelist=haskell --export=ALL,REP=1 slurm/e8b_rebalance.sbatch
# The log name is e8b_rebalance_*.out, so tools/plot_e8.py (e8_*.out) does not read it.
#SBATCH --job-name=firefront
#SBATCH --output=results/raw/e8b_rebalance_%j.out
#SBATCH --partition=cpu
#SBATCH --nodes=1
#SBATCH --ntasks=32
#SBATCH --cpus-per-task=1
#SBATCH --hint=nomultithread
#SBATCH --mem=8G
#SBATCH --time=00:10:00
#SBATCH --dependency=singleton
#SBATCH --nodelist=haskell

NX=${NX:-8192}
STEPS=${STEPS:-400}
REP=${REP:-1}
TILE=${TILE:-32}
K=${K:-25}
LAUNCH=${LAUNCH:-srun --cpu-bind=cores}
REFERENCE=0xb8683c550fa95bd6        # E1 checksum for 8192 x 8192, 400 steps, 16 ignitions
if [[ "$NX" != 8192 || "$STEPS" != 400 ]]; then
    echo "this job checks the E1 checksum, so it only runs NX=8192 STEPS=400" >&2
    exit 1
fi

source slurm/job_helpers.sh

module purge
module load OpenMPI/4.1.6-GCC-13.2.0 || exit 1   # not the node's own Open MPI 5.0.7
echo "mpicc: $(command -v mpicc)  mpirun: $(command -v mpirun)"
mpirun --version 2>&1 | head -n 1

# same MPI path as E5, E3, E4 and E7 (UCX crashed at start-up on two nodes, see REPRODUCE.md)
if [ "${MPI_DEFAULTS:-0}" != 1 ]; then
    export OMPI_MCA_pml=${OMPI_MCA_pml:-ob1}
    export OMPI_MCA_btl=${OMPI_MCA_btl:-self,vader,tcp}
    export OMPI_MCA_btl_vader_backing_directory=${OMPI_MCA_btl_vader_backing_directory:-/tmp}
fi
echo "MPI settings: $(env | grep '^OMPI_MCA_' | sort | tr '\n' ' ')"

export OMP_NUM_THREADS=1 OMP_PROC_BIND=close OMP_PLACES=cores

bin=./build/firefront_mpi
if [ ! -x "$bin" ]; then
    echo "$bin is missing: run slurm/build.sbatch first"
    exit 1
fi

echo "rep=$REP tile=$TILE rebalance=$K ranks=$SLURM_NTASKS nodes=$SLURM_JOB_NUM_NODES nodelist=$SLURM_JOB_NODELIST"
node_state start
job_resources
bash tools/capture_env.sh > results/raw/env_${SLURM_JOB_ID}.txt

args=(--nx "$NX" --ny "$NX" --steps "$STEPS" --seed 42 --ignitions 16 --overlap 0 --skip-tiles "$TILE")
runs=("--decomp blocks" "--decomp strips" "--decomp strips --rebalance $K")
case $(( REP % 3 )) in
    2) runs=("${runs[1]}" "${runs[2]}" "${runs[0]}") ;;
    0) runs=("${runs[2]}" "${runs[0]}" "${runs[1]}") ;;
esac

read -r -a launcher <<< "$LAUNCH"
bad=0
for run in "${runs[@]}"; do
    read -r -a extra <<< "$run"
    echo "== run: $SLURM_NTASKS ranks, $run =="
    echo "command: ${launcher[*]} $bin ${args[*]} $run"
    out=$("${launcher[@]}" "$bin" "${args[@]}" "${extra[@]}") || bad=1
    line=$(printf '%s\n' "$out" | grep '^RESULT')
    if [[ "$line" == *"checksum=$REFERENCE"* && "$line" == *" ranks=$SLURM_NTASKS "* ]]; then
        printf '%s\n' "$out"
        echo "checksum ok"
    else
        printf '%s\n' "$out" | sed 's/^/FAILED OUTPUT: /'   # kept out of the RESULT parser
        bad=1
    fi
done
node_state end
exit $bad
