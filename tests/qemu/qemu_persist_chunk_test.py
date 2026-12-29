"""Real FAT32 staging, signed trial/confirmation and disk-driver reattachment."""
import hashlib
import json
from pathlib import Path
import tempfile

EMPTY = '/bin/diskexit.sfk'
SIGNED = '/bin/diskhello.sfk'
NOTE = 'CHUNK-PRESERVED'
PROFILE = 'PERSIST CHUNK PROFILE '
FINAL = 'PERSIST CHUNK QEMU PASS: '


def require(ok, why):
    if not ok:
        raise AssertionError(why)


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.digest()


def fixture(seed):
    from qemu_persist_test import mkfat, replace_base, resource_files
    files = resource_files(seed)
    package = files[SIGNED]
    require(len(seed) == mkfat.DISK_BYTES and bool(files[EMPTY]), 'unexpected seed layout')
    require(8192 < len(package) <= 16384, 'real signed package must span 3-4 IPC payloads')
    image = replace_base(seed, {EMPTY: b''})
    files[EMPTY] = b''
    require(resource_files(image) == files, 'resource fixture changed another file')
    require(memoryview(image)[mkfat.VOLUME_BYTES:] == memoryview(seed)[mkfat.VOLUME_BYTES:],
            'fixture changed the persist volume')
    return image, package


def command(vm, cmd, *expected):
    # Consume the current prompt before the next command. Never accept its echo,
    # an earlier command's output or a trust count accompanied by a sync error.
    start = vm.send(cmd)
    vm.expect('fox> ', start, timeout=45)
    text = bytes(vm.output[start:]).decode(errors='replace').replace('\r', '')
    require(text.endswith('fox> '), cmd + ': missing prompt')
    lines = text[:-len('fox> ')].splitlines()
    for line in expected:
        require(line in lines and line != cmd, cmd + ': missing result: ' + line)
    if cmd == 'trust':
        require(not any('trust: sync unavailable' in s for s in lines), 'trust sync failed')


def refusal_phase(vm, disk, package, phase):
    from qemu_persist_test import snapshot
    before = disk.read_bytes()
    generation, _, files = snapshot(before)
    staged = files['/slots/a.sfk']
    require(staged == package and files['/notes/user'] == NOTE.encode(), 'stored bytes differ')
    require(files['/boot/current'][8] == phase, 'wrong on-disk selector phase')
    saved = hashlib.sha256(before).digest()
    del before
    rejected = 0
    for _ in range(4):
        for operation, result in (('install', 'install'), ('revoke-key', 'revoke')):
            command(vm, operation + ' /disk' + EMPTY, result + ': failed code=3')
            rejected += 1
        command(vm, 'trust', 'trust: anchors=3 revoked=0')
        command(vm, 'run hello.sfk', 'Hello from hello.sfk!', 'sfexec: exit 0')
        require(fingerprint(disk) == saved, 'invalid input or ordinary launch wrote to disk')
    command(vm, 'cat /persist/notes', NOTE)
    after = disk.read_bytes()
    require(hashlib.sha256(after).digest() == saved and snapshot(after)[0] == generation,
            'refusals changed generation or contents')
    return rejected, len(staged)


