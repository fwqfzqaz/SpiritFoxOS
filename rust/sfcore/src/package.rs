//! 包清单（CBOR）解析与原生 ABI 元数据校验，从 `services/package.c` 等价迁移。
//!
//! 本模块只处理已通过容器布局检查的清单字节：有界游标、错误码、纯计算，
//! 不发起系统调用、不触碰设备状态，也不做签名验证（Ed25519 留在 C 侧）。
//! 输入全部来自不可信包文件，因此每次推进游标前都先做 `span` 边界判断，
//! 游标深度与集合长度均有上限。
//!
//! 与 C 实现保持逐位一致：错误码、边界判定、游标末尾位置、
//! 以及 `strcmp` 式的 NUL 截断比较全部沿用原语义。

use crate::ffi::{
    SfPackage, SF_ABI, SF_BAD_FORMAT, SF_IMAGE_MAX, SF_INVALID,
    SF_NATIVE_EXPORT_MAX, SF_NATIVE_IMPORT_MAX, SF_NATIVE_NAME_MAX, SF_NATIVE_RELATIVE,
    SF_NATIVE_ROLE_LIBRARY, SF_NATIVE_STATIC, SF_NOT_FOUND, SF_NO_SPACE, SF_OK, SF_PACKAGE_MAX,
    SF_RELOCATION_MAX,
};
use core::ffi::{c_char, c_int, c_uint};

/// CBOR 文本键长度上限（清单键均为短标识符）。
const KEY_MAX: usize = 64;

// ---------- 通用有界辅助 ----------

fn span(a: u64, n: u64, limit: u64) -> bool {
    a <= limit && n <= limit - a
}

unsafe fn bytes<'a>(p: *const u8, n: u64) -> &'a [u8] {
    core::slice::from_raw_parts(p, n as usize)
}

unsafe fn le64(p: *const u8) -> u64 {
    let mut v = 0u64;
    let mut i = 8;
    while i > 0 {
        i -= 1;
        v = (v << 8) | *p.add(i) as u64;
    }
    v
}

unsafe fn le32(p: *const u8) -> u32 {
    (*p as u32) | ((*p.add(1) as u32) << 8) | ((*p.add(2) as u32) << 16) | ((*p.add(3) as u32) << 24)
}

/// 以 NUL 截断后的 C 字符串内容（等价于对 `char[]` 调用 `strlen`）。
unsafe fn cstr(p: *const c_char) -> &'static [u8] {
    let mut n = 0usize;
    while *p.add(n) != 0 {
        n += 1;
    }
    bytes(p as *const u8, n as u64)
}

/// `strcmp(buf, want) == 0`：两侧都在首个 NUL 处截断。
fn cstr_eq(buf: &[u8], want: &[u8]) -> bool {
    cstr_bytes(buf) == want
}

/// 缓冲区中首个 NUL 之前的内容。
fn cstr_bytes(buf: &[u8]) -> &[u8] {
    let end = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
    &buf[..end]
}

/// UTF-8 校验：拒绝 NUL、过长编码、代理区与越界码点（与 C 版逐分支一致）。
unsafe fn utf8(mut p: *const u8, mut n: u64) -> bool {
    while n != 0 {
        let lead = *p as u32;
        p = p.add(1);
        n -= 1;
        if lead == 0 {
            return false;
        }
        if lead < 128 {
            continue;
        }
        let (k, mut c, min): (u64, u32, u32) = if (0xc2..=0xdf).contains(&lead) {
            (1, lead & 31, 128)
        } else if (0xe0..=0xef).contains(&lead) {
            (2, lead & 15, 2048)
        } else if (0xf0..=0xf4).contains(&lead) {
            (3, lead & 7, 65536)
        } else {
            return false;
        };
        if n < k {
            return false;
        }
        let mut left = k;
        while left > 0 {
            if (*p & 192) != 128 {
                return false;
            }
            c = (c << 6) | (*p & 63) as u32;
            p = p.add(1);
            n -= 1;
            left -= 1;
        }
        if c < min || c > 0x10ffff || (0xd800..=0xdfff).contains(&c) {
            return false;
        }
    }
    true
}

// ---------- CBOR 游标 ----------

struct Cbor {
    p: *const u8,
    end: *const u8,
}

impl Cbor {
    fn at(p: *const u8, end: *const u8) -> Self {
        Cbor { p, end }
    }

    fn remaining(&self) -> u64 {
        (self.end as usize).wrapping_sub(self.p as usize) as u64
    }

    unsafe fn skip(&mut self, n: u64) {
        self.p = self.p.add(n as usize);
    }
}

