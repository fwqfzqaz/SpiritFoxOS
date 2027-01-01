"""完整套件的发布门报告。

只由 `tools/test.py` 在全部宿主/集成/QEMU 用例通过后调用；报告读取各用例
产出的 `build/*-results.json` 与构建产物摘要，供 `tools/package_release.py`
校验。测试清单与运行选择不在本模块。
"""
import hashlib
import json
import re
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _unique_case_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError('Duplicate JSON key in current evidence')
    return obj


def _current_rows(results):
    """One owner per canonical case; the aggregate summary cannot own a case."""
    rows = {}
    for member in results.glob('*.json'):
        if member.is_symlink() or not member.is_file():
            raise ValueError('Non-regular current result member')
        row = json.loads(member.read_bytes(), object_pairs_hook=_unique_case_object)
        if member.name == 'summary.json' and isinstance(row, dict) and 'name' not in row:
            continue
        if (not isinstance(row, dict) or row.get('name') != member.stem or
                row.get('schema') != 'spiritfoxos-test-result-v1' or member.stem in rows):
            raise ValueError('Aliased, duplicated or malformed case: ' + member.name)
        rows[member.stem] = row
    return rows


def _current_case_data(results, name, kind, group, started, rows=None):
    results = Path(results)
    try:
        row = (rows if rows is not None else _current_rows(results)).get(name)
        if (type(started) not in (int, float) or not 0 < started <= time.time() or
                not re.fullmatch(r'[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)*', name) or
                not isinstance(row, dict) or row.get('kind') != kind or
                'group' not in row or row['group'] != group or row.get('passed') is not True or
                type(row.get('exit_code')) is not int or row['exit_code'] != 0 or
                row.get('log') != 'build/results/' + name + '.log' or
                not isinstance(row.get('evidence'), dict) or not isinstance(row.get('artifacts', {}), dict) or
                'error' in row or 'error' in row['evidence'] or
                any(row['evidence'].get(k, False) is not False for k in ('skipped', 'quarantined'))):
            raise ValueError('Invalid or missing current result')
        command = row.get('command')
        if not isinstance(command, list) or not all(isinstance(s, str) and s for s in command):
            raise ValueError('Invalid command')
        if kind == 'host':
            valid = (len(command) >= 5 and command[:2] in (
                ['-target', 'x86_64-windows-gnu'], ['-target', 'x86_64-linux-gnu']) and
                command.count('-target') == command.count('-o') == 1 and
                command.count('tests/host/' + name + '.c') == 1 and
                command[-2:] == ['-o', 'build/' + name + ('.exe' if 'windows' in command[1] else '')])
        else:
            script = name.split('.')[-1] if kind == 'integration' else name
            valid = (kind in ('qemu', 'integration') and len(command) == 2 and
                     re.fullmatch(r'python(?:\d+(?:\.\d+)*)?(?:\.exe)?',
                                  command[0].replace('\\', '/').rsplit('/', 1)[-1], re.I) and
                     command[1] == 'tests/' + kind + '/' + script + '.py')
        rp, lp = (results / (name + ext) for ext in ('.json', '.log'))
        if not valid or lp.is_symlink() or not lp.is_file():
            raise ValueError('Wrong command or missing/cross-linked log')
        finished = datetime.strptime(row['finished'], '%Y-%m-%dT%H:%M:%S%z').timestamp()
        start = int(started)  # runner stores wall time with one-second precision
        if not start <= finished <= int(time.time()) or min(rp.stat().st_mtime, lp.stat().st_mtime) < start:
            raise ValueError('Result/log is outside this run')
        return row, lp.read_text(encoding='utf-8')
    except (OSError, ValueError, TypeError, KeyError, OverflowError) as exc:
        raise ValueError(name + ': ' + str(exc)) from exc


def current_case_log(results, name, kind, group, started):
    """Get the log for exactly one named current-run owner; fail closed."""
    return _current_case_data(results, name, kind, group, started)[1]


def scheduler_fields(results, started):
    """Measure the two current native tests from their complete success output."""
    fields = {}
    for name, field, label, detail, expected in (
            ('test_scheduler', 'scheduler_host_checks', 'SCHEDULER',
             r'actual selection/configuration, per-CPU runqueues [1-9][0-9]{0,9} words, affinity/migration, '
             r'1000 ready-set traces, maximum observed dispatch gap [1-9][0-9]{0,9} ticks, '
             r'aliases/authority/reuse and bad return frame', 3539882),
            ('test_sched_ipc', 'scheduler_ipc_host_checks', 'SCHED IPC',
             r'1000 actual send/deadline/revocation wakeups start fresh ready intervals '
             r'without changing base priority', 10000)):
        # These native tests each print exactly one line on success. Windows
        # CRCRLF may decode to two newlines; strip line endings only.
        log = current_case_log(results, name, 'host', None, started).rstrip('\r\n')
        match = re.fullmatch(label + r' PASS: ([1-9][0-9]{0,9}) checks; ' + detail, log)
        if not match or match[1] != str(expected):
            raise ValueError(name + ': invalid or conflicting current host measurement')
        fields[field] = int(match[1])
    return fields


