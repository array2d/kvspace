use std::env;
use std::fmt::Write;
use std::os::raw::{c_char, c_int, c_void};
use std::process::exit;
use std::ptr::{null, null_mut};

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct KvspaceAnchor {
    node_offset: u64,
    epoch: u64,
    depth: u64,
    flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct KvspaceSegment {
    data: *const u8,
    length: u64,
    kind: c_int,
    directory: u32,
}

const EMPTY_SEGMENT: KvspaceSegment = KvspaceSegment { data: null(), length: 0, kind: 0, directory: 0 };

#[repr(C)]
struct KvspaceListing {
    members: *mut KvspaceSegment,
    member_capacity: u64,
    data: *mut u8,
    data_capacity: u64,
    count: u64,
    bytes: u64,
    maximum: u64,
    generation: u64,
}

const KVSPACE_KEY_BINARY: c_int = 1;
const KVSPACE_KEY_SEGMENTS: c_int = 2;
const KVSPACE_TEXT_STRICT: c_int = 4;
const KVSPACE_TEXT_PRINT: c_int = 5;
const KVSPACE_INT8: c_int = 2;
const KVSPACE_UINT64: c_int = 9;
const KVSPACE_FLOAT128_E15M112: c_int = 16;

const KVSPACE_XVALUE_HEAD_LEN: usize = 16;
const KVSPACE_STORAGE_NETWORK: u8 = 6;

const KVSPACE_MANAGED: c_int = -1;
const KVSPACE_MISSING: c_int = -2;
const KVSPACE_INVALID: c_int = -22;

struct Address {
    location: String,
    credentials: Option<(String, String)>,
    durable: bool,
}

fn decode_credential(text: &str) -> Result<String, &'static str> {
    let value = percent_encoding::percent_decode_str(text).decode_utf8()
        .map_err(|_| "S3 凭据编码无效")?;
    if value.is_empty() || value.contains(['\0', '\r', '\n']) {
        return Err("S3 凭据无效");
    }
    Ok(value.into_owned())
}

fn storage_address(address: &str, require_durable: bool) -> Result<Address, &'static str> {
    if let Some(remote) = address.strip_prefix("s3://") {
        let (authority, prefix) = remote.split_once('/').ok_or("S3 地址需要桶名和前缀")?;
        let (bucket, credentials) = match authority.rsplit_once('@') {
            Some((userinfo, bucket)) => {
                let (access, secret) = userinfo.split_once(':').ok_or("S3 凭据需要访问密钥和秘密密钥")?;
                (bucket, Some((decode_credential(access)?, decode_credential(secret)?)))
            }
            None => (authority, None),
        };
        if bucket.is_empty() || prefix.is_empty() || prefix.starts_with('/') || prefix.ends_with('/')
            || remote.contains(['?', '#']) {
            return Err("请使用 s3://bucket/prefix，凭据中的特殊字符需要百分号编码");
        }
        return Ok(Address { location: format!("s3://{bucket}/{prefix}"), credentials, durable: true });
    }
    if require_durable {
        return Err("-d 需要 KVSPACE=s3://bucket/prefix");
    }
    let location = if address.starts_with('/') {
        format!("shm://{address}")
    } else if address.starts_with("shm://") && address.len() > 6 {
        address.to_owned()
    } else {
        return Err("KVSPACE 需要共享内存路径或 s3://bucket/prefix");
    };
    Ok(Address { location, credentials: None, durable: false })
}