/// 读取一项头部：返回主类型与参数；过长编码（非最简形式）视为非法。
unsafe fn head(c: &mut Cbor, t: &mut u8, v: &mut u64) -> bool {
    if c.p == c.end {
        return false;
    }
    let b = *c.p;
    c.p = c.p.add(1);
    *t = b >> 5;
    let a = b & 31;
    if a < 24 {
        *v = a as u64;
        return true;
    }
    let n: u64 = match a {
        24 => 1,
        25 => 2,
        26 => 4,
        27 => 8,
        _ => 0,
    };
    if n == 0 || c.remaining() < n {
        return false;
    }
    let mut value = 0u64;
    let mut i = 0;
    while i < n {
        value = (value << 8) | *c.p as u64;
        c.p = c.p.add(1);
        i += 1;
    }
    *v = value;
    value
        >= match n {
            1 => 24,
            2 => 256,
            4 => 65536,
            _ => 0x1_0000_0000,
        }
}

/// 跳过一项：深度上限 16，映射键必须严格升序且为已校验的文本。
unsafe fn item(c: &mut Cbor, depth: u32) -> bool {
    if depth > 16 {
        return false;
    }
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(c, &mut t, &mut n) {
        return false;
    }
    if t < 2 {
        return true;
    }
    if t == 2 || t == 3 {
        if !span(0, n, c.remaining()) || (t == 3 && !utf8(c.p, n)) {
            return false;
        }
        c.skip(n);
        return true;
    }
    if t == 7 {
        return n == 20 || n == 21 || n == 22;
    }
    if t != 4 && t != 5 {
        return false;
    }
    if n > 65536 {
        return false;
    }
    let mut prev: *const u8 = core::ptr::null();
    let mut plen = 0u64;
    let mut i = 0u64;
    while i < n {
        if t == 5 {
            let start = c.p;
            let mut kt = 0u8;
            let mut len = 0u64;
            if !head(c, &mut kt, &mut len) || kt != 3 || !span(0, len, c.remaining()) || !utf8(c.p, len) {
                return false;
            }
            c.skip(len);
            let size = (c.p as usize).wrapping_sub(start as usize) as u64;
            if !prev.is_null() && (size < plen || (size == plen && bytes(start, size) <= bytes(prev, size))) {
                return false;
            }
            prev = start;
            plen = size;
        }
        if !item(c, depth + 1) {
            return false;
        }
        i += 1;
    }
    true
}

/// 清单整体校验：必须是单个合法映射且恰好用尽全部字节。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_validate(manifest: *const u8, bytes_len: u64) -> c_int {
    if manifest.is_null() {
        return SF_BAD_FORMAT;
    }
    if bytes_len == 0 {
        return SF_BAD_FORMAT;
    }
    let mut c = Cbor::at(manifest, manifest.add(bytes_len as usize));
    // 与 C 版一致：顶层必须是映射，且整段字节恰好被一个条目用尽。
    if (*manifest >> 5) != 5 || !item(&mut c, 0) || c.p != c.end {
        return SF_BAD_FORMAT;
    }
    SF_OK
}

// ---------- 清单查询 ----------

/// 在顶层映射中定位 `key`，返回值为该键之后的游标（仅匹配时写回）。
unsafe fn manifest_value(p: &SfPackage, key: &[u8], out: &mut Cbor) -> c_int {
    let mut c = Cbor::at(p.manifest, p.manifest.add(p.manifest_bytes as usize));
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 5 {
        return SF_BAD_FORMAT;
    }
    let mut i = 0u64;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return SF_BAD_FORMAT;
        }
        let match_key = len == key.len() as u64 && bytes(c.p, len) == key;
        c.skip(len);
        if match_key {
            *out = Cbor::at(c.p, c.end);
            return 0;
        }
        if !item(&mut c, 1) {
            return SF_BAD_FORMAT;
        }
        i += 1;
    }
    SF_NOT_FOUND
}

/// 读取顶层文本字段；成功时写入 NUL 终止的 UTF-8 字节串。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_text(p: *const SfPackage, key: *const c_char, out: *mut c_char, size: usize) -> c_int {
    if p.is_null() {
        return SF_INVALID;
    }
    let p = &*p;
    let key = cstr(key);
    let mut c = Cbor::at(p.manifest, p.manifest.add(p.manifest_bytes as usize));
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 5 {
        return SF_BAD_FORMAT;
    }
    let mut i = 0u64;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return SF_BAD_FORMAT;
        }
        let match_key = len == key.len() as u64 && bytes(c.p, len) == key;
        c.skip(len);
        if match_key {
            if !head(&mut c, &mut t, &mut len) || t != 3 || len >= size as u64 || !span(0, len, c.remaining()) {
                return SF_BAD_FORMAT;
            }
            core::ptr::copy_nonoverlapping(c.p, out as *mut u8, len as usize);
            *out.add(len as usize) = 0;
            return SF_OK;
        }
        if !item(&mut c, 1) {
            return SF_BAD_FORMAT;
        }
        i += 1;
    }
    SF_NOT_FOUND
}