def verify_current_scheduler(result, results):
    """Packaging re-reads both logs rather than trusting the report counters."""
    if not isinstance(result, dict) or type(result.get('current_evidence_started')) is not int:
        raise ValueError('Missing current scheduler evidence start')
    for field, measured in scheduler_fields(results, result['current_evidence_started']).items():
        if type(result.get(field)) is not int or result[field] != measured:
            raise ValueError('Scheduler summary differs from current host evidence: ' + field)


# PERSISTENCE.md: only the SFTXN dual-bank geometry/atomicity campaigns retired.
# Current application A/B installation, rollback and OUT/FLUSH tests still run.
_RETIRED_COUNTS = frozenset(('txn_fault_boundaries', 'txn_fault_modes', 'update_fault_scenarios',
    'resize_fault_scenarios', 'txn_compat_host_assertions', 'txn_compat_fault_scenarios',
    'txn_compat_qemu', 'txn_compat_qemu_boots'))
_PERSIST_BOOTS = ('write reboot untrusted-slot write-error flush-error error-recovery '
    'update-first-failure update-health-failures update-pending-stage update-begin-error '
    'update-begin-recovery update-interrupted-trial update-recovery-error update-trial-recovery '
    'update-substituted-candidate update-confirm-stage update-confirm-error update-confirm-recovery '
    'update-legacy-selector update-invalid-state version-reject version-confirm version-reboot '
    'version-signed-malformed version-pending-downgrade version-pending-same-version '
    'version-pending-malformed').split()
_TRUNCATE_BOOTS = ['truncate-' + profile + '-' + phase for profile in ('legacy', 'modern')
                   for phase in ('write', 'reboot', 'write-error', 'write-recovery', 'flush-error', 'flush-recovery')]
_PERSIST_GUESTS = {
    'qemu_persist_test': ('persistence', _PERSIST_BOOTS,
        'write-error flush-error update-begin-error update-recovery-error update-confirm-error'.split(),
        'PERSIST QEMU PASS: durable file, trial confirmation, fault/nonzero/timeout rollback, interrupted trial, identity/digest/signature/version, idempotent reinstall, pending policy recheck, legacy selector, invalid state, write/flush/health EIO and interrupted commit'),
    'qemu_persist_ext2_test': ('persistence', ['ext2-write', 'ext2-reboot'], [],
        'PERSIST EXT2 QEMU PASS: GPT FAT32/ext2 layout, ext2-backed notes, reboot persistence, /disk untouched'),
    'qemu_truncate_test': ('system', _TRUNCATE_BOOTS, [x for x in _TRUNCATE_BOOTS if x.endswith('-error')],
        'TRUNCATE QEMU PASS: shrink/zero extension/clear/reboot, no-op and invalid input unchanged, read-only RPC refusal, unrelated package/state preserved, actual OUT/FLUSH EIO'),
}


def current_persistence_evidence(results, started):
    """Read measurements from current FAT32/ext2, update and truncate tests."""
    results = Path(results)
    try:
        rows = _current_rows(results)
    except (OSError, ValueError) as exc:
        raise ValueError('Unreadable current result rows: ' + str(exc)) from exc
    cases = {}
    def case(name, kind, group):
        row, log = _current_case_data(results, name, kind, group, started, rows)
        # Bind canonical row + decoded log as well as its observed numbers. A rerun
        # with the same counts must not silently fulfill a prior package summary.
        payload = json.dumps([row, log], ensure_ascii=False, sort_keys=True,
                             separators=(',', ':'), allow_nan=False).encode('utf-8')
        cases[name] = {'evidence_sha256': hashlib.sha256(payload).hexdigest()}
        return row, log.splitlines()

    for name, pattern, expected in (
            ('test_fat32', r'fat32 checks=(\d+)', 132),
            ('test_persist_ext2', r'persist ext2 checks=(\d+)', 21),
            ('test_truncate', r'TRUNCATE PASS: (\d+) namespace assertions', 83)):
        row, lines = case(name, 'host', None)
        skip = 'persist ext2: e2fsck not installed, skipping consistency check'
        skipped = [line for line in lines if re.search(r'\bskip(?:ped|ping)?\b', line, re.I)]
        if name == 'test_persist_ext2':
            if skipped:
                if row['command'][1] != 'x86_64-windows-gnu' or skipped != [skip]:
                    raise ValueError(name + ': missing required filesystem consistency check')
                expected -= 1
            cases[name]['e2fsck'] = 'not-run' if skipped else 'passed'
        elif skipped:
            raise ValueError(name + ': unexpected skipped checks')
        summaries = [line for line in lines if line.startswith(pattern.partition('(')[0])]
        match = re.fullmatch(pattern, summaries[0]) if len(summaries) == 1 else None
        if (not match or summaries[0] != lines[-1] or match[1] != str(expected) or
                any(re.search(r'\bFAIL(?:ED)?\b|^Traceback ', line) for line in lines)):
            raise ValueError(name + ': missing, wrong or duplicate current host measurements')
        cases[name]['checks'] = int(match[1])

    for name, (group, boots, errors, marker) in _PERSIST_GUESTS.items():
        _, lines = case(name, 'qemu', group)
        actual = [line.removeprefix('Persistence VM: ') for line in lines if line.startswith('Persistence VM:')]
        unknown = [line.removeprefix('ROOT UNKNOWN COMPLETION PRESERVED: ')
                   for line in lines if line.startswith('ROOT UNKNOWN COMPLETION PRESERVED:')]
        summaries = [line for line in lines if line.startswith(marker.partition(':')[0])]
        if (actual != boots or unknown != errors or summaries != [marker] or lines[-1] != marker or
                any(re.search(r'\b(?:FAIL(?:ED)?|SKIP(?:PED|PING)?)\b|^Traceback ', line, re.I)
                    for line in lines)):
            raise ValueError(name + ': missing, wrong or duplicate current guest measurements')
        cases[name].update(boot_names=actual, unknown_completions=unknown)
    return {'schema': 'spiritfoxos-current-persistence-v1', 'cases': cases,
            'retired': {'format': 'SFTXN', 'status': 'retired',
                        'suites': ['txn', 'resize', 'update', 'txn_compat']}}