macro_rules! storage_library {
    ($($field:ident: $symbol:ident($($argument:ident: $kind:ty),* $(,)?) $(-> $result:ty)?;)+) => {
        struct Storage {
            library: libloading::Library,
            handle: *mut c_void,
            durable: bool,
            $($field: unsafe extern "C" fn($($kind),*) $(-> $result)?,)+
        }

        impl Storage {
            fn open(address: Address) -> Self {
                let durable = address.durable;
                if let Some((access, secret)) = address.credentials {
                    env::set_var("AWS_ACCESS_KEY_ID", access);
                    env::set_var("AWS_SECRET_ACCESS_KEY", secret);
                    env::remove_var("AWS_SESSION_TOKEN");
                }
                #[cfg(target_os = "macos")]
                let name = if durable { "@rpath/libkvspace_durable.dylib" } else { "@rpath/libkvspace.4.dylib" };
                #[cfg(not(target_os = "macos"))]
                let name = if durable { "libkvspace_durable.so" } else { "libkvspace.so.4" };
                let location = std::ffi::CString::new(address.location).unwrap();
                unsafe {
                    let library = libloading::Library::new(name)
                        .unwrap_or_else(|error| fatal(&format!("无法加载 {name}，{error}")));
                    let connect: unsafe extern "C" fn(*const c_char) -> *mut c_void =
                        *library.get(b"kvspaceConnect").unwrap_or_else(|_| fatal("缺少 kvspaceConnect"));
                    $(let $field = *library.get::<unsafe extern "C" fn($($kind),*) $(-> $result)?>(stringify!($symbol).as_bytes())
                        .unwrap_or_else(|_| fatal(concat!("缺少 ", stringify!($symbol))));)+
                    let handle = connect(location.as_ptr());
                    if handle.is_null() {
                        fatal(&format!("无法打开 KVSpace，{}", std::io::Error::last_os_error()));
                    }
                    Self { library, handle, durable, $($field,)+ }
                }
            }

            fn finish(self) {
                unsafe { (self.close)(self.handle) };
                if self.durable {
                    let error = std::io::Error::last_os_error();
                    if error.raw_os_error() != Some(0) {
                        fatal(&format!("S3 提交失败，{error}"));
                    }
                }
            }
        }
    };
}

storage_library! {
    close: kvspaceClose(h: *mut c_void);

    xvalue_in_process_address: kvspaceXvalueInProcessAddress(h: *mut c_void) -> *mut u8;

    resolve_offset: kvspaceResolveOffset(
        h: *mut c_void,
        key: *const c_void, length: u64, anchor: *const KvspaceAnchor, format: c_int,
        out_value_offset: *mut u64,
    ) -> c_int;
    free: kvspaceFree(h: *mut c_void, key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int) -> c_int;

    copy: kvspaceCopy(
        h: *mut c_void,
        old_key: *const u8, old_length: u64, old_anchor: *const KvspaceAnchor, old_format: c_int,
        new_key: *const u8, new_length: u64, new_anchor: *const KvspaceAnchor, new_format: c_int,
    ) -> c_int;

    make_index: kvspaceMakeIndex(h: *mut c_void, key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int) -> c_int;
    delete_tree: kvspaceDeleteTree(h: *mut c_void, key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int) -> c_int;

    copy_tree: kvspaceCopyTree(
        h: *mut c_void,
        source_key: *const u8, source_length: u64, source_anchor: *const KvspaceAnchor, source_format: c_int,
        destination_key: *const u8, destination_length: u64, destination_anchor: *const KvspaceAnchor, destination_format: c_int,
    ) -> c_int;

    list_members: kvspaceListMembers(
        handle: *mut c_void, key: *const KvspaceSegment, count: u64,
        anchor: *const KvspaceAnchor, format: c_int, listing: *mut KvspaceListing,
    ) -> c_int;
    anchor_of: kvspaceAnchorOf(
        handle: *mut c_void, key: *const KvspaceSegment, count: u64,
        anchor: *const KvspaceAnchor, format: c_int, result: *mut KvspaceAnchor,
    ) -> c_int;
    key_encode: kvspaceKeyEncode(
        key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int,
        data: *mut u8, capacity: u64, result: *mut u64,
    ) -> c_int;
    key_decode: kvspaceKeyDecode(
        key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int,
        segments: *mut KvspaceSegment, capacity: u64, count: *mut u64,
    ) -> c_int;
    key_to_text: kvspaceKeyToText(
        key: *const KvspaceSegment, count: u64, anchor: *const KvspaceAnchor,
        format: c_int, output_format: c_int, text: *mut u8, capacity: u64, length: *mut u64,
    ) -> c_int;
}

fn fatal(message: &str) -> ! {
    eprintln!("{message}");
    exit(1)
}

fn fail_operation(status: c_int, operation: &str) -> ! {
    if status == KVSPACE_INVALID {
        fatal(&format!("{operation} 的路径或参数无效。字符串段首的 @ 写作 %40，百分号写作 %25"));
    }
    fatal(&format!("{operation} 失败，错误码 {status}"));
}

