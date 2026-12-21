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

const KVSPACE_XVALUE_HEAD_LEN: usize = 16;
const KVSPACE_STORAGE_NETWORK: u8 = 6;

const KVSPACE_MISSING: c_int = -2;
const KVSPACE_INVALID: c_int = -22;

#[link(name = "kvspace")]
extern "C" {
    fn kvspaceConnect(dsn: *const c_char) -> *mut c_void;
    fn kvspaceClose(h: *mut c_void);

    fn kvspaceXvalueInProcessAddress(h: *mut c_void) -> *mut u8;

    fn kvspaceResolveOffset(
        h: *mut c_void,
        key: *const c_void, length: u64, anchor: *const KvspaceAnchor, format: c_int,
        out_value_offset: *mut u64,
    ) -> c_int;
    fn kvspaceFree(h: *mut c_void, key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int) -> c_int;

    fn kvspaceCopy(
        h: *mut c_void,
        old_key: *const u8, old_length: u64, old_anchor: *const KvspaceAnchor, old_format: c_int,
        new_key: *const u8, new_length: u64, new_anchor: *const KvspaceAnchor, new_format: c_int,
    ) -> c_int;

    fn kvspaceMakeIndex(h: *mut c_void, key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int) -> c_int;
    fn kvspaceDeleteTree(h: *mut c_void, key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int) -> c_int;

    fn kvspaceCopyTree(
        h: *mut c_void,
        source_key: *const u8, source_length: u64, source_anchor: *const KvspaceAnchor, source_format: c_int,
        destination_key: *const u8, destination_length: u64, destination_anchor: *const KvspaceAnchor, destination_format: c_int,
    ) -> c_int;

    fn kvspaceListMembers(
        handle: *mut c_void, key: *const KvspaceSegment, count: u64,
        anchor: *const KvspaceAnchor, format: c_int, listing: *mut KvspaceListing,
    ) -> c_int;
    fn kvspaceAnchorOf(
        handle: *mut c_void, key: *const KvspaceSegment, count: u64,
        anchor: *const KvspaceAnchor, format: c_int, result: *mut KvspaceAnchor,
    ) -> c_int;
    fn kvspaceKeyEncode(
        key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int,
        data: *mut u8, capacity: u64, result: *mut u64,
    ) -> c_int;
    fn kvspaceKeyDecode(
        key: *const u8, length: u64, anchor: *const KvspaceAnchor, format: c_int,
        segments: *mut KvspaceSegment, capacity: u64, count: *mut u64,
    ) -> c_int;
    fn kvspaceKeyToText(
        key: *const KvspaceSegment, count: u64, anchor: *const KvspaceAnchor,
        format: c_int, output_format: c_int, text: *mut u8, capacity: u64, length: *mut u64,
    ) -> c_int;
}