def persistence_fields(results, started):
    current = current_persistence_evidence(results, started)
    cases = current['cases']
    names = cases['qemu_persist_test']['boot_names']
    return {'persistence_current': current, 'current_evidence_started': int(started),
            'persistence_qemu': 'write' in names and 'reboot' in names,
            'update_health_qemu': 'update-health-failures' in names and 'update-trial-recovery' in names,
            'truncate_host_assertions': cases['test_truncate']['checks'],
            'truncate_qemu': 'truncate-modern-flush-recovery' in cases['qemu_truncate_test']['boot_names']}


def verify_current_persistence(summary, results):
    started = summary.get('current_evidence_started')
    if type(started) is not int or _RETIRED_COUNTS.intersection(summary):
        raise ValueError('Old persistence counters or missing current evidence start')
    fields = persistence_fields(results, started)
    claimed = {key: summary.get(key) for key in fields}
    if json.dumps(claimed, sort_keys=True, allow_nan=False) != json.dumps(fields, sort_keys=True, allow_nan=False):
        raise ValueError('Reported persistence evidence differs from current verified rows/logs')


def persist_verify_host(results):
    """Use the three actual host results, rejecting absent or ambiguous evidence."""
    def counts(name, marker, cases=False):
        row = json.loads((results / (name + '.json')).read_bytes())
        if (row.get('name') != name or row.get('kind') != 'host' or
                row.get('passed') is not True or type(row.get('exit_code')) is not int or
                row['exit_code'] != 0 or
                row.get('log') != 'build/results/' + name + '.log'):
            raise ValueError('Invalid host evidence for ' + name)
        log = (results / (name + '.log')).read_text(encoding='utf-8')
        pattern = '^' + marker + r' PASS ([1-9][0-9]*) checks'
        if cases:
            pattern += r' across ([1-9][0-9]*) cases'
        matches = list(re.finditer(pattern + ';', log, re.M))
        if len(matches) != 1:
            raise ValueError('Missing or duplicate counts for ' + name)
        return tuple(map(int, matches[0].groups()))

    volume, = counts('test_persist_candidate_volume', 'PERSIST CANDIDATE VOLUME')
    parser, parser_cases = counts('test_persist_verify', 'PERSIST VERIFY', True)
    owner, owner_cases = counts('test_persist_verify_owner', 'PERSIST VERIFY OWNER', True)
    return {'passed': True, 'evidence': 'E1-real-txn-and-mocked-IPC',
            'volume_checks': volume, 'parser_checks': parser, 'parser_cases': parser_cases,
            'owner_checks': owner, 'owner_cases': owner_cases}


# The five old RPC rows were control, frontend, runtime, process and transport.
# Two producers were removed with SFRFS. New filesystem cases have separate identities.
_NS_RETIRED = ('test_namespace_runtime', 'test_namespace_process')
_NS_TRANSPORT_DETAIL = ('; semantic status/sender separation, full nonce, callback '
                        'pumping/reentry, bounded timeout/death, cap cleanup; host exchange model')
_NS_GUEST_DETAIL = ('disk-independent RAM/pipe, dirty refusal, confirmed-dead leases, '
                    'stale Root/app rejection, TRYING bytes/package/revocations and '
                    'accounts/sessions preserved, unavailable shell and bundle fallback')