#[repr(C)]
#[derive(Default)]
struct ResourceBytes {
    data: *const u8,
    length: u64,
}

#[repr(C)]
#[derive(Default)]
struct ResourceSnapshot {
    reclaimer: ResourceBytes,
    allocation: ResourceBytes,
    descriptor: ResourceBytes,
    attributes: ResourceBytes,
    storage: u8,
}

enum AttributeSource {
    Shared(usize),
    Snapshot(Vec<u8>),
}

struct RawHead {
    attributes: AttributeSource,
    body_len: u64,
    attrs_len: u16,
    total: u64,
    storage: u8,
}

fn hex(data: &[u8]) -> String {
    let mut output = String::with_capacity(data.len() * 2);
    for byte in data {
        write!(output, "{byte:02x}").unwrap();
    }
    output
}

fn check(status: c_int, operation: &str) {
    if status != 0 {
        fail_operation(status, operation);
    }
}

fn resource_head(store: &Storage, key: *const c_void, length: u64, anchor: *const KvspaceAnchor,
                 format: c_int, with_attributes: bool) -> Option<RawHead> {
    type ReadResource = unsafe extern "C" fn(*mut c_void, *const c_void, u64, *const KvspaceAnchor,
        c_int, *mut ResourceSnapshot, *mut u8, u64, *mut u64) -> c_int;
    let read = unsafe { store.library.get::<ReadResource>(b"kvspaceReadResource") }
        .unwrap_or_else(|_| fatal("缺少 kvspaceReadResource"));
    let mut resource = ResourceSnapshot::default();
    let mut buffer = Vec::new();
    loop {
        let mut required = 0;
        let data = if buffer.is_empty() { null_mut() } else { buffer.as_mut_ptr() };
        let status = unsafe { read(store.handle, key, length, anchor, format, &mut resource,
                                   data, buffer.len() as u64, &mut required) };
        if status == KVSPACE_MISSING {
            return None;
        }
        if with_attributes && required > buffer.len() as u64 {
            buffer.resize(required as usize, 0);
            continue;
        }
        check(status, "kvspaceReadResource");
        let attributes = if with_attributes && resource.attributes.length > 0 {
            unsafe { std::slice::from_raw_parts(resource.attributes.data, resource.attributes.length as usize) }.to_vec()
        } else {
            Vec::new()
        };
        return Some(RawHead {
            attributes: AttributeSource::Snapshot(attributes),
            body_len: resource.descriptor.length, attrs_len: resource.attributes.length as u16,
            total: KVSPACE_XVALUE_HEAD_LEN as u64 + resource.descriptor.length + resource.attributes.length,
            storage: resource.storage,
        });
    }
}

fn head(store: &Storage, key: *const c_void, length: u64, anchor: *const KvspaceAnchor,
        format: c_int, with_attributes: bool) -> Option<RawHead> {
    let mut offset = 0;
    let status = unsafe { (store.resolve_offset)(store.handle, key, length, anchor, format, &mut offset) };
    if status == KVSPACE_MISSING {
        return None;
    }
    if !store.durable && status == KVSPACE_MANAGED {
        return resource_head(store, key, length, anchor, format, with_attributes);
    }
    check(status, "head");
    let offset = offset as usize;
    let bytes = unsafe {
        (store.xvalue_in_process_address)(store.handle).add(offset).cast::<[u8; KVSPACE_XVALUE_HEAD_LEN]>().read()
    };
    let body_len = u64::from_le_bytes(bytes[..8].try_into().unwrap());
    let attrs_len = u16::from_le_bytes(bytes[8..10].try_into().unwrap());
    let storage = bytes[10];
    if storage > KVSPACE_STORAGE_NETWORK || bytes[11..] != [0; 5] {
        fatal(&format!("值头的存储介质或保留字节无效，offset={offset} storage={storage}"));
    }
    let metadata = KVSPACE_XVALUE_HEAD_LEN as u64 + attrs_len as u64;
    if body_len > i32::MAX as u64 - metadata {
        fatal(&format!("值头的记录长度无效，offset={offset}"));
    }
    let attributes = AttributeSource::Shared(offset + KVSPACE_XVALUE_HEAD_LEN + body_len as usize);
    Some(RawHead { attributes, body_len, attrs_len, total: metadata + body_len, storage })
}