/// 判断 `requested_caps` 是否包含给定能力名：命中返回 1，未声明/未命中返回 0。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_capability(p: *const SfPackage, capability: *const c_char) -> c_int {
    if p.is_null() {
        return SF_INVALID;
    }
    let p = &*p;
    let want = cstr(capability);
    let mut c = Cbor::at(p.manifest, p.manifest.add(p.manifest_bytes as usize));
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 5 {
        return SF_BAD_FORMAT;
    }
    let mut i = 0u64;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return SF_BAD_FORMAT;
        }
        let match_key = len == 14 && bytes(c.p, len) == b"requested_caps";
        c.skip(len);
        if match_key {
            let mut count = 0u64;
            if !head(&mut c, &mut t, &mut count) || t != 4 || count > 65536 {
                return SF_BAD_FORMAT;
            }
            let mut found = 0;
            let mut j = 0u64;
            while j < count {
                if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) || !utf8(c.p, len) {
                    return SF_BAD_FORMAT;
                }
                if len == want.len() as u64 && bytes(c.p, len) == want {
                    found = 1;
                }
                c.skip(len);
                j += 1;
            }
            return found;
        }
        if !item(&mut c, 1) {
            return SF_BAD_FORMAT;
        }
        i += 1;
    }
    0
}

/// `app_abi` 是否为当前 ABI：是返回 1，缺失或不匹配返回 0。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_app_abi(p: *const SfPackage) -> c_int {
    if p.is_null() {
        return 0;
    }
    let p = &*p;
    let mut c = Cbor::at(p.manifest, p.manifest.add(p.manifest_bytes as usize));
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 5 {
        return 0;
    }
    let mut i = 0u64;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return 0;
        }
        let match_key = len == 7 && bytes(c.p, len) == b"app_abi";
        c.skip(len);
        if match_key {
            let mut abi = 0u64;
            return (head(&mut c, &mut t, &mut abi) && t == 0 && abi == SF_ABI as u64) as c_int;
        }
        if !item(&mut c, 1) {
            return 0;
        }
        i += 1;
    }
    0
}

/// 应用清单预算检查：必须声明覆盖映射镜像且不超过包上限的 `resource_limits.memory`。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_app_budget(p: *const SfPackage) -> c_int {
    if p.is_null() {
        return 0;
    }
    let p = &*p;
    let mut c = Cbor::at(core::ptr::null(), core::ptr::null());
    if manifest_value(p, b"requested_caps", &mut c) != 0 {
        return 0;
    }
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 4 || n > 32 {
        return 0;
    }
    let mut i = 0u64;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || len == 0 || len > KEY_MAX as u64
            || !span(0, len, c.remaining()) || !utf8(c.p, len)
        {
            return 0;
        }
        c.skip(len);
        i += 1;
    }
    if manifest_value(p, b"resource_limits", &mut c) != 0 {
        return 0;
    }
    if !head(&mut c, &mut t, &mut n) || t != 5 || n == 0 || n > 16 {
        return 0;
    }
    let mut memory = 0u64;
    let mut declared = false;
    i = 0;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return 0;
        }
        let key = c.p;
        c.skip(len);
        if len == 6 && bytes(key, len) == b"memory" {
            if declared || !head(&mut c, &mut t, &mut memory) || t != 0 {
                return 0;
            }
            declared = true;
        } else if !item(&mut c, 1) {
            return 0;
        }
        i += 1;
    }
    if !declared {
        return 0;
    }
    let mut mapped = 0u64;
    for index in 0..p.count.min(64) as usize {
        let s = &p.sections[index];
        if s.type_ <= 3 {
            if mapped > u64::MAX - s.memory {
                return 0;
            }
            mapped += s.memory;
        }
    }
    (memory >= mapped && memory <= SF_PACKAGE_MAX) as c_int
}

// ---------- 原生导入/导出表 ----------

fn native_name_ok(p: &[u8]) -> bool {
    if p.is_empty() || p.len() > SF_NATIVE_NAME_MAX - 1 {
        return false;
    }
    for (i, &c) in p.iter().enumerate() {
        if !((c.is_ascii_uppercase()) || (c.is_ascii_lowercase()) || c == b'_' || (i != 0 && c.is_ascii_digit())) {
            return false;
        }
    }
    true
}

