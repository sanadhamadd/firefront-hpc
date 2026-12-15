#!/bin/bash
# Submit the E8b jobs (load balancing), 3 repetitions each, after a successful build:
# 8, 16 and 32 ranks on haskell and 32 ranks as 2 x 16 over haskell and julia: 12 jobs.
# Each job runs blocks, strips and strips + --rebalance in one allocation.
# The student QOS queues at most 8 jobs per user, so the script waits while 8 are queued;
# leave it running (e.g. in tmux). DRY_RUN=1 prints the commands only.
# Run from the repository root.
set -euo pipefail
reps=${REPS:-3}
owner=$(id -un)

submit() {
    if [[ "${DRY_RUN:-0}" == 1 ]]; then
        echo "sbatch $*"
        return
    fi
    while :; do
        queued=$(squeue -h -u "$owner" -o '%i' | wc -l)
        (( queued < 8 )) && break
        sleep 30
    done
    sbatch --parsable "$@"
}

for ((rep = 1; rep <= reps; rep++)); do
    for ranks in 8 16 32; do
        submit --nodes=1 --ntasks="$ranks" --ntasks-per-node="$ranks" --nodelist=haskell \
            --export="ALL,REP=$rep" slurm/e8b_rebalance.sbatch
    done
    submit --nodes=2 --ntasks=32 --ntasks-per-node=16 --nodelist=haskell,julia \
        --export="ALL,REP=$rep" slurm/e8b_rebalance.sbatch
done