fn print_attributes(store: &Storage, key: &str, value: RawHead) {
    if value.attrs_len == 0 {
        println!("{key}\t(no attr records)");
        return;
    }
    let mut bytes = match &value.attributes {
        AttributeSource::Shared(start) => unsafe {
            std::slice::from_raw_parts((store.xvalue_in_process_address)(store.handle).add(*start), value.attrs_len as usize)
        },
        AttributeSource::Snapshot(attributes) => attributes.as_slice(),
    };
    while let [tag, low, high, rest @ ..] = bytes {
        let length = u16::from_le_bytes([*low, *high]) as usize;
        let Some(data) = rest.get(..length) else { break };
        println!("{key}\ttag={tag}\tlen={length}\tdata={}", hex(data));
        bytes = &rest[length..];
    }
    if !bytes.is_empty() {
        fatal(&format!("{key} 的属性长度无效"));
    }
}

fn decode_prefix(store: &Storage, prefix: &str, encoded: &mut Vec<u8>) -> Vec<KvspaceSegment> {
    let encode = |data, capacity, length: &mut u64| unsafe {
        (store.key_encode)(prefix.as_ptr(), prefix.len() as u64, null(), KVSPACE_TEXT_STRICT, data, capacity, length)
    };
    let mut length = 0;
    check(encode(null_mut(), 0, &mut length), prefix);
    encoded.resize(length as usize, 0);
    check(encode(encoded.as_mut_ptr(), length, &mut length), prefix);
    let decode = |segments, capacity, count: &mut u64| unsafe {
        (store.key_decode)(encoded.as_ptr(), length, null(), KVSPACE_KEY_BINARY, segments, capacity, count)
    };
    let mut count = 0;
    check(decode(null_mut(), 0, &mut count), prefix);
    let mut path = vec![EMPTY_SEGMENT; count as usize];
    check(decode(path.as_mut_ptr(), count, &mut count), prefix);
    path
}

#[derive(Clone, Copy, Default)]
struct Origin {
    anchor: Option<KvspaceAnchor>,
    depth: usize,
}

impl Origin {
    fn pointer(&self) -> *const KvspaceAnchor {
        self.anchor.as_ref().map_or(null(), |anchor| anchor)
    }
}

struct Directory {
    origin: Origin,
    members: std::vec::IntoIter<KvspaceSegment>,
    _data: Vec<u8>,
}

fn list_directory(store: &Storage, path: &[KvspaceSegment], mut origin: Origin) -> Directory {
    let suffix = &path[origin.depth..];
    let mut anchor = KvspaceAnchor::default();
    let status = unsafe {
        (store.anchor_of)(store.handle, suffix.as_ptr(), suffix.len() as u64, origin.pointer(), KVSPACE_KEY_SEGMENTS, &mut anchor)
    };
    match status {
        0 => origin = Origin { anchor: Some(anchor), depth: path.len() },
        KVSPACE_MISSING => (),
        _ => fail_operation(status, "anchor"),
    }
    let suffix = &path[origin.depth..];
    let list = |listing: &mut KvspaceListing| unsafe {
        (store.list_members)(store.handle, suffix.as_ptr(), suffix.len() as u64, origin.pointer(), KVSPACE_KEY_SEGMENTS, listing)
    };
    let mut listing = KvspaceListing {
        members: null_mut(), member_capacity: 0, data: null_mut(), data_capacity: 0,
        count: 0, bytes: 0, maximum: 0, generation: 0,
    };
    let status = list(&mut listing);
    if status != KVSPACE_MISSING {
        check(status, "list");
    }
    let mut members = vec![EMPTY_SEGMENT; listing.count as usize];
    let mut data = vec![0u8; listing.bytes as usize];
    if listing.count > 0 {
        listing.members = members.as_mut_ptr();
        listing.member_capacity = listing.count;
        listing.data = data.as_mut_ptr();
        listing.data_capacity = listing.bytes;
        check(list(&mut listing), "list");
        members.truncate(listing.count as usize);
    }
    Directory { origin, members: members.into_iter(), _data: data }
}