/// 解析单条导入/导出记录：必须恰好是 `{name, abi, <value_key>}` 三项。
unsafe fn native_entry(c: &mut Cbor, name: *mut c_char, abi: *mut c_char, value_key: &[u8], value: &mut u64) -> c_int {
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(c, &mut t, &mut n) || t != 5 || n != 3 {
        return SF_BAD_FORMAT;
    }
    let mut have_name = false;
    let mut have_abi = false;
    let mut have_value = false;
    for _ in 0..3 {
        let mut klen = 0u64;
        if !head(c, &mut t, &mut klen) || t != 3 || !span(0, klen, c.remaining()) {
            return SF_BAD_FORMAT;
        }
        let key = c.p;
        c.skip(klen);
        if klen == 4 && bytes(key, klen) == b"name" {
            let mut len = 0u64;
            if have_name || !head(c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining())
                || !native_name_ok(bytes(c.p, len))
            {
                return SF_BAD_FORMAT;
            }
            core::ptr::copy_nonoverlapping(c.p, name as *mut u8, len as usize);
            *name.add(len as usize) = 0;
            c.skip(len);
            have_name = true;
        } else if klen == 3 && bytes(key, klen) == b"abi" {
            let mut len = 0u64;
            if have_abi || !head(c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
                return SF_BAD_FORMAT;
            }
            if len != 13 || bytes(c.p, len) != b"libsf-posix-1" {
                return SF_BAD_FORMAT;
            }
            core::ptr::copy_nonoverlapping(c.p, abi as *mut u8, len as usize);
            *abi.add(len as usize) = 0;
            c.skip(len);
            have_abi = true;
        } else if klen == value_key.len() as u64 && bytes(key, klen) == value_key {
            let mut v = 0u64;
            if have_value || !head(c, &mut t, &mut v) || t != 0 || v >= SF_IMAGE_MAX {
                return SF_BAD_FORMAT;
            }
            *value = v;
            have_value = true;
        } else {
            return SF_BAD_FORMAT;
        }
    }
    if have_name && have_abi && have_value {
        0
    } else {
        SF_BAD_FORMAT
    }
}

/// 定位 `key` 对应的非空数组：返回表起始指针与元素个数上限校验后的计数。
unsafe fn native_table(p: &SfPackage, key: &[u8], maximum: u16) -> Result<(*const u8, u16), c_int> {
    let mut c = Cbor::at(core::ptr::null(), core::ptr::null());
    let r = manifest_value(p, key, &mut c);
    if r != 0 {
        return Err(r);
    }
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 4 || n == 0 || n > maximum as u64 {
        return Err(SF_BAD_FORMAT);
    }
    Ok((c.p, n as u16))
}

/// 读取第 `index` 条导入记录（名称、ABI、槽位 RVA）。
#[no_mangle]
pub unsafe extern "C" fn sf_native_import(
    p: *const SfPackage,
    index: c_uint,
    name: *mut c_char,
    abi: *mut c_char,
    slot: *mut u64,
) -> c_int {
    if p.is_null() {
        return SF_INVALID;
    }
    let p = &*p;
    if p.import_table.is_null() || index >= p.import_count as u32 {
        return SF_INVALID;
    }
    let mut c = Cbor::at(p.import_table, p.manifest.add(p.manifest_bytes as usize));
    for _ in 0..index {
        if !item(&mut c, 1) {
            return SF_BAD_FORMAT;
        }
    }
    native_entry(&mut c, name, abi, b"slot_rva", &mut *slot)
}

/// 读取第 `index` 条导出记录（名称、ABI、代码 RVA）。
#[no_mangle]
pub unsafe extern "C" fn sf_native_export(
    p: *const SfPackage,
    index: c_uint,
    name: *mut c_char,
    abi: *mut c_char,
    rva: *mut u64,
) -> c_int {
    if p.is_null() {
        return SF_INVALID;
    }
    let p = &*p;
    if p.export_table.is_null() || index >= p.export_count as u32 {
        return SF_INVALID;
    }
    let mut c = Cbor::at(p.export_table, p.manifest.add(p.manifest_bytes as usize));
    for _ in 0..index {
        if !item(&mut c, 1) {
            return SF_BAD_FORMAT;
        }
    }
    native_entry(&mut c, name, abi, b"rva", &mut *rva)
}

/// 读取运行时库模块名。
#[no_mangle]
pub unsafe extern "C" fn sf_native_library(p: *const SfPackage, out: *mut c_char, size: usize) -> c_int {
    sf_manifest_text(p, b"native_library\0".as_ptr() as *const c_char, out, size)
}

unsafe fn section_count(p: &SfPackage) -> usize {
    p.count.min(64) as usize
}

unsafe fn native_imports_validate(p: &mut SfPackage) -> c_int {
    let (table, count) = match native_table(p, b"native_imports", SF_NATIVE_IMPORT_MAX as u16) {
        Err(SF_NOT_FOUND) => return 0,
        Err(r) => return r,
        Ok(v) => v,
    };
    p.import_table = table;
    p.import_count = count;
    let mut names = [[0u8; SF_NATIVE_NAME_MAX]; SF_NATIVE_IMPORT_MAX];
    let mut slots = [0u64; SF_NATIVE_IMPORT_MAX];
    for i in 0..count as usize {
        let mut c = Cbor::at(table, p.manifest.add(p.manifest_bytes as usize));
        for _ in 0..i {
            if !item(&mut c, 1) {
                return SF_BAD_FORMAT;
            }
        }
        let mut name = [0u8; SF_NATIVE_NAME_MAX];
        let mut abi = [0u8; 32];
        let mut slot = 0u64;
        if native_entry(&mut c, name.as_mut_ptr() as *mut c_char, abi.as_mut_ptr() as *mut c_char, b"slot_rva", &mut slot) != 0 {
            return SF_BAD_FORMAT;
        }
        for j in 0..i {
            if cstr_eq(&names[j], cstr_bytes(&name)) || slots[j] == slot {
                return SF_BAD_FORMAT;
            }
        }
        names[i] = name;
        slots[i] = slot;
        if slot & 7 != 0 {
            return SF_BAD_FORMAT;
        }
        let mut writable = false;
        for index in 0..section_count(p) {
            let s = &p.sections[index];
            if s.type_ == 3 && slot >= s.rva && span(slot - s.rva, 8, s.memory) {
                writable = true;
            }
        }
        if !writable {
            return SF_BAD_FORMAT;
        }
    }
    0
}