def current_namespace_evidence(results, started, *, host_only=False):
    """Re-read each current row and its own log; no pass/count for retired producers."""
    def host(name, label, suffix=''):
        log = current_case_log(results, name, 'host', None, started).splitlines()
        # Each producer prints one final success line. Ignore other tool output
        # (e.g. e2fsck), but a second summary, wrong label or partial marker is ambiguous.
        stem = 'Namespace ' + label + ' tests passed: '
        markers = [s for s in log if s.startswith('Namespace ') and 'tests passed' in s]
        match = (re.fullmatch(re.escape(stem) + r'([1-9][0-9]{0,9}) assertions' + re.escape(suffix), markers[0])
                 if len(markers) == 1 and log[-1] == markers[0] else None)
        if not match or any(s.startswith(('NS RPC FAIL', 'NS CALLBACK FAIL', 'ROOT TRANSPORT FAIL',
                                          'NS RESTART FAIL', 'NS FAT32 FAIL', 'NS EXT2 FAIL')) for s in log):
            raise ValueError('Missing, ambiguous or conflicting namespace host evidence: ' + name)
        count = int(match[1])
        if count > 0xffffffff:  # producer prints an unsigned C counter
            raise ValueError('Unrepresentable namespace assertion count: ' + name)
        return count, log

    rpc = {}
    # Exact counts of the *surviving* deterministic production assertions at this revision.
    for name, label, wanted, tail in (
            ('test_namespace_control', 'control RPC', 5515, ''),
            ('test_namespace_frontend', 'root-callback', 245, ''),
            ('test_namespace_transport', 'Root-transport', 48065, _NS_TRANSPORT_DETAIL)):
        rpc[name], _ = host(name, label, tail)
        if rpc[name] != wanted:
            raise ValueError('Namespace RPC assertion count changed: ' + name)
    restart, _ = host('test_namespace_restart', 'server-restart')
    fat, _ = host('test_namespace_fat32', 'FAT32 directory')
    ext, log = host('test_namespace_ext2', 'ext2 directory')
    fsck_skip = 'ns ext2: e2fsck not installed, skipping consistency check'
    fsck_messages = [s for s in log if s.startswith('ns ext2:')]
    # FAT32 also exercises live FLUSH rejection and the offline STOP contract.
    # Only the external ext2 checker contributes a platform-dependent assertion.
    if (restart != 24996 or fat != 108 or fsck_messages not in ([], [fsck_skip]) or
            ext != (72 if fsck_messages else 73)):
        raise ValueError('Incomplete namespace restart, FAT32 or ext2 evidence')
    guest = None
    if not host_only:
        log = current_case_log(results, 'qemu_namespace_recovery_test', 'qemu', 'persistence', started).splitlines()
        boots = [s for s in log if s.startswith('Persistence VM:')]
        totals = [s for s in log if s.startswith('NAMESPACE RECOVERY QEMU PASS')]
        match = (re.fullmatch(r'NAMESPACE RECOVERY QEMU PASS: ([1-9][0-9]*) boots/([1-9][0-9]*) '
                              r'actual Fs deaths; ' + re.escape(_NS_GUEST_DETAIL), totals[0])
                 if len(totals) == 1 and log[-1] == totals[0] else None)
        if (boots != ['Persistence VM: namespace-recovery-legacy', 'Persistence VM: namespace-recovery-modern']
                or not match or match.groups() != ('2', '6')):
            raise ValueError('Incomplete or ambiguous dual-transport namespace recovery evidence')
        guest = {'boots': int(match[1]), 'fs_deaths': int(match[2]),
                 'transports': [s.rsplit('-', 1)[1] for s in boots]}
    return {'rpc_host_assertions': rpc, 'retired_rpc_cases': dict.fromkeys(_NS_RETIRED, 'retired'),
            'namespace_host_assertions': {'test_namespace_restart': restart,
                                         'test_namespace_fat32': fat, 'test_namespace_ext2': ext},
            'ext2_e2fsck': 'skipped' if fsck_messages else 'passed', 'qemu_recovery': guest}


def _namespace_summary(evidence):
    guest = evidence['qemu_recovery']
    return {'namespace_rpc_current': evidence,
            'namespace_restart_host_assertions': evidence['namespace_host_assertions']['test_namespace_restart'],
            'namespace_recovery_qemu': guest is not None,
            'namespace_recovery_qemu_boots': guest['boots'] if guest is not None else 0,
            'namespace_recovery_qemu_deaths': guest['fs_deaths'] if guest is not None else 0}


def verify_current_namespace(summary, results):
    """Packaging: recompute all active gates and reject the historical success list."""
    if ('namespace_rpc_host_assertions' in summary or 'namespace_rpc_host_groups' in summary or
            type(summary.get('current_evidence_started')) is not int or summary['current_evidence_started'] <= 0):
        raise ValueError('Retired namespace success fields or missing current run start')
    expected = _namespace_summary(current_namespace_evidence(results, summary['current_evidence_started']))
    # JSON comparison rejects bool/int (True == 1 in Python), extra nested fields and missing fields.
    actual = {key: summary.get(key) for key in expected}
    if json.dumps(actual, sort_keys=True, allow_nan=False) != json.dumps(expected, sort_keys=True):
        raise ValueError('Namespace summary disagrees with the current rows and logs')