fn member_name<'a>(store: &Storage, suffix: &[KvspaceSegment], origin: &Origin, output: c_int, buffer: &'a mut Vec<u8>) -> &'a str {
    let render = |data, capacity, length: &mut u64| unsafe {
        (store.key_to_text)(suffix.as_ptr(), suffix.len() as u64, origin.pointer(), KVSPACE_KEY_SEGMENTS,
                         output, data, capacity, length)
    };
    let mut length = 0;
    check(render(null_mut(), 0, &mut length), "format");
    buffer.resize(length as usize + 1, 0);
    check(render(buffer.as_mut_ptr(), length + 1, &mut length), "format");
    let text = std::str::from_utf8(&buffer[..length as usize]).unwrap();
    let start = text.trim_end_matches('/').rfind('/').map_or(0, |position| position + 1);
    &text[start..]
}

fn walk(store: &Storage, prefix: &str, recursive: bool, strict: bool) {
    let mut encoded = Vec::new();
    let mut path = decode_prefix(store, prefix, &mut encoded);
    let mut directory = list_directory(store, &path, Origin::default());
    let mut pending = Vec::new();
    let mut indent = String::new();
    let mut buffer = Vec::new();
    if recursive {
        println!("{prefix}");
    }
    loop {
        let Some(member) = directory.members.next() else {
            let Some((parent, previous_indent)) = pending.pop() else { break };
            directory = parent;
            indent.truncate(previous_indent);
            path.pop();
            continue;
        };
        let last = directory.members.len() == 0;
        let branch = if !recursive { "" } else if last { "└── " } else { "├── " };
        path.push(member);
        let suffix = &path[directory.origin.depth..];
        let output = if !strict && member.kind > KVSPACE_FLOAT128_E15M112 { KVSPACE_TEXT_PRINT } else { KVSPACE_TEXT_STRICT };
        let name = member_name(store, suffix, &directory.origin, output, &mut buffer);
        if recursive && member.directory != 0 {
            println!("{indent}{branch}{name}");
            let child = list_directory(store, &path, directory.origin);
            pending.push((directory, indent.len()));
            directory = child;
            indent.push_str(if last { "    " } else { "│   " });
            continue;
        }
        if store.durable {
            println!("{indent}{branch}{name}");
            path.pop();
            continue;
        }
        match head(store, suffix.as_ptr().cast(), suffix.len() as u64, directory.origin.pointer(), KVSPACE_KEY_SEGMENTS, false) {
            Some(value) => println!(
                "{indent}{branch}{name}\tbodylen={}\tattrslen={}\tstorage={}",
                value.body_len, value.attrs_len, value.storage
            ),
            None => println!("{indent}{branch}{name}"),
        }
        path.pop();
    }
}

const AMBIGUOUS_PATH: i32 = 2;

fn decimal_segment(name: &str) -> Option<i128> {
    let value = name.parse::<i128>().ok()?;
    ((i64::MIN as i128..=u64::MAX as i128).contains(&value) && value.to_string() == name).then_some(value)
}

fn resolve_path(store: &Storage, path: &str) -> Result<String, String> {
    let Some(relative) = path.strip_prefix('/') else {
        fatal("请使用以 / 开头的绝对路径");
    };
    let mut resolved = String::from("/");
    let mut buffer = Vec::new();
    let mut encoded = Vec::new();
    let mut consumed = 1;
    for segment in relative.split_inclusive('/') {
        consumed += segment.len();
        let name = segment.trim_end_matches('/');
        let Some(number) = decimal_segment(name) else {
            resolved.push_str(segment);
            continue;
        };
        let binary = number.to_le_bytes();
        let directory = segment.ends_with('/');
        let parent = decode_prefix(store, &resolved, &mut encoded);
        let listing = list_directory(store, &parent, Origin::default());
        let mut candidates = Vec::new();
        for member in listing.members {
            if (member.directory != 0) != directory {
                continue;
            }
            let bytes = unsafe { std::slice::from_raw_parts(member.data, member.length as usize) };
            if member.kind == 0 {
                if bytes == name.as_bytes() {
                    candidates.push(name.to_owned());
                }
                continue;
            }
            if !(KVSPACE_INT8..=KVSPACE_UINT64).contains(&member.kind) || !binary.starts_with(bytes) {
                continue;
            }
            let typed = member_name(store, &[member], &listing.origin, KVSPACE_TEXT_STRICT, &mut buffer).trim_end_matches('/');
            if typed.split_once(':').is_some_and(|(_, value)| value == name) {
                candidates.push(typed.to_owned());
            }
        }
        candidates.sort_unstable();
        candidates.dedup();
        if candidates.len() > 1 {
            let suffix = &path[consumed..];
            let slash = if segment.ends_with('/') { "/" } else { "" };
            let choices = candidates.iter().map(|candidate| format!("  {resolved}{candidate}{slash}{suffix}"))
                .collect::<Vec<_>>().join("\n");
            return Err(format!("路径 {path} 的数字段 {name} 匹配多个类型，请选择明确路径\n{choices}\n使用 --strict 按严格文本访问，裸数字表示字符串。"));
        }
        resolved.push_str(candidates.first().map_or(name, String::as_str));
        if segment.ends_with('/') {
            resolved.push('/');
        }
    }
    Ok(resolved)
}