unsafe fn native_exports_validate(p: &mut SfPackage) -> c_int {
    let (table, count) = match native_table(p, b"native_exports", SF_NATIVE_EXPORT_MAX as u16) {
        Err(SF_NOT_FOUND) => return 0,
        Err(r) => return r,
        Ok(v) => v,
    };
    p.export_table = table;
    p.export_count = count;
    let mut names = [[0u8; SF_NATIVE_NAME_MAX]; SF_NATIVE_EXPORT_MAX];
    for i in 0..count as usize {
        let mut c = Cbor::at(table, p.manifest.add(p.manifest_bytes as usize));
        for _ in 0..i {
            if !item(&mut c, 1) {
                return SF_BAD_FORMAT;
            }
        }
        let mut name = [0u8; SF_NATIVE_NAME_MAX];
        let mut abi = [0u8; 32];
        let mut rva = 0u64;
        if native_entry(&mut c, name.as_mut_ptr() as *mut c_char, abi.as_mut_ptr() as *mut c_char, b"rva", &mut rva) != 0 {
            return SF_BAD_FORMAT;
        }
        for j in 0..i {
            if cstr_eq(&names[j], cstr_bytes(&name)) {
                return SF_BAD_FORMAT;
            }
        }
        names[i] = name;
        let mut code = false;
        for index in 0..section_count(p) {
            let s = &p.sections[index];
            if s.type_ == 1 && rva >= s.rva && rva - s.rva < s.memory {
                code = true;
            }
        }
        if !code {
            return SF_BAD_FORMAT;
        }
    }
    0
}

unsafe fn native_subtable(c: &mut Cbor, section: &mut u64, offset: &mut u64, bytes_len: &mut u64) -> c_int {
    *section = u64::MAX;
    *offset = u64::MAX;
    *bytes_len = u64::MAX;
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(c, &mut t, &mut n) || t != 5 || n != 3 {
        return SF_BAD_FORMAT;
    }
    for _ in 0..3 {
        let mut len = 0u64;
        let mut v = 0u64;
        if !head(c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return SF_BAD_FORMAT;
        }
        let key = c.p;
        c.skip(len);
        if !head(c, &mut t, &mut v) || t != 0 {
            return SF_BAD_FORMAT;
        }
        if len == 7 && bytes(key, len) == b"section" {
            *section = v;
        } else if len == 6 && bytes(key, len) == b"offset" {
            *offset = v;
        } else if len == 5 && bytes(key, len) == b"bytes" {
            *bytes_len = v;
        } else {
            return SF_BAD_FORMAT;
        }
    }
    0
}

