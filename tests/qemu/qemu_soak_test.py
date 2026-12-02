"""Run repeated process/thread exhaustion and reclamation in a single QEMU boot."""
import argparse
import json
import math
import time

from qemu_capacity_test import THREAD_CAPACITY, capacity
from qemu_persist_test import ROOT, VM

U1_SOAK_SECONDS = 72 * 60 * 60


def require_command(vm, command, marker, timeout=45):
    start = vm.send(command)
    vm.expect(marker, start, timeout=timeout)
    vm.expect('fox> ', start, timeout=timeout)
    return vm.output[start:]


def save_report(path, result):
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    temporary.replace(path)


def read_capacity(vm):
    start = len(vm.output)
    reading = capacity(vm)
    vm.expect('fox> ', start)
    return reading


def run(seconds):
    build = ROOT / 'build'
    report = build / 'u1-soak-results.json'
    disk = build / 'u1-soak.img'
    source = (build / 'persistent.img').read_bytes()
    disk.write_bytes(source)
    result = {
        'status': 'running', 'target_seconds': seconds, 'rounds': 0,
        'guest_memory_mib': 256, 'vcpus': 2, 'u1_72h_passed': False,
    }
    save_report(report, result)
    try:
        with (build / 'u1-soak-serial.log').open('wb', buffering=0) as transcript:
            vm = VM(disk, 'u1-soak', memory=256, smp=2)
            workload_passed = False
            try:
                vm.boot()
                vm.expect('SMP: cpus=2')
                vm.expect('fox> ')
                budget, _, slots, _, _, baseline, total, free, _ = read_capacity(vm)
                assert 0 < baseline < total and baseline + free == total
                result.update(baseline_used_pages=baseline, max_used_pages=baseline, total_pages=total)
                started = time.monotonic()
                while result['rounds'] == 0 or time.monotonic() - started < seconds:
                    output = require_command(vm, 'capacity-stress', 'capacity-stress: reaped', timeout=180)
                    assert b'CAPACITY STRESS PASSED procs=' in output and b'stop=no_space' in output
                    output = require_command(vm, 'thread-capacity-test', 'stop=no_space', timeout=180)
                    match = THREAD_CAPACITY.search(output)
                    assert match, 'missing thread saturation result'
                    processes, threads, live = map(int, match.groups())
                    assert 1 < processes < budget and live == processes + threads and slots - 32 < live < slots
                    require_command(vm, 'echo', 'echo: ping')
                    _, _, _, _, _, used, current_total, current_free, _ = read_capacity(vm)
                    assert current_total == total and used + current_free == total
                    assert (used - baseline) * 100 < baseline, (baseline, used)
                    result.update(rounds=result['rounds'] + 1, final_used_pages=used,
                                  max_used_pages=max(result['max_used_pages'], used),
                                  elapsed_seconds=round(time.monotonic() - started, 3),
                                  last_live_threads=live)
                    save_report(report, result)
                    transcript.write(vm.output)
                    vm.output.clear()
                require_command(vm, 'unmount /disk', 'disk: UNMOUNTED')
                require_command(vm, 'stop disk', 'disk: STOPPED')
                assert disk.read_bytes() == source, 'soak workload changed persistent disk bytes'
                workload_passed = True
            finally:
                try:
                    vm.close(graceful=workload_passed)
                finally:
                    transcript.write(vm.output)
        result.update(status='passed', disk_unchanged=True, u1_72h_passed=seconds >= U1_SOAK_SECONDS)
    except BaseException as error:
        result.update(status='failed', error=str(error))
        raise
    finally:
        save_report(report, result)
    print(f'U1 SOAK PASS: {result["rounds"]} rounds, {result["elapsed_seconds"]:.3f} s, '
          f'used pages {result["baseline_used_pages"]} to {result["final_used_pages"]}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--seconds', type=float, default=U1_SOAK_SECONDS,
                        help='minimum workload duration in seconds (default: 259200)')
    args = parser.parse_args()
    if not math.isfinite(args.seconds) or args.seconds <= 0:
        parser.error('--seconds must be positive and finite')
    run(args.seconds)