fn print_help() {
    println!("用法  KVSPACE=shm:///path kvspace <命令> [路径...]");
    println!("      KVSPACE=s3://bucket/prefix kvspace -d <命令> [路径...]");
    println!("  -d                 仅允许 S3，省略时由 KVSPACE 自动选择");
    println!("  --strict           数字段只匹配字符串，显式类型保持原义");
    println!("  凭据使用 AWS_ACCESS_KEY_ID 与 AWS_SECRET_ACCESS_KEY，或 s3://访问密钥:秘密密钥@bucket/prefix");
    println!("  S3 列举只显示名字，查看单个值头请用 head");
    println!("  head <key>...      查看值头");
    println!("  attr <key>...      查看属性记录");
    println!("  mkindex <path/>    创建目录");
    println!("  list|ls [path/]    列出直接成员，默认从 / 开始");
    println!("  tree [path/]       按目录树遍历，默认从 / 开始");
    println!("  cp <src> <dst>     复制单键");
    println!("  cpdir <src/> <dst/>  复制整棵子树");
    println!("  del <key>...       精确删除单键");
    println!("  rmdir <path/>      删除空目录");
    println!("  rmtree <path/>     删除目录及其全部后代，也可用 deltree");
    println!("  clear              清空存储");
    println!("目录路径必须以 / 结尾。/data 与 /data/ 是两个键，删除目录保留同名普通键。");
    println!("del /、rmtree / 和 clear 清空所有后代，保留根目录。rmdir 不能删除根目录。");
    println!("普通数字段按父目录中的实际类型解析。例如 /vthread/3 可匹配 /vthread/@uint32:3。");
    println!("多个类型匹配时退出码为 2，不执行命令。末尾 / 表示目录。");
    println!("严格文本中 3 是字符串，@uint32:3 是整数。字面名字 @uint32:3 写作 %40uint32:3，百分号写作 %25。");
    println!("数组键写作 @[2]int32:0,-1。list 和 tree 显示 [0,-1]，加 --strict 显示可回查的类型和长度。裸 [0,-1] 是字符串。");
}