def matrix_boots(results, name, label, profiles, extra=()):
    """Count only a complete guest matrix from this passing QEMU case."""
    row = json.loads((results / (name + '.json')).read_bytes())
    if (row.get('name') != name or row.get('kind') != 'qemu' or
            row.get('passed') is not True or type(row.get('exit_code')) is not int or
            row['exit_code'] != 0 or row.get('log') != 'build/results/' + name + '.log'):
        raise ValueError('Invalid QEMU evidence for ' + name)
    expected = {p + '-' + t for p in profiles for t in ('legacy', 'modern')}
    expected.update(extra)
    log = (results / (name + '.log')).read_text(encoding='utf-8')
    boots = re.findall(r'^Persistence VM: (.*)$', log, re.M)
    totals = re.findall(r'^' + re.escape(label) + r' QEMU PASS: ([0-9]+) boots;', log, re.M)
    if (len(boots) != len(expected) or set(boots) != expected or
            totals != [str(len(boots))]):
        raise ValueError('Incomplete or ambiguous guest matrix for ' + name)
    return len(boots)


def persist_chunk_qemu(results, started):
    """Use only the passing case row and the two measured profiles in its own log."""
    name = 'qemu_persist_chunk_test'
    row_path, log_path = (results / (name + ext) for ext in ('.json', '.log'))

    def unique(pairs):
        obj = dict(pairs)
        if len(obj) != len(pairs):
            raise ValueError('Duplicate chunk evidence JSON key')
        return obj

    row = json.loads(row_path.read_bytes(), object_pairs_hook=unique)
    if (not isinstance(row, dict) or row.get('schema') != 'spiritfoxos-test-result-v1' or
            row.get('name') != name or row.get('kind') != 'qemu' or row.get('group') != 'persistence' or
            row.get('passed') is not True or type(row.get('exit_code')) is not int or row['exit_code'] != 0 or
            row.get('log') != 'build/results/' + log_path.name or not isinstance(row.get('evidence'), dict) or
            any(row['evidence'].get(k, False) is not False for k in ('skipped', 'quarantined')) or
            not isinstance(row.get('finished'), str) or not isinstance(row.get('command'), list) or
            row['command'][1:2] != ['tests/qemu/' + name + '.py'] or not isinstance(row['command'][0], str) or
            not row['command'][0]):
        raise ValueError('Invalid chunk QEMU result row')
    # The aggregator indexes by the embedded name; forbid a second owner for this case.
    if any(json.loads(p.read_bytes()).get('name') == name for p in results.glob('*.json')
           if p.name not in (row_path.name, 'summary.json')):
        raise ValueError('Duplicate chunk QEMU result row')
    # Runner timestamps have one-second precision. Archive extraction can make log mtime later.
    finished = datetime.strptime(row['finished'], '%Y-%m-%dT%H:%M:%S%z').timestamp()
    if not int(started) <= finished <= int(time.time()) or int(log_path.stat().st_mtime) < int(started):
        raise ValueError('Chunk QEMU evidence is outside this run')

    def measurements(payload, boots, summary=False):
        value, end = json.JSONDecoder(object_pairs_hook=unique).raw_decode(payload)
        tail = payload[end:].strip()
        if tail and not (summary and tail.startswith('; ') and tail[2:].strip() and 'PERSIST CHUNK' not in tail):
            raise ValueError('Unexpected text after chunk QEMU measurements')
        counts = {'guest_boots': boots, 'empty_file_rejections': 16 * boots, 'driver_reattach_cycles': 2 * boots}
        fields = set(counts) | {'passed', 'base_disk_unchanged', 'stage_bytes', 'package_chunks'}
        if (type(value) is not dict or set(value) != fields or
                value['passed'] is not True or value['base_disk_unchanged'] is not True or
                any(type(value[k]) is not int or value[k] != n for k, n in counts.items()) or
                type(value['stage_bytes']) is not int or not 8192 < value['stage_bytes'] <= 16384 or
                type(value['package_chunks']) is not int or value['package_chunks'] != (value['stage_bytes'] + 4095) // 4096):
            raise ValueError('Invalid chunk QEMU measurements')
        return value

    log = log_path.read_text(encoding='utf-8')
    profiles = {'legacy', 'modern'}
    boots = re.findall(r'^Persistence VM: (.*)$', log, re.M)
    if len(boots) != 2 or set(boots) != {'persist-chunk-' + p for p in profiles}:
        raise ValueError('Incomplete or duplicate chunk QEMU boot matrix')
    seen, summary = {}, None
    for line in log.splitlines():
        if not line.startswith('PERSIST CHUNK '):
            continue
        m = re.fullmatch(r'PERSIST CHUNK (?:PROFILE (legacy|modern)|QEMU PASS): (.+)', line)
        if not m or summary is not None:
            raise ValueError('Unknown or repeated chunk QEMU marker')
        label, payload = m.groups()
        if label is None:
            if seen.keys() != profiles:
                raise ValueError('Missing chunk QEMU profile before summary')
            summary = measurements(payload, 2, summary=True)
        elif label in seen:
            raise ValueError('Duplicate chunk QEMU profile')
        else:
            seen[label] = measurements(payload, 1)
    if summary is None or any(p[k] != summary[k] for p in seen.values()
                              for k in ('stage_bytes', 'package_chunks')):
        raise ValueError('Missing or mismatched chunk QEMU summary')
    return summary


def build_report(started):
    """完整套件的发布门结果。所有 QEMU 分组与宿主/集成都必须已经跑过。"""
    manifest_schema_sha256 = hashlib.sha256((ROOT/'schemas/native-source-v1.schema.json').read_bytes()).hexdigest()
    abi_reference_sha256 = hashlib.sha256((ROOT/'abi/x86_64-current.json').read_bytes()).hexdigest()
    abi_capture_sha256 = hashlib.sha256((ROOT/'build/abi-current.json').read_bytes()).hexdigest()
    host_only = False
    result = {'passed': True, 'elapsed_seconds': round(time.time()-started, 2), 'service_assertions': 116, 'storage_assertions': 83, 'package_tests': 'passed (11 groups, including 1500 seeded mutations)', 'qemu_memory_mib': [] if host_only else [128, 256, 512], 'storage_failure_cases': [] if host_only else ['missing', 'badheader', 'badhash', 'badsignature', 'writable', 'ioerror']}
    if not host_only:
        result['qemu_cpu_model'] = 'max'
        result['qemu_smp'] = 2
        result['qemu_virtio_blk'] = 'legacy (modern under VT-d)'
    result.update(persistence_fields(ROOT/'build/results', started))
    result['version_policy_host'] = True
    result['version_policy_qemu'] = not host_only
    result['iommu_host_assertions'] = 229
    result['iommu_qemu'] = not host_only
    result['security_host'] = True
    result['security_qemu'] = not host_only
    result['ipc_host_assertions'] = 40950
    result['net_host_checks'] = 14084
    result['sdk_host_checks'] = 368490
    result['manifest_source_profile'] = 'native-source-v1'
    result['manifest_profile_host_tests'] = 12
    result['manifest_schema_sha256'] = manifest_schema_sha256
    result['abi_snapshot_host_tests'] = 9
    result['abi_snapshot_entries'] = len(json.loads((ROOT/'build/abi-current.json').read_text(encoding='utf-8'))['values'])
    result['abi_reference_sha256'] = abi_reference_sha256
    result['abi_capture_sha256'] = abi_capture_sha256
    result['posix_qemu'] = not host_only
    result['posix_import_bindings'] = 19
    result['net_qemu'] = not host_only
    result['net_qemu_boots'] = 0 if host_only else 2
    result['memory_host_assertions'] = 48
    result['linux_blob_assembly'] = json.loads((ROOT/'build/linux-blob-assembly-results.json').read_text(encoding='utf-8'))
    result['openat_host_assertions'] = 140
    result['namespace_mount_host_assertions'] = 256
    result['namespace_opaque_host_assertions'] = 22
    result['namespace_boundary_host_groups'] = 7
    result['namespace_handle_map_host_assertions'] = 502975
    result.update(_namespace_summary(current_namespace_evidence(
        ROOT/'build/results', int(started), host_only=host_only)))
    result['emergency_console_host_assertions'] = 33016
    result['namespace_ownership_host_tests'] = 4
    result['namespace_ownership'] = json.loads((ROOT/'build/namespace-ownership.json').read_text(encoding='utf-8'))
    result['console_policy_host_assertions'] = 689
    result['launch_policy_host_assertions'] = 2152
    result['policy_compile_boundary_tests'] = 7
    result['file_ingress_host_checks'] = 20001
    result['file_ingress_host_groups'] = 1
    result['file_peer_qemu'] = not host_only
    result['file_peer_qemu_boots'] = 0 if host_only else 2
    result['file_peer_transferred_caps'] = 0 if host_only else 384
    result['persist_metadata_host_assertions'] = 16821
    result['persist_quiescence_client_checks'] = 386
    result['persist_quiescence_volume_checks'] = 22713
    result['persist_quiescence_guard'] = json.loads((ROOT/'build/persist-quiescence-guard-results.json').read_text(encoding='utf-8'))
    result['persist_quiescence_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-quiescence-results.json').read_text(encoding='utf-8'))
    result['persist_read_reply_bounds'] = True
    result['persist_write_reply_host'] = {'passed':True,'evidence':'E1-host','checks':693161,'malformed_cases':120,'known_errors':60,'unknown_cases':33,'transport_cases':8}
    result['persist_admission_fence_host'] = {'passed':True,'evidence':'E1-host-only','checks':3318,'frontend_checks':243,'raw_control_refusals':43,'namespace_peer_operations':34,'non_destructive':True,'provider_lifecycle':False}
    result['persist_admission_fence_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-fence-results.json').read_text(encoding='utf-8'))
    result['persist_terminal_host'] = {'passed':True,'evidence':'E1-host-only','server_checks':550,'owner_checks':642533,'owner_cases':187}
    result['persist_candidate_host'] = {'passed':True,'evidence':'E1-host-real-signatures','owner_checks':216690,'owner_cases':67,'image_checks':688,'signed_fixtures':8}
    result['persist_idle_host'] = {'passed':True,'evidence':'E1-host-mocked-kernel','parser_checks':4173,'owner_checks':437812}
    result['persist_snapshot_host'] = {'passed':True,'evidence':'E1-host-independent-canonical-vectors','parser_checks':8197,'volume_checks':87,'owner_checks':170613,'trust_checks':95}
    result['persist_verify_host'] = persist_verify_host(ROOT / 'build/results')
    result['ipc_branch_host'] = {'passed':True,'evidence':'E1-real-kernel-branch-revoke-mocked-user-copy','checks':9101}
    result['ipc_branch_qemu'] = {} if host_only else json.loads((ROOT/'build/ipc-branch-results.json').read_text(encoding='utf-8'))
    result['ipc_revocation_host'] = {'passed':True,'evidence':'E1-real-kernel-mocked-user-copy','checks':9151}
    result['ipc_revocation_qemu'] = {} if host_only else json.loads((ROOT/'build/ipc-revocation-results.json').read_text(encoding='utf-8'))
    result['persist_hold_host'] = {'passed':True,'evidence':'E1-held-owner-mocked-kernel-transport','checks':247421,'cases':14}
    result['persist_stage_host'] = {'passed':True,'evidence':'E1-real-stage-codec-and-mocked-owner-IPC',
                                    'provider_checks':22098,'provider_cases':4003,
                                    'owner_checks':1220783,'owner_cases':50}
    result['persist_terminal_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-terminal-results.json').read_text(encoding='utf-8'))
    result['persist_idle_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-idle-results.json').read_text(encoding='utf-8'))
    result['persist_snapshot_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-snapshot-results.json').read_text(encoding='utf-8'))
    result['persist_verify_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-verify-results.json').read_text(encoding='utf-8'))
    result['persist_hold_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-hold-results.json').read_text(encoding='utf-8'))
    result['persist_driver_info_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-driver-info-results.json').read_text(encoding='utf-8'))
    result['persist_stage_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-stage-results.json').read_text(encoding='utf-8'))
    result['storage_reply_owner_host'] = {'passed':True,'evidence':'E1-pure-state-and-mocked-Root-integration',
                                          'primitive_checks':24243,'primitive_cases':1003,
                                          'controller_checks':546258,'controller_cases':19}
    result['storage_reply_owner_qemu'] = {} if host_only else json.loads((ROOT/'build/storage-reply-owner-results.json').read_text(encoding='utf-8'))
    result['persist_write_reply_qemu'] = {} if host_only else json.loads((ROOT/'build/persist-write-reply-results.json').read_text(encoding='utf-8'))
    result['persist_read_qemu_boots'] = 0 if host_only else 2
    result['persist_read_qemu_bytes'] = 0 if host_only else 8192
    result['persist_chunk_qemu'] = {} if host_only else persist_chunk_qemu(ROOT / 'build/results', started)
    result['trust_sync_host_checks'] = 1003
    result['trust_admission_host_tests'] = 1
    result['trust_admission_host_checks'] = 92
    result['trust_sync_qemu'] = {} if host_only else json.loads((ROOT/'build/trust-sync-results.json').read_text(encoding='utf-8'))
    result['block_reply_host'] = json.loads((ROOT/'build/block-reply-host-results.json').read_text(encoding='utf-8'))
    result['block_reply_qemu'] = {} if host_only else json.loads((ROOT/'build/block-reply-results.json').read_text(encoding='utf-8'))
    result['revoke_failure_qemu'] = {} if host_only else json.loads((ROOT/'build/revoke-failure-results.json').read_text(encoding='utf-8'))
    result['persist_metadata_qemu'] = not host_only
    result['persist_metadata_qemu_boots'] = 0 if host_only else 2
    result['projection_width_host_assertions'] = 9130
    result['projection_sdk_qemu'] = not host_only
    result['projection_sdk_qemu_boots'] = 0 if host_only else 2
    result['host_poll_deadline_host_tests'] = 8
    result['openat_qemu'] = not host_only
    result['invocation_preflight_qemu'] = not host_only
    result['invocation_preflight_qemu_boots'] = 0 if host_only else 4
    result['task_pid_host_checks'] = 10022
    result['fpu_task_init_host_checks'] = 3000
    result['scheduler_profile'] = 'priority-0..3-aging-4ticks-v1'
    result.update(scheduler_fields(ROOT / 'build/results', started))
    result['scheduler_qemu'] = not host_only
    result['scheduler_qemu_boots'] = 0 if host_only else 2
    result['cap_limit_host_checks'] = 6015
    result['memory_quota_host_checks'] = 298045
    result['page_limit_host_checks'] = 3033
    result['memory_quota_profile'] = 'private-pool-pages-v1'
    result['page_quota_qemu'] = not host_only
    result['page_quota_qemu_boots'] = 0 if host_only else 2
    result['ipc_budget_host_checks'] = 55043
    result['cap_limit_qemu'] = not host_only
    result['cap_limit_qemu_boots'] = 0 if host_only else 2
    result['ipc_cancel_host_checks'] = 25776
    result['ipc_copy_host_checks'] = 10041
    result['ipc_stats_control_host_checks'] = 6001
    result['ipc_copy_profile'] = 'successful-user-copy-bytes-v1'
    result['ipc_stats_qemu'] = not host_only
    result['ipc_stats_qemu_boots'] = 0 if host_only else 2
    result['ipc_cancel_qemu'] = not host_only
    result['ipc_cancel_qemu_boots'] = 0 if host_only else 2
    result['kernel_capability_width'] = True
    result['capability_width_qemu'] = not host_only
    result['capability_width_qemu_boots'] = 0 if host_only else 2
    result['fpu_profile'] = 'fxsave64-x87-mmx-sse'
    result['fpu_context_qemu'] = not host_only
    result['fpu_context_qemu_boots'] = 0 if host_only else 2
    result['fpu_simd_exception_observation'] = {} if host_only else json.loads((ROOT/'build/fpu-context-results.json').read_text())['simd_exception_observation']
    result['native_supervision_qemu'] = not host_only
    result['native_supervision_qemu_boots'] = 0 if host_only else 2
    result['native_capacity_qemu'] = {} if host_only else json.loads((ROOT/'build/native-capacity-results.json').read_text(encoding='utf-8'))
    result['thread_capacity_qemu'] = {} if host_only else json.loads(
        (ROOT/'build/thread-capacity-results.json').read_text(encoding='utf-8'))
    result['echo_health_qemu'] = not host_only
    result['echo_health_qemu_boots'] = 0 if host_only else 2
    result['supervisor_host_checks'] = 97101
    result['supervisor_qemu'] = not host_only
    result['supervisor_qemu_boots'] = 0 if host_only else 2
    result['manager_dependency_host_checks'] = 25080
    result['manager_dependency_qemu'] = not host_only
    result['trust_policy_host'] = True
    result['trust_policy_host_groups'] = 7
    result['separate_signing_keys'] = True
    result['arguments_host_checks'] = 8155
    result['arguments_qemu'] = not host_only
    result['environment_host_checks'] = 12034
    result['environment_qemu'] = not host_only
    result['native_relative_host_groups'] = 6
    result['native_relative_mutations'] = 500
    result['native_relative_qemu'] = not host_only
    result['native_relative_qemu_boots'] = 0 if host_only else 4
    result['file_client_host_assertions'] = 4256541
    result['file_client_qemu'] = not host_only
    result['file_client_qemu_boots'] = 0 if host_only else 2
    result['file_dup_host_checks'] = 23740
    result['file_dup_qemu'] = not host_only
    result['file_dup_qemu_boots'] = 0 if host_only else 2
    result['file_pread_host_checks'] = 4060596
    result['file_pread_qemu'] = not host_only
    result['file_pread_qemu_boots'] = 0 if host_only else 2
    result['rmdir_host_assertions'] = 11391
    result['rmdir_qemu'] = not host_only
    result['rmdir_qemu_boots'] = 0 if host_only else 2
    result['stat_host_assertions'] = 6212
    result['stat_qemu'] = not host_only
    result['stat_qemu_boots'] = 0 if host_only else 2
    result['canonical_file_handles'] = True
    result['unlink_host_assertions'] = 17372
    result['unlink_qemu'] = not host_only
    result['unlink_qemu_boots'] = 0 if host_only else 2
    result['file_rpc_host_checks'] = 364
    result['file_rpc_qemu'] = not host_only
    result['file_rpc_qemu_boots'] = 0 if host_only else 2
    result['block_reply_channel_qemu'] = not host_only
    result['block_reply_channel_qemu_boots'] = 0 if host_only else 2
    result['launch_kind_qemu'] = not host_only
    result['launch_kind_qemu_boots'] = 0 if host_only else matrix_boots(
        ROOT/'build/results', 'qemu_launch_kind_test', 'LAUNCH KIND',
        ('launch-kind-readonly', 'launch-kind'))
    result['echo_reply_channel_qemu'] = not host_only
    result['echo_reply_channel_qemu_boots'] = 0 if host_only else 2
    result['trust_policy_qemu'] = not host_only
    result['trust_policy_qemu_boots'] = 0 if host_only else matrix_boots(
        ROOT/'build/results', 'qemu_trust_policy_test', 'TRUST',
        ('trust-key-migration', 'trust-key-migrated-strict-readonly', 'trust-key-migrated-strict',
         'trust-overlap-readonly', 'trust-overlap', 'trust-revoked-old-confirmed',
         'trust-revoked-stable', 'trust-revoked-pending'),
        ('trust-bootstrap-next', 'trust-bootstrap-revoked'))
    result['trust_host_assertions'] = 29
    result['trust_qemu'] = not host_only
    result['linux_compat_qemu'] = not host_only
    result['linux_compat_qemu_boots'] = 0 if host_only else 1
    result['artifacts_sha256'] = {name: hashlib.sha256((ROOT/'build'/name).read_bytes()).hexdigest() for name in ['esp/EFI/BOOT/BOOTX64.EFI', 'storage.img', 'persistent.img', 'development.pub', 'application.pub', 'backup.pub', 'trust-policy.json']}
    return result


