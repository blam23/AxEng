"""Runs a GoogleTest executable's tests in several processes at once.

    python tools/run_tests.py <executable> --results <folder> [--filter <glob>] [--runners 8] [--batch 5] [--alone <globs>]
                               [--timings <folder>] [--status <file>]

Whatever took longest the last time goes first, so that nothing slow is left until the end. What each process printed is kept
in the results folder, and shown when something failed. With --status, how far it is, what is running and what has failed is
written to that file as JSON whenever it changes, for something else to show. Anything else on the command line goes to the executable.
"""
import argparse
import fnmatch
import json
import os
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

QUIET = getattr(subprocess, "CREATE_NO_WINDOW", 0)
UNKNOWN = 1e6  # seconds: those never timed go first, as there is no telling


def tests_of(exe, chosen):
    listed = subprocess.run([str(exe), "--gtest_list_tests", f"--gtest_filter={chosen}"], cwd=exe.parent, capture_output=True, text=True, encoding="utf-8", errors="replace", creationflags=QUIET)
    if listed.returncode:
        sys.exit(f"The tests could not be listed:\n{listed.stdout}{listed.stderr}")
    names, suite = [], ""
    for line in listed.stdout.splitlines():
        line = line.split("  # ")[0].rstrip()
        if re.fullmatch(r"[\w/]+\.", line):
            suite = line
        elif suite and re.fullmatch(r"  [\w/]+", line):
            names.append(suite + line.strip())
    return [name for name in names if not re.search(r"(^|[./])DISABLED_", name)]


def batches_of(names, timings, seconds):
    """Tests of one suite that together take no longer than this share a process, and what the suite sets up."""
    if seconds <= 0:
        return [[name] for name in names]
    batches, suite, so_far = [], None, 0.0
    for name in names:
        takes = timings.get(name, 0.0)
        if name.split(".")[0] != suite or so_far + takes > seconds:
            batches.append([])
            suite, so_far = name.split(".")[0], 0.0
        batches[-1].append(name)
        so_far += takes
    return batches


def report_of(path):
    """What became of each test: name -> (seconds, whether it failed). Empty when the process never got to the end."""
    try:
        report = json.loads(path.read_text("utf-8", "replace"))
    except (OSError, ValueError):
        return {}
    out = {}
    for suite in report.get("testsuites", []):
        for test in suite.get("testsuite", []):
            if test.get("status") == "RUN":
                out[f"{suite['name']}.{test['name']}"] = (float(test["time"].rstrip("s")), bool(test.get("failures")))
    return out


def write_status(path, status):
    """Whole or not at all, so that nobody reads half of it. Somebody reading it may be in the way: that is no reason to stop."""
    spare = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        spare.write_text(json.dumps(status), "utf-8")
        for _ in range(20):
            try:
                os.replace(spare, path)
                return
            except PermissionError:
                time.sleep(0.01)
        spare.unlink()
    except OSError:
        pass


