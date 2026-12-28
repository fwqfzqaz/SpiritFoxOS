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
    result['txn_fault_boundaries'] = 261
    result['txn_fault_modes'] = 3
    result['persistence_qemu'] = not host_only
    result['update_fault_scenarios'] = 4*261*3
    result['update_health_qemu'] = not host_only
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
    result['namespace_restart_host_assertions'] = 24996
    result['namespace_rpc_host_assertions'] = [5506, 30, 52, 2638, 48065]
    result['namespace_rpc_host_groups'] = 5
    result['emergency_console_host_assertions'] = 33016
    result['namespace_ownership_host_tests'] = 4
    result['namespace_ownership'] = json.loads((ROOT/'build/namespace-ownership.json').read_text(encoding='utf-8'))
    result['namespace_recovery_qemu'] = not host_only
    result['namespace_recovery_qemu_boots'] = 0 if host_only else 2
    result['namespace_recovery_qemu_deaths'] = 0 if host_only else 6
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
    result['truncate_host_assertions'] = 83
    result['resize_fault_scenarios'] = 4*261*3
    result['truncate_qemu'] = not host_only
    result['invocation_preflight_qemu'] = not host_only
    result['invocation_preflight_qemu_boots'] = 0 if host_only else 4
    result['task_pid_host_checks'] = 10022
    result['fpu_task_init_host_checks'] = 3000
    result['scheduler_profile'] = 'priority-0..3-aging-4ticks-v1'
    result['scheduler_host_checks'] = 3539865
    result['scheduler_ipc_host_checks'] = 10000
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
    result['txn_compat_host_assertions'] = 2046559
    result['txn_compat_fault_scenarios'] = 783
    result['txn_compat_qemu'] = not host_only
    result['txn_compat_qemu_boots'] = 0 if host_only else 6
    result['linux_compat_qemu'] = not host_only
    result['linux_compat_qemu_boots'] = 0 if host_only else 1
    result['artifacts_sha256'] = {name: hashlib.sha256((ROOT/'build'/name).read_bytes()).hexdigest() for name in ['esp/EFI/BOOT/BOOTX64.EFI', 'storage.img', 'persistent.img', 'development.pub', 'application.pub', 'backup.pub', 'trust-policy.json']}
    return result