fn storage_address() -> String {
    env::var("KVSPACE").ok().filter(|address| !address.is_empty())
        .unwrap_or_else(|| fatal("请先设置 KVSPACE，例如 KVSPACE=shm:///tmp/kvspace.shm kvspace list /"))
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

struct RawHead {
    offset: usize,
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

fn head(store: *mut c_void, key: *const c_void, length: u64, anchor: *const KvspaceAnchor,
        format: c_int) -> Option<RawHead> {
    let mut offset = 0;
    let status = unsafe { kvspaceResolveOffset(store, key, length, anchor, format, &mut offset) };
    if status == KVSPACE_MISSING {
        return None;
    }
    check(status, "head");
    let offset = offset as usize;
    let bytes = unsafe {
        kvspaceXvalueInProcessAddress(store).add(offset).cast::<[u8; KVSPACE_XVALUE_HEAD_LEN]>().read()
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
    Some(RawHead { offset, body_len, attrs_len, total: metadata + body_len, storage })
}

fn print_attributes(store: *mut c_void, key: &str, value: RawHead) {
    if value.attrs_len == 0 {
        println!("{key}\t(no attr records)");
        return;
    }
    let start = value.offset + KVSPACE_XVALUE_HEAD_LEN + value.body_len as usize;
    let mut bytes = unsafe {
        std::slice::from_raw_parts(kvspaceXvalueInProcessAddress(store).add(start), value.attrs_len as usize)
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

fn directory_name(path: &str) -> String {
    if !path.starts_with('/') {
        fatal("请使用以 / 开头的绝对路径");
    }
    if path.ends_with('/') { path.to_owned() } else { format!("{path}/") }
}

fn decode_prefix(prefix: &str, encoded: &mut Vec<u8>) -> Vec<KvspaceSegment> {
    let encode = |data, capacity, length: &mut u64| unsafe {
        kvspaceKeyEncode(prefix.as_ptr(), prefix.len() as u64, null(), KVSPACE_TEXT_STRICT, data, capacity, length)
    };
    let mut length = 0;
    check(encode(null_mut(), 0, &mut length), prefix);
    encoded.resize(length as usize, 0);
    check(encode(encoded.as_mut_ptr(), length, &mut length), prefix);
    let decode = |segments, capacity, count: &mut u64| unsafe {
        kvspaceKeyDecode(encoded.as_ptr(), length, null(), KVSPACE_KEY_BINARY, segments, capacity, count)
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

fn list_directory(store: *mut c_void, path: &[KvspaceSegment], mut origin: Origin) -> Directory {
    let suffix = &path[origin.depth..];
    let mut anchor = KvspaceAnchor::default();
    let status = unsafe {
        kvspaceAnchorOf(store, suffix.as_ptr(), suffix.len() as u64, origin.pointer(), KVSPACE_KEY_SEGMENTS, &mut anchor)
    };
    match status {
        0 => origin = Origin { anchor: Some(anchor), depth: path.len() },
        KVSPACE_MISSING => (),
        _ => fail_operation(status, "anchor"),
    }
    let suffix = &path[origin.depth..];
    let list = |listing: &mut KvspaceListing| unsafe {
        kvspaceListMembers(store, suffix.as_ptr(), suffix.len() as u64, origin.pointer(), KVSPACE_KEY_SEGMENTS, listing)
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

fn member_name<'a>(suffix: &[KvspaceSegment], origin: &Origin, buffer: &'a mut Vec<u8>) -> &'a str {
    let render = |data, capacity, length: &mut u64| unsafe {
        kvspaceKeyToText(suffix.as_ptr(), suffix.len() as u64, origin.pointer(), KVSPACE_KEY_SEGMENTS,
                         KVSPACE_TEXT_STRICT, data, capacity, length)
    };
    let mut length = 0;
    check(render(null_mut(), 0, &mut length), "format");
    buffer.resize(length as usize + 1, 0);
    check(render(buffer.as_mut_ptr(), length + 1, &mut length), "format");
    let text = std::str::from_utf8(&buffer[..length as usize]).unwrap();
    let start = text.trim_end_matches('/').rfind('/').map_or(0, |position| position + 1);
    &text[start..]
}

fn walk(store: *mut c_void, prefix: &str, recursive: bool) {
    let mut encoded = Vec::new();
    let mut path = decode_prefix(&directory_name(prefix), &mut encoded);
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
        let name = member_name(suffix, &directory.origin, &mut buffer);
        if recursive && member.directory != 0 {
            println!("{indent}{branch}{name}");
            let child = list_directory(store, &path, directory.origin);
            pending.push((directory, indent.len()));
            directory = child;
            indent.push_str(if last { "    " } else { "│   " });
            continue;
        }
        match head(store, suffix.as_ptr().cast(), suffix.len() as u64, directory.origin.pointer(), KVSPACE_KEY_SEGMENTS) {
            Some(value) => println!(
                "{indent}{branch}{name}\tbodylen={}\tattrslen={}\tstorage={}",
                value.body_len, value.attrs_len, value.storage
            ),
            None => println!("{indent}{branch}{name}"),
        }
        path.pop();
    }
}

fn print_help() {
    println!("用法  KVSPACE=shm:///path kvspace <命令> [路径...]");
    println!("  head <key>...      查看值头");
    println!("  attr <key>...      查看属性记录");
    println!("  mkindex <path>     创建目录");
    println!("  list|ls [path]     列出直接成员，默认从 / 开始");
    println!("  tree [path]        按目录树遍历，默认从 / 开始");
    println!("  cp <src> <dst>     复制单键");
    println!("  cpdir <src> <dst>  复制整棵子树");
    println!("  del <key>...       删除键");
    println!("  deltree <path>     删除整棵子树");
    println!("  clear              清空存储");
    println!("路径使用严格文本，末尾 / 表示目录。示例为 /vthread/@uint64:47/@uint32:3/");
    println!("3 是字符串，@uint32:3 是整数。字面名字 @uint32:3 写作 %40uint32:3，百分号写作 %25。");
}

fn main() {
    let arguments: Vec<String> = env::args().skip(1).collect();
    let Some((command, paths)) = arguments.split_first() else {
        fatal("请用 kvspace help 查看命令");
    };
    match (command.as_str(), paths.len()) {
        ("help" | "--help" | "-h", 0) => return print_help(),
        ("head" | "attr" | "del", 1..) | ("list" | "ls" | "tree", 0 | 1) |
        ("cp" | "cpdir", 2) | ("mkindex" | "deltree", 1) | ("clear", 0) => (),
        _ => fatal("命令或参数数量无效，请用 kvspace help 查看用法"),
    }
    let address = std::ffi::CString::new(storage_address()).unwrap();
    let store = unsafe { kvspaceConnect(address.as_ptr()) };
    if store.is_null() {
        fatal(&format!("无法打开 {}", address.to_string_lossy()));
    }
    match command.as_str() {
        "head" | "attr" => {
            for key in paths {
                match head(store, key.as_ptr().cast(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) {
                    None => println!("{key}\t(nil)"),
                    Some(value) if command == "attr" => print_attributes(store, key, value),
                    Some(value) => println!(
                        "{key}\tbodylen={}\tattrslen={}\ttotal={}\tstorage={}",
                        value.body_len, value.attrs_len, value.total, value.storage
                    ),
                }
            }
        }
        "del" => {
            if paths.len() > 1 {
                for key in paths {
                    let mut length = 0;
                    check(unsafe {
                        kvspaceKeyEncode(key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT, null_mut(), 0, &mut length)
                    }, key);
                }
            }
            for key in paths {
                let status = unsafe { kvspaceFree(store, key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) };
                if status != KVSPACE_MISSING {
                    check(status, key);
                }
            }
        }
        "deltree" | "clear" => {
            let key = paths.first().map_or("/", String::as_str);
            if command == "clear" {
                eprintln!("清空整个 KVSpace，无法恢复");
            }
            check(unsafe { kvspaceDeleteTree(store, key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) }, command);
        }
        "cp" | "cpdir" => {
            let copy = if command == "cp" { kvspaceCopy } else { kvspaceCopyTree };
            check(unsafe {
                copy(store, paths[0].as_ptr(), paths[0].len() as u64, null(), KVSPACE_TEXT_STRICT,
                            paths[1].as_ptr(), paths[1].len() as u64, null(), KVSPACE_TEXT_STRICT)
            }, command);
        }
        "mkindex" => {
            let key = directory_name(&paths[0]);
            check(unsafe { kvspaceMakeIndex(store, key.as_ptr(), key.len() as u64, null(), KVSPACE_TEXT_STRICT) }, command);
        }
        "list" | "ls" | "tree" => walk(store, paths.first().map_or("/", String::as_str), command == "tree"),
        _ => unreachable!(),
    }
    unsafe { kvspaceClose(store) };
}