/// 校验相对重定位子表与导入重定位子表（含 slot/rva 与段范围一致性）。
#[no_mangle]
pub unsafe extern "C" fn sf_native_relocations_validate(p: *const SfPackage) -> c_int {
    if p.is_null() {
        return SF_BAD_FORMAT;
    }
    let p = &*p;
    if p.count > 64 || p.native_profile > SF_NATIVE_RELATIVE {
        return SF_BAD_FORMAT;
    }
    if p.native_profile == SF_NATIVE_STATIC {
        return if p.relocation_count != 0
            || p.relocation_offset != 0
            || p.import_count != 0
            || p.export_count != 0
            || p.import_relocation_count != 0
            || p.import_relocation_offset != 0
        {
            SF_BAD_FORMAT
        } else {
            0
        };
    }
    if !(p.kind == 2 || p.native_role == SF_NATIVE_ROLE_LIBRARY) {
        return SF_BAD_FORMAT;
    }
    if p.relocation_count > SF_RELOCATION_MAX
        || p.import_relocation_count > SF_NATIVE_IMPORT_MAX as u32
        || p.import_relocation_count != p.import_count as u32
    {
        return SF_BAD_FORMAT;
    }
    if !span(p.relocation_offset, p.relocation_count as u64 * 16, p.bytes)
        || !span(p.import_relocation_offset, p.import_relocation_count as u64 * 16, p.bytes)
    {
        return SF_BAD_FORMAT;
    }
    let mut previous = 0u64;
    for i in 0..p.relocation_count as u64 {
        let r = p.data.add((p.relocation_offset + i * 16) as usize);
        let target = le64(r);
        let addend = le64(r.add(8));
        let mut writable = false;
        let mut value_ok = false;
        if (target & 7) != 0 || (i != 0 && target <= previous) || addend >= SF_IMAGE_MAX {
            return SF_BAD_FORMAT;
        }
        previous = target;
        for index in 0..section_count(p) {
            let s = &p.sections[index];
            if s.type_ > 3 {
                continue;
            }
            if s.type_ == 3 && target >= s.rva && span(target - s.rva, 8, s.memory) {
                writable = true;
            }
            if addend >= s.rva && addend - s.rva < s.memory {
                value_ok = true;
            }
        }
        if !writable || !value_ok {
            return SF_BAD_FORMAT;
        }
    }
    let mut seen = 0u32;
    previous = 0;
    for i in 0..p.import_relocation_count as u64 {
        let r = p.data.add((p.import_relocation_offset + i * 16) as usize);
        let target = le64(r);
        let index = le32(r.add(8));
        if (target & 7) != 0
            || (i != 0 && target <= previous)
            || index >= p.import_count as u32
            || le32(r.add(12)) != 0
        {
            return SF_BAD_FORMAT;
        }
        previous = target;
        if seen & (1u32 << index) != 0 {
            return SF_BAD_FORMAT;
        }
        seen |= 1u32 << index;
        let mut name = [0u8; SF_NATIVE_NAME_MAX];
        let mut abi = [0u8; 32];
        let mut slot = 0u64;
        if sf_native_import(p, index, name.as_mut_ptr() as *mut c_char, abi.as_mut_ptr() as *mut c_char, &mut slot) != 0
            || slot != target
        {
            return SF_BAD_FORMAT;
        }
        let mut writable = false;
        for si in 0..section_count(p) {
            let s = &p.sections[si];
            if s.type_ == 3 && target >= s.rva && span(target - s.rva, 8, s.memory) {
                writable = true;
            }
        }
        if !writable {
            return SF_BAD_FORMAT;
        }
        for j in 0..p.relocation_count as u64 {
            if target == le64(p.data.add((p.relocation_offset + j * 16) as usize)) {
                return SF_BAD_FORMAT;
            }
        }
    }
    0
}

/// 依据清单字段判定原生装载画像（静态/相对）并填写重定位子表位置。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_native_profile(p: *mut SfPackage) -> c_int {
    if p.is_null() {
        return SF_INVALID;
    }
    let p = &mut *p;
    let mut role = [0u8; 32];
    let rr = sf_manifest_text(p, b"native_role\0".as_ptr() as *const c_char, role.as_mut_ptr() as *mut c_char, role.len());
    if rr != SF_NOT_FOUND {
        if rr != 0 || !cstr_eq(&role, b"library") {
            return SF_BAD_FORMAT;
        }
        p.native_role = SF_NATIVE_ROLE_LIBRARY;
    }
    let mut profile = [0u8; 32];
    let r = sf_manifest_text(p, b"native_profile\0".as_ptr() as *const c_char, profile.as_mut_ptr() as *mut c_char, profile.len());
    if r != SF_NOT_FOUND && (r != 0 || !cstr_eq(&profile, b"static-v1")) {
        if r != 0 || !cstr_eq(&profile, b"relative-v1") || (p.kind != 2 && p.native_role != SF_NATIVE_ROLE_LIBRARY) {
            return SF_BAD_FORMAT;
        }
        p.native_profile = SF_NATIVE_RELATIVE;
    }
    let mut c = Cbor::at(core::ptr::null(), core::ptr::null());
    let imports = manifest_value(p, b"native_imports", &mut c);
    let exports = manifest_value(p, b"native_exports", &mut c);
    let iloc = manifest_value(p, b"import_relocations", &mut c);
    let rloc = manifest_value(p, b"relative_relocations", &mut c);
    if p.native_profile == SF_NATIVE_STATIC {
        if imports != SF_NOT_FOUND || exports != SF_NOT_FOUND || iloc != SF_NOT_FOUND || rloc != SF_NOT_FOUND || p.native_role != 0 {
            return SF_BAD_FORMAT;
        }
        for index in 0..section_count(p) {
            let s = &p.sections[index];
            if s.type_ == 4 && s.bytes != 0 {
                return SF_BAD_FORMAT;
            }
        }
        return 0;
    }
    let mut rr = native_imports_validate(p);
    if rr == 0 {
        rr = native_exports_validate(p);
    }
    if rr != 0 {
        return rr;
    }
    if p.native_role == SF_NATIVE_ROLE_LIBRARY {
        if p.kind != 1 || p.export_count == 0 || p.import_count != 0 || iloc != SF_NOT_FOUND {
            return SF_BAD_FORMAT;
        }
    } else if p.import_count != 0 {
        let mut library = [0u8; 96];
        if sf_native_library(p, library.as_mut_ptr() as *mut c_char, library.len()) != 0 || library[0] == 0 {
            return SF_BAD_FORMAT;
        }
    } else if p.export_count != 0 {
        return SF_BAD_FORMAT;
    }
    if rloc == SF_NOT_FOUND {
        return SF_BAD_FORMAT;
    }
    let mut rc = Cbor::at(core::ptr::null(), core::ptr::null());
    let mut rs = 0u64;
    let mut ro = 0u64;
    let mut rb = 0u64;
    if manifest_value(p, b"relative_relocations", &mut rc) != 0 || native_subtable(&mut rc, &mut rs, &mut ro, &mut rb) != 0 {
        return SF_BAD_FORMAT;
    }
    let mut is = rs;
    let mut io = ro.wrapping_add(rb);
    let mut ib = 0u64;
    if iloc != SF_NOT_FOUND {
        if p.import_count == 0 {
            return SF_BAD_FORMAT;
        }
        let mut ic = Cbor::at(core::ptr::null(), core::ptr::null());
        if manifest_value(p, b"import_relocations", &mut ic) != 0 || native_subtable(&mut ic, &mut is, &mut io, &mut ib) != 0 {
            return SF_BAD_FORMAT;
        }
    } else if p.import_count != 0 {
        return SF_BAD_FORMAT;
    }
    if rs >= p.count as u64
        || is != rs
        || ro != 0
        || rb > SF_RELOCATION_MAX as u64 * 16
        || (rb & 15) != 0
        || ib > SF_NATIVE_IMPORT_MAX as u64 * 16
        || (ib & 15) != 0
    {
        return SF_BAD_FORMAT;
    }
    let s = &p.sections[rs as usize];
    if s.type_ != 4 || io != rb || rb.wrapping_add(ib) != s.bytes {
        return SF_BAD_FORMAT;
    }
    for index in 0..section_count(p) {
        if index as u64 != rs && p.sections[index].type_ == 4 {
            return SF_BAD_FORMAT;
        }
    }
    p.relocation_offset = s.offset.wrapping_add(ro);
    p.relocation_count = (rb / 16) as u32;
    p.import_relocation_offset = s.offset.wrapping_add(io);
    p.import_relocation_count = (ib / 16) as u32;
    sf_native_relocations_validate(p)
}

