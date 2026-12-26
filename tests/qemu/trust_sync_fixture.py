"""Build a temporary signed provider and always restore the production EFI."""
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import struct
import sys
from qemu_persist_test import ROOT
sys.path.insert(0,str(ROOT/'tools'))
import build
from sfpack import pack,bundle

STATE=ROOT/'.cache/trust-sync-fixture-state.json'
BACKUP=ROOT/'.cache/trust-sync-fixture-backup'
FILES=('build/bundle.bin','build/payload.S','build/esp/EFI/BOOT/BOOTX64.EFI')


def write_state(value):
    path=STATE.with_suffix('.tmp');path.write_text(json.dumps(value,indent=2)+'\n',encoding='utf-8');path.replace(STATE)


def restore():
    assert Path.cwd().resolve()==ROOT
    if not STATE.exists():return
    state=json.loads(STATE.read_text(encoding='utf-8'))
    if not state.get('active'):return
    assert set(state['files'])==set(FILES)
    contents={}
    for i,name in enumerate(FILES):
        target=(ROOT/name).resolve();assert target.is_relative_to(ROOT)
        data=(BACKUP/(str(i)+'.bin')).read_bytes()
        assert hashlib.sha256(data).hexdigest()==state['files'][name],name
        contents[name]=data
    for name,data in contents.items():(ROOT/name).write_bytes(data)
    assert all(hashlib.sha256((ROOT/n).read_bytes()).hexdigest()==h for n,h in state['files'].items())
    state.update(active=False,restored=True);write_state(state)


def packages(data):
    magic,count,total=struct.unpack_from('<4sIQ',data)
    assert magic==b'SFB1' and total==len(data) and 0<count<=1024 and 16+count*48<=total
    result=[]
    for i in range(count):
        raw,offset,size=struct.unpack_from('<32sQQ',data,16+i*48)
        assert offset>=16+count*48 and offset+size<=len(data)
        result.append((raw.split(b'\0',1)[0].decode('ascii'),data[offset:offset+size]))
    assert len({name for name,_ in result})==count
    return result


@contextmanager
def provider(source='tests/fixtures/persist_trust_fault.c',revoke_error=-10,write_reply='zero',terminal_mode=1,idle_mode=1,snapshot_mode=1,verify_mode=1,stage_mode=1,driver_info_mode=1):
    assert Path.cwd().resolve()==ROOT
    assert source in ('tests/fixtures/persist_trust_fault.c','tests/fixtures/persist_revoke_failure.c','tests/fixtures/persist_write_reply_fault.c','tests/fixtures/persist_terminal_fault.c','tests/fixtures/persist_idle_fault.c','tests/fixtures/persist_snapshot_fault.c','tests/fixtures/persist_verify_fault.c','tests/fixtures/persist_stage_fault.c','tests/fixtures/persist_driver_info_fault.c')
    assert revoke_error in (-10,-20)
    assert write_reply in ('zero','excess')
    assert terminal_mode in (1,2,3)
    assert idle_mode in (1,2,3)
    assert snapshot_mode in (1,2)
    assert verify_mode in (1,2)
    assert stage_mode in (1,2)
    assert driver_info_mode in (1,2)
    other=ROOT/'.cache/block-reply-fixture-state.json'
    assert not other.exists() or not json.loads(other.read_text(encoding='utf-8'))['active'],'Do not overlap signed fixtures'
    restore();BACKUP.mkdir(parents=True,exist_ok=True)
    hashes={}
    for i,name in enumerate(FILES):
        data=(ROOT/name).read_bytes();(BACKUP/(str(i)+'.bin')).write_bytes(data);hashes[name]=hashlib.sha256(data).hexdigest()
    write_state({'active':True,'restored':False,'files':hashes})
    try:
        shared=build.objects('trust-fault-common',['services/start.S','services/memory.c','services/libsf.c','services/arguments.c'],extra=build.USER_SECTIONS)
        sources=[source,'services/persist_terminal.c','services/persist_idle.c','services/persist_snapshot.c','services/persist_verify.c','services/persist_stage.c', 'services/persist_driver_info.c','services/persist_metadata.c','services/persistence.c','services/persist_volume.c','services/fs_driver.c','services/fat32.c','services/ext2.c','services/gpt.c','services/fat_store.c','services/update.c','services/version.c',*build.CRYPTO]
        if source.endswith('persist_driver_info_fault.c'):
            definitions=['-DDRIVER_INFO_FAULT_MODE='+str(driver_info_mode)]
        elif source.endswith('persist_stage_fault.c'):
            definitions=['-DSTAGE_FAULT_MODE='+str(stage_mode)]
        elif source.endswith('persist_verify_fault.c'):
            definitions=['-DVERIFY_FAULT_MODE='+str(verify_mode)]
        elif source.endswith('persist_snapshot_fault.c'):
            definitions=['-DSNAPSHOT_FAULT_MODE='+str(snapshot_mode)]
        elif source.endswith('persist_idle_fault.c'):
            definitions=['-DIDLE_FAULT_MODE='+str(idle_mode)]
        elif source.endswith('persist_terminal_fault.c'):
            definitions=['-DTERM_FAULT_MODE='+str(terminal_mode)]
        elif source.endswith('persist_write_reply_fault.c'):
            definitions=['-DSF_WRITE_REPLY_EXCESS='+str(int(write_reply=='excess'))]
        else:
            definitions=[] if source.endswith('persist_trust_fault.c') else ['-DSF_REVOKE_FAILURE_STATUS='+str(revoke_error)]
        image=build.link_elf('trust-fault-persist',shared+build.objects('trust-fault-persist',sources,extra=[*build.USER_SECTIONS,*definitions]),'services/user.ld')
        build.check_rw_budget('sf-persist',ROOT/'build/trust-fault-persist.elf')
        replacement=pack({'module_id':'org.spiritfox.persist','version':'0.1.0','category':'service','requested_caps':[],'resource_limits':{'memory':524288}},image,1,(ROOT/'.keys/development.seed').read_bytes())
        original=packages((ROOT/'build/bundle.bin').read_bytes());assert sum(n=='sf-persist.sfmod' for n,_ in original)==1
        (ROOT/'build/bundle.bin').write_bytes(bundle([(n,replacement if n=='sf-persist.sfmod' else data) for n,data in original]))
        build.build_efi()
        yield
    finally:restore()


if __name__=='__main__':
    if sys.argv[1:]!=['--restore']:raise SystemExit('Use --restore for saved fixture cleanup')
    restore();print('Production trust fixture artifacts restored or already clean',flush=True)