fn main() {
    let arguments: Vec<String> = env::args().skip(1).collect();
    let mut require_durable = false;
    let mut strict = false;
    let mut remaining = arguments.as_slice();
    while let Some((option, rest)) = remaining.split_first() {
        match option.as_str() {
            "-d" => require_durable = true,
            "--strict" => strict = true,
            _ => break,
        }
        remaining = rest;
    }
    let Some((command, paths)) = remaining.split_first() else {
        fatal("请用 kvspace help 查看命令");
    };
    match (command.as_str(), paths.len()) {
        ("help" | "--help" | "-h", 0) => return print_help(),
        ("rmdir", 1) if paths[0] == "/" => fatal("不能删除根目录，清空后代请用 rmtree /"),
        ("head" | "attr" | "del", 1..) | ("cp", 2) | ("clear", 0) => (),
        ("list" | "ls" | "tree", 0 | 1) | ("cpdir", 2) |
        ("mkindex" | "rmdir" | "rmtree" | "deltree", 1) => {
            for path in paths {
                if !path.ends_with('/') {
                    fatal(&format!("{command} 的目录路径必须以 / 结尾，收到 {path}"));
                }
            }
        }
        _ => fatal("命令或参数数量无效，请用 kvspace help 查看用法"),
    }
    let address = env::var("KVSPACE").unwrap_or_else(|_| fatal("请先设置 KVSPACE"));
    let connection = Storage::open(storage_address(&address, require_durable).unwrap_or_else(|message| fatal(message)));
    let store = &connection;
    let resolved;
    let paths = if strict {
        paths
    } else {
        resolved = match paths.iter().map(|path| resolve_path(store, path)).collect::<Result<Vec<_>, _>>() {
            Ok(paths) => paths,
            Err(message) => {
                eprintln!("{message}");
                connection.finish();
                exit(AMBIGUOUS_PATH);
            }
        };
        &resolved
    };
    match command.as_str() {
        "head" | "attr" => {
            for key in paths {
                match head(store, key.as_ptr().cast(), key.len() as u64, null(), KVSPACE_TEXT_STRICT, command == "attr") {
                    None => println!("{key}\t(nil)"),
                    Some(value) if command == "attr" => print_attributes(store, key, value),
                    Some(value) => println!(
                        "{key}\tbodylen={}\tattrslen={}\ttotal={}\tstorage={}",
                        value.body_len, value.attrs_len, value.total, value.storage
                    ),
                }
            }
        }
        "del" | "rmdir" => {
            if paths.len() > 1 {
                for key in paths {
                    let mut length = 0;
                    check(unsafe {
                        (store.key_encode)(key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT, null_mut(), 0, &mut length)
                    }, key);
                }
            }
            for key in paths {
                let status = unsafe { (store.free)(store.handle, key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) };
                if command == "rmdir" || status != KVSPACE_MISSING {
                    check(status, key);
                }
            }
        }
        "rmtree" | "deltree" | "clear" => {
            let key = paths.first().map_or("/", String::as_str);
            if command == "clear" {
                eprintln!("清空根目录，已删除的内容无法恢复");
            }
            check(unsafe { (store.delete_tree)(store.handle, key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) }, command);
        }
        "cp" | "cpdir" => {
            let copy = if command == "cp" { store.copy } else { store.copy_tree };
            check(unsafe {
                copy(store.handle, paths[0].as_ptr(), paths[0].len() as u64, null(), KVSPACE_TEXT_STRICT,
                            paths[1].as_ptr(), paths[1].len() as u64, null(), KVSPACE_TEXT_STRICT)
            }, command);
        }
        "mkindex" => {
            let key = &paths[0];
            check(unsafe { (store.make_index)(store.handle, key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) }, command);
        }
        "list" | "ls" | "tree" => walk(store, paths.first().map_or("/", String::as_str), command == "tree", strict),
        _ => unreachable!(),
    }
    connection.finish();
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_canonical_decimal_segments_are_inferred() {
        for name in ["0", "-1", "3", "-9223372036854775808", "18446744073709551615"] {
            assert_eq!(decimal_segment(name).unwrap().to_string(), name);
        }
        for name in ["03", "+3", "-0", "3.0", "@uint32:3", "18446744073709551616", "-9223372036854775809"] {
            assert_eq!(decimal_segment(name), None);
        }
    }

    #[test]
    fn shared_memory_accepts_absolute_paths_and_rejects_durable_mode() {
        for address in ["/tmp/example", "shm:///tmp/example"] {
            let parsed = storage_address(address, false).unwrap();
            assert_eq!(parsed.location, "shm:///tmp/example");
            assert!(!parsed.durable);
            assert!(storage_address(address, true).is_err());
        }
    }

    #[test]
    fn credentials_are_separate_from_the_strict_s3_path() {
        for required in [false, true] {
            let plain = storage_address("s3://bucket/tree/@uint32:3", required).unwrap();
            assert!(plain.durable && plain.credentials.is_none());
            let inline = storage_address("s3://id:a%2Fb%40c%3Ad%25+@bucket/tree/@uint32:3", required).unwrap();
            assert_eq!(plain.location, inline.location);
            assert_eq!(inline.credentials, Some(("id".into(), "a/b@c:d%+".into())));
        }
    }

    #[test]
    fn malformed_addresses_never_echo_credentials() {
        for address in [
            "s3://id:secret@bucket", "s3://id:secret@bucket/", "s3://:secret@bucket/path",
            "s3://id:secret%00@bucket/path", "s3://bucket/path?token=secret",
        ] {
            let error = storage_address(address, true).err().unwrap();
            assert!(!error.contains("secret"));
        }
    }
}