// ---------- 安装包 requires ----------

/// 与 include/pkg.h 的 SfManifestRequirement 逐字段对应。
#[repr(C)]
pub struct SfManifestRequirement {
    pub module_id: [c_char; 64],
    pub min_version: [u32; 3],
    pub max_version: [u32; 3],
    pub abi: [c_char; 32],
}

unsafe fn requires_find(manifest: *const u8, bytes_len: u64, key: &[u8], out: &mut Cbor) -> c_int {
    let mut c = Cbor::at(manifest, manifest.add(bytes_len as usize));
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(&mut c, &mut t, &mut n) || t != 5 {
        return SF_BAD_FORMAT;
    }
    let mut i = 0u64;
    while i < n {
        let mut len = 0u64;
        if !head(&mut c, &mut t, &mut len) || t != 3 || !span(0, len, c.remaining()) {
            return SF_BAD_FORMAT;
        }
        let hit = len == key.len() as u64 && bytes(c.p, len) == key;
        c.skip(len);
        if hit {
            *out = Cbor::at(c.p, c.end);
            return 0;
        }
        if !item(&mut c, 1) {
            return SF_BAD_FORMAT;
        }
        i += 1;
    }
    SF_NOT_FOUND
}

unsafe fn text_into(c: &mut Cbor, out: &mut [u8]) -> Option<usize> {
    let mut t = 0u8;
    let mut n = 0u64;
    if !head(c, &mut t, &mut n) || t != 3 || n as usize >= out.len() || !span(0, n, c.remaining()) {
        return None;
    }
    core::ptr::copy_nonoverlapping(c.p, out.as_mut_ptr(), n as usize);
    c.skip(n);
    Some(n as usize)
}

fn module_id_ok(id: &[u8]) -> bool {
    if id.is_empty() || id.len() >= 64 {
        return false;
    }
    let first = id[0];
    if !(first.is_ascii_alphanumeric()) {
        return false;
    }
    id.iter().all(|c| c.is_ascii_alphanumeric() || *c == b'.' || *c == b'_' || *c == b'-')
}

fn abi_ok(abi: &[u8]) -> bool {
    if abi.len() >= 32 {
        return false;
    }
    abi.iter().all(|c| c.is_ascii_alphanumeric() || *c == b'.' || *c == b'_' || *c == b'-')
}