def profile(work, image, package, modern, base, base_hash):
    from qemu_persist_test import VM
    label = 'modern' if modern else 'legacy'
    disk = work / (label + '.img')
    with disk.open('xb') as stream:
        stream.write(image)
    vm = VM(disk, 'persist-chunk-' + label, iommu=modern)
    clean = False
    reattached = 0
    try:
        vm.boot('PERSIST READY')
        vm.expect('fox> ', 0)
        require((b'[VIRTIO] modern ACCESS_PLATFORM transport' in vm.output) == modern and
                b'[VIRTIO] flush-capable write service in ring 3' in vm.output, 'wrong transport')
        command(vm, 'whoami', 'whoami: name=root uid=0 gid=0 session=1 home=/home/root')
        command(vm, 'trust', 'trust: anchors=3 revoked=0')
        command(vm, 'write /persist/notes ' + NOTE, 'write: OK')
        command(vm, 'install /disk' + SIGNED, 'install: COMMITTED')
        command(vm, 'persist', 'update: PENDING good=- candidate=a')
        pending, size = refusal_phase(vm, disk, package, 1)
        command(vm, 'run installed', 'Hello from diskhello.sfk!', 'update: CONFIRMED', 'sfexec: exit 0')
        command(vm, 'persist', 'update: STABLE good=a candidate=-')
        stable, final_size = refusal_phase(vm, disk, package, 0)
        require(size == final_size, 'length changed at confirmation')
        saved = fingerprint(disk)
        for _ in range(2):
            command(vm, 'unmount /disk', 'disk: UNMOUNTED')
            command(vm, 'stop disk', 'disk: STOPPED')
            command(vm, 'start disk', 'disk: ACTIVE')
            command(vm, 'mount /disk', 'disk: MOUNTED')
            command(vm, 'persist', 'update: STABLE good=a candidate=-')
            command(vm, 'trust', 'trust: anchors=3 revoked=0')
            command(vm, 'run installed', 'Hello from diskhello.sfk!', 'sfexec: exit 0')
            command(vm, 'cat /persist/notes', NOTE)
            require(fingerprint(disk) == saved, 'reattach changed stable disk')
            reattached += 1
        command(vm, 'echo', 'echo: ping')
        clean = True
    finally:
        vm.close(clean)
    boots = bytes(vm.output).replace(b'\r', b'').splitlines().count(b'BOOT TESTS PASSED')
    require(boots == 1 and pending == stable == 8 and reattached == 2, 'incomplete profile')
    require(fingerprint(disk) == saved and fingerprint(base) == base_hash, 'post-shutdown disk mismatch')
    row = dict(passed=True, guest_boots=boots, empty_file_rejections=pending + stable,
               stage_bytes=size, package_chunks=(size + 4095) // 4096,
               driver_reattach_cycles=reattached, base_disk_unchanged=True)
    print(PROFILE + label + ': ' + json.dumps(row, sort_keys=True), flush=True)
    return row


def aggregate(rows):
    require(set(rows) == {'legacy', 'modern'}, 'both transports required')
    a, b = rows['legacy'], rows['modern']
    size, chunks = a['stage_bytes'], a['package_chunks']
    require(8192 < size <= 16384 and chunks == (size + 4095) // 4096, 'bad package size')
    for r in (a, b):
        require(all(type(r[k]) is int for k in ('guest_boots', 'empty_file_rejections', 'stage_bytes',
                                               'package_chunks', 'driver_reattach_cycles')), 'invalid counters')
        require(r['passed'] is True and r['base_disk_unchanged'] is True and
                (r['guest_boots'], r['empty_file_rejections'], r['driver_reattach_cycles']) == (1, 16, 2)
                and (r['stage_bytes'], r['package_chunks']) == (size, chunks), 'profile mismatch')
    result = dict(a)
    for key in ('guest_boots', 'empty_file_rejections', 'driver_reattach_cycles'):
        result[key] = a[key] + b[key]
    return result


def run():
    build = Path(__file__).resolve().parents[2] / 'build'
    output = build / 'persist-chunk-results.json'
    output.unlink(missing_ok=True)  # Invalidate the last run even on fixture/import failure.
    require(__debug__, 'optimized Python would disable checks in shared QEMU helpers')
    try:
        base = build / 'persistent.img'
        seed = base.read_bytes()
        base_hash = hashlib.sha256(seed).digest()
        image, package = fixture(seed)
        del seed
        # Each transport gets a newly created private disk, never the base image.
        with tempfile.TemporaryDirectory(prefix='chunk-regression-', dir=build) as name:
            work = Path(name)
            rows = {label: profile(work, image, package, modern, base, base_hash)
                    for label, modern in (('legacy', False), ('modern', True))}
            result = aggregate(rows)
            require(fingerprint(base) == base_hash, 'original persistent.img changed')
            tmp = work / 'complete.json'
            tmp.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
            tmp.replace(output)
        print(FINAL + json.dumps(result, sort_keys=True), flush=True)
    except BaseException:
        output.unlink(missing_ok=True)
        raise


if __name__ == '__main__':
    run()