def main():
    options = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    options.add_argument("exe", type=Path)
    options.add_argument("--results", type=Path, required=True, help="where to keep what they printed, and how long they took")
    options.add_argument("--filter", default="*")
    options.add_argument("--runners", type=int, default=8)
    options.add_argument("--batch", type=float, default=0, help="seconds of one suite's tests to give a process; 0 for one test each")
    options.add_argument("--alone", default="", help="globs, with colons between, of tests to run with nothing beside them")
    options.add_argument("--timeout", type=float, default=3600, help="seconds one process may take")
    options.add_argument("--timings", type=Path, help="the folder to keep how long they took in, if not the results folder")
    options.add_argument("--status", type=Path, help="a file to keep up to date with how it is going")
    options.add_argument("--kind", default="usual", help="whose timings to go by, when the same tests are run in different ways")
    options, passed_on = options.parse_known_args()
    exe, results = options.exe.resolve(), options.results.resolve()
    results.mkdir(parents=True, exist_ok=True)
    for old in [*results.glob("*.txt"), *results.glob("*.report.json")]:
        old.unlink()

    kept = (options.timings or results).resolve() / f"timings_{options.kind}.json"
    kept.parent.mkdir(parents=True, exist_ok=True)
    try:
        timings = json.loads(kept.read_text("utf-8"))
    except (OSError, ValueError):
        timings = {}
    names = tests_of(exe, options.filter)
    if not names:
        print("No test has a name like that.")
        return 1
    lonely = [glob for glob in options.alone.split(":") if glob]
    alone = [name for name in names if any(fnmatch.fnmatchcase(name, glob) for glob in lonely)]
    beside = [name for name in names if name not in set(alone)]

    lock = threading.Lock()
    failed, took, numbers = {}, {}, iter(range(1, 1 << 30))
    began = time.monotonic()
    started, running, waiting_for, ended = int(time.time() * 1000), {}, [], []
    spent = {"wall": 0.0, "usual": 0.0}  # by the processes that are over, and what they were expected to

    def usual_of(batch):
        """Seconds, going by the last time. A test never timed counts as an average one."""
        known = timings or took
        typical = sum(known.values()) / len(known) if known else 0.0
        return sum(timings.get(name, typical) for name in batch)

    def tell(state="running"):
        """With the lock held."""
        if not options.status:
            return
        write_status(options.status, {
            "state": state, "started": started, "updated": int(time.time() * 1000), "runners": options.runners, "results": str(results),
            "total": len(names), "done": len(ended), "failed": len(failed),
            # What is left, going by the last time: for a guess at when it will be over.
            "waiting": {"tests": sum(len(batch) for batch in waiting_for), "seconds": round(sum(usual_of(batch) for batch in waiting_for), 1)},
            # How many times as long as usual things take today. It starts from 1, and takes a minute of tests to move far from it.
            "pace": round((spent["wall"] + 60) / (spent["usual"] + 60), 3),
            "running": list(running.values()), "tests": ended,
        })

    def run(batch):
        with lock:
            stem = f"{next(numbers):04}_" + re.sub(r"\W", "_", batch[0] if len(batch) == 1 else batch[0].split(".")[0])[:120]
        log, report = results / f"{stem}.txt", results / f"{stem}.report.json"
        ending = ""
        with lock:
            running[stem] = {"tests": batch, "log": log.name, "started": int(time.time() * 1000), "usual": round(usual_of(batch), 1)}
            tell()
        from_here = time.monotonic()
        with open(log, "wb") as out:
            process = subprocess.Popen([str(exe), f"--gtest_filter={':'.join(batch)}", "--gtest_brief=1", f"--gtest_output=json:{report}", *passed_on], cwd=exe.parent, stdout=out, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, creationflags=QUIET)
            try:
                code = process.wait(options.timeout)
                if code:
                    ending = f"exit code {code & 0xFFFFFFFF:#x}"
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                ending = f"stopped after {options.timeout:.0f} s"
        became = report_of(report)
        report.unlink(missing_ok=True)
        wrong = {name: "failed" for name in batch if name in became and became[name][1]}
        # One that says nothing of how it went has not passed.
        wrong.update({name: ending or "never ran" for name in batch if name not in became})
        if ending and not wrong:
            wrong = {batch[0]: f"{ending}, though every test in its process passed"}
        with lock:
            spent["wall"] += time.monotonic() - from_here
            spent["usual"] += usual_of(batch)
            took.update({name: seconds for name, (seconds, _) in became.items()})
            failed.update(wrong)
            del running[stem]
            ended.extend({"name": name, "seconds": round(became.get(name, (0.0, False))[0], 2), "log": log.name, **({"failed": wrong[name]} if name in wrong else {})} for name in batch)
            tell()
            if wrong:
                print(f"FAILED {', '.join(f'{name} ({why})' for name, why in wrong.items())}\n{log.read_text('utf-8', 'replace').rstrip()}\n", flush=True)

    def run_all(waiting, runners):
        nonlocal waiting_for
        waiting.sort(key=lambda batch: -sum(timings.get(name, UNKNOWN) for name in batch))

        def work():
            nonlocal waiting_for
            while True:
                with lock:
                    if not waiting:
                        return
                    batch = waiting.pop(0)
                    waiting_for = waiting + later
                run(batch)

        threads = [threading.Thread(target=work) for _ in range(runners)]
        for one in threads:
            one.start()
        for one in threads:
            one.join()

    later = [[name] for name in alone]
    run_all(batches_of(beside, timings, options.batch), max(1, options.runners))
    todo, later = later, []
    run_all(todo, 1)
    with lock:
        tell("failed" if failed else "passed")

    timings.update({name: seconds for name, seconds in took.items() if name not in failed})
    kept.write_text(json.dumps(timings, indent=1, sort_keys=True), "utf-8")
    slowest = ", ".join(f"{name} {seconds:.0f} s" for name, seconds in sorted(took.items(), key=lambda one: -one[1])[:5])
    print(f"Slowest: {slowest}")
    print(f"{len(names) - len(failed)} of {len(names)} tests passed in {time.monotonic() - began:.0f} s ({sum(took.values()):.0f} s of tests, {options.runners} at a time). What they printed: {results}")
    for name in sorted(failed):
        print(f"  failed: {name} ({failed[name]})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.exit(main())