fn version3(text: &[u8], out: &mut [u32; 3]) -> bool {
    let mut at = 0usize;
    for (index, slot) in out.iter_mut().enumerate() {
        let start = at;
        if start >= text.len() || !text[start].is_ascii_digit() {
            return false;
        }
        if text[start] == b'0' && start + 1 < text.len() && text[start + 1].is_ascii_digit() {
            return false;
        }
        let mut value = 0u64;
        while at < text.len() && text[at].is_ascii_digit() {
            value = value * 10 + (text[at] - b'0') as u64;
            if value > 0xffff_ffff {
                return false;
            }
            at += 1;
        }
        *slot = value as u32;
        if index < 2 {
            if at >= text.len() || text[at] != b'.' {
                return false;
            }
            at += 1;
        }
    }
    at == text.len()
}

/// 解析签名清单中的有界 `requires` 数组。缺省返回 0；结构不合法返回
/// SF_BAD_FORMAT；条目超过容量返回 SF_NO_SPACE。未给出的 max 为无上界。
#[no_mangle]
pub unsafe extern "C" fn sf_manifest_requires_raw(
    manifest: *const u8,
    bytes_len: u64,
    out: *mut SfManifestRequirement,
    capacity: c_uint,
) -> c_int {
    if manifest.is_null() || bytes_len == 0 || bytes_len > 65536 {
        return SF_BAD_FORMAT;
    }
    let mut c = Cbor::at(core::ptr::null(), core::ptr::null());
    let found = requires_find(manifest, bytes_len, b"requires", &mut c);
    if found == SF_NOT_FOUND {
        return 0;
    }
    if found != 0 {
        return found;
    }
    let mut t = 0u8;
    let mut items = 0u64;
    if !head(&mut c, &mut t, &mut items) || t != 4 {
        return SF_BAD_FORMAT;
    }
    if items > capacity as u64 || items > 16 {
        return SF_NO_SPACE;
    }
    if items == 0 {
        return 0;
    }
    if out.is_null() {
        return SF_INVALID;
    }
    let mut index = 0u64;
    while index < items {
        let mut mt = 0u8;
        let mut fields = 0u64;
        if !head(&mut c, &mut mt, &mut fields) || mt != 5 {
            return SF_BAD_FORMAT;
        }
        let mut id = [0u8; 64];
        let mut id_len = 0usize;
        let mut abi = [0u8; 32];
        let mut abi_len = 0usize;
        let mut min = [0u32; 3];
        let mut max = [0xffff_ffffu32; 3];
        let mut has_id = false;
        let mut i = 0u64;
        while i < fields {
            let mut kt = 0u8;
            let mut klen = 0u64;
            if !head(&mut c, &mut kt, &mut klen) || kt != 3 || !span(0, klen, c.remaining()) {
                return SF_BAD_FORMAT;
            }
            let key = bytes(c.p, klen);
            c.skip(klen);
            if key == b"module_id" {
                if has_id {
                    return SF_BAD_FORMAT;
                }
                let mut text = [0u8; 64];
                match text_into(&mut c, &mut text) {
                    Some(n) if module_id_ok(&text[..n]) => {
                        id[..n].copy_from_slice(&text[..n]);
                        id_len = n;
                        has_id = true;
                    }
                    _ => return SF_BAD_FORMAT,
                }
            } else if key == b"min_version" || key == b"max_version" {
                let mut text = [0u8; 32];
                let n = match text_into(&mut c, &mut text) {
                    Some(n) => n,
                    None => return SF_BAD_FORMAT,
                };
                let mut parsed = [0u32; 3];
                if !version3(&text[..n], &mut parsed) {
                    return SF_BAD_FORMAT;
                }
                if key == b"min_version" {
                    min = parsed;
                } else {
                    max = parsed;
                }
            } else if key == b"abi" {
                let mut text = [0u8; 32];
                let n = match text_into(&mut c, &mut text) {
                    Some(n) => n,
                    None => return SF_BAD_FORMAT,
                };
                if !abi_ok(&text[..n]) {
                    return SF_BAD_FORMAT;
                }
                abi[..n].copy_from_slice(&text[..n]);
                abi_len = n;
            } else {
                return SF_BAD_FORMAT;
            }
            i += 1;
        }
        if !has_id {
            return SF_BAD_FORMAT;
        }
        for j in 0..index {
            let prev = &*out.add(j as usize);
            let mut same = true;
            for k in 0..64 {
                let a = prev.module_id[k] as u8;
                let b = if k < id_len { id[k] } else { 0 };
                if a != b {
                    same = false;
                    break;
                }
            }
            if same {
                return SF_BAD_FORMAT;
            }
        }
        let slot = &mut *out.add(index as usize);
        core::ptr::write_bytes(slot as *mut SfManifestRequirement as *mut u8, 0, core::mem::size_of::<SfManifestRequirement>());
        for k in 0..id_len {
            slot.module_id[k] = id[k] as c_char;
        }
        for k in 0..abi_len {
            slot.abi[k] = abi[k] as c_char;
        }
        slot.min_version = min;
        slot.max_version = max;
        index += 1;
    }
    items as c_int
}
