#!/bin/sh
# Function-level differential test on N cores: N supervisors, each on every N-th function.
# usage: run_fn_parallel.sh N [trials] [seed] [timeout_s]   -> build/fn_shard_K.log, summary at the end
cd "$(dirname "$0")/../.."
N=${1:-8}; TRIALS=${2:-2}; SEED=${3:-7}; TO=${4:-5}
EXE="NFS PU/Need For Speed - Porsche Unleashed/Porsche.exe"
k=0
while [ $k -lt $N ]; do
  FNSHARD="$k/$N" nice -n 10 tools/venv/bin/python -u recomp/tests/run_fn.py "$EXE" recomp/discovered.json build/obj $TRIALS 0 $SEED $TO > build/fn_shard_$k.log 2>&1 &
  k=$((k + 1))
done
wait
echo "== failures"; grep -h "^FAIL" build/fn_shard_*.log
echo "== results"; grep -h "^RESULT\|functions with" build/fn_shard_*.log
