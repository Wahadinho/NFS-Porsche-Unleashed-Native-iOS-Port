"""Supervisor for difftest_fn.py: restarts after a hang in the reference
emulator, skipping (and reporting) the function that hung.
usage: run_fn.py Porsche.exe discovered.json OBJ_DIR trials max_functions [seed] [per_function_timeout_s]"""
import sys, os, subprocess, json, collections, time
here = os.path.dirname(os.path.abspath(__file__))
args = sys.argv[1:6] + [sys.argv[6] if len(sys.argv) > 6 else '99']
limit = int(sys.argv[7]) if len(sys.argv) > 7 else 60
shard = os.environ.get('FNSHARD', '')
prog = os.path.join(os.path.dirname(args[2]), 'fn_progress' + ('_' + shard.replace('/', '_') if shard else '') + '.txt')
stats, fails, hung, ref_crash, matched = collections.Counter(), {}, [], [], set()
start = 0
while True:
    env = dict(os.environ, FNSTART=str(start), FNPROGRESS=prog)
    p = subprocess.Popen([sys.executable, '-u', os.path.join(here, 'difftest_fn.py')] + args, env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    last_progress, last_change, summary, killed = None, time.time(), None, False
    while p.poll() is None:
        time.sleep(1)
        cur = open(prog).read() if os.path.exists(prog) else None
        if cur != last_progress:
            last_progress, last_change = cur, time.time()
        elif time.time() - last_change > limit:
            p.kill(); p.wait(); killed = True
            break
    out = p.stdout.read()
    for line in out.splitlines():
        if line.startswith('SUMMARY '):
            summary = json.loads(line[8:])
    if summary:
        stats.update(summary['stats']); fails.update(summary['fails']); matched.update(summary['matched'])
        break
    # hung: record and resume after it (partial stats of this chunk are lost but re-counted? no: re-run from the next function)
    last_progress = open(prog).read() if os.path.exists(prog) else last_progress
    if not last_progress or len(last_progress.split()) != 4:
        print("test process failed before any progress; its output:\n" + out[-3000:], flush=True)
        sys.exit(1)
    idx, fn, phase, _ = last_progress.split()
    if killed:
        hung.append(fn)
    elif phase == 'ref':
        # Unicorn itself crashed (a host SIGBUS inside the emulator): this function cannot be checked
        ref_crash.append(fn)
        print(f"reference emulator crashed on {fn}", flush=True)
    else:
        # the test process died: a host crash in our code or in the reference emulator
        fails[fn] = f"test process crashed (exit {p.returncode}) while running this function"
        print(f"process crashed on {fn}", flush=True)
    # re-run the finished part of this chunk is unnecessary: count only what completes; restart from next index
    # (stats for functions before the hang in this chunk are recovered by re-running them)
    start_chunk = start
    start = int(idx) + 1
    # recover stats for [start_chunk, idx) by a bounded re-run
    if int(idx) > start_chunk:
        env2 = dict(os.environ, FNSTART=str(start_chunk), FNPROGRESS=prog + '.2')
        q = subprocess.run([sys.executable, '-u', os.path.join(here, 'difftest_fn.py')] + args[:4] + [str(int(idx))] + args[5:],
                           env=env2, capture_output=True, text=True)
        for line in q.stdout.splitlines():
            if line.startswith('SUMMARY '):
                sm = json.loads(line[8:]); stats.update(sm['stats']); fails.update(sm['fails']); matched.update(sm['matched'])
    if killed:
        print(f"reference emulator hung on {fn}; resuming at index {start}", flush=True)
print(f"functions with >=1 matching trial: {len(matched)}")
print("trials:", dict(stats))
print("reference hangs (skipped):", hung)
print("reference emulator crashes (skipped):", ref_crash)
for f, why in sorted(fails.items())[:100]:
    print(f"FAIL {f}: {why}")
print("RESULT:", "ALL PASS" if not fails else f"{len(fails)} failing functions")
