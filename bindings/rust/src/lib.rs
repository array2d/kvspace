use std::ffi::CString;
use std::os::raw::{c_char, c_int, c_void};
use std::ptr;

const KVSPACE_TEXT_STRICT: i32 = 4;
const KVSPACE_KEY_BINARY: i32 = 1;
const KVSPACE_KEY_SEGMENTS: i32 = 2;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Anchor {
    node_offset: u64,
    epoch: u64,
    depth: u64,
    flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Segment {
    data: *const u8,
    length: u64,
    kind: i32,
    directory: u32,
}

macro_rules! array_elements {
    ($($variant:ident($element:ty) = $code:literal),+ $(,)?) => {
        #[derive(Clone, Copy)]
        pub enum Array<'a> {
            $($variant(&'a [$element]),)+
        }

        impl Array<'_> {
            fn segment(self) -> Result<Segment, i32> {
                let (data, length, count, element) = match self {
                    $(Self::$variant(values) => (
                        values.as_ptr().cast(), std::mem::size_of_val(values), values.len(), $code
                    ),)+
                };
                if !(1..=12).contains(&count) {
                    return Err(-22);
                }
                Ok(Segment { data, length: length as u64, kind: (count as i32) << 4 | element, directory: 0 })
            }
        }
    };
}

array_elements! {
    Bool(bool) = 1, Int8(i8) = 2, Int16(i16) = 3, Int32(i32) = 4, Int64(i64) = 5,
    Uint8(u8) = 6, Uint16(u16) = 7, Uint32(u32) = 8, Uint64(u64) = 9,
    Float8E4M3(u8) = 10, Float8E5M2(u8) = 11, Float16E5M10(u16) = 12,
    Float16E8M7(u16) = 13, Float32E8M23(f32) = 14, Float64E11M52(f64) = 15,
}

enum Key<'a> {
    Text(&'a str),
    Member(&'a Anchor, &'a Segment),
}

impl Key<'_> {
    fn arguments(self) -> (*const c_char, u64, *const c_void, i32) {
        match self {
            Self::Text(text) => (
                text.as_ptr().cast(),
                text.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
            ),
            Self::Member(anchor, part) => (
                ptr::from_ref(part).cast(),
                1,
                ptr::from_ref(anchor).cast(),
                KVSPACE_KEY_SEGMENTS,
            ),
        }
    }
}

#[repr(C)]
#[derive(Default)]
struct Listing {
    members: *mut Segment,
    member_capacity: u64,
    data: *mut u8,
    data_capacity: u64,
    count: u64,
    bytes: u64,
    maximum: u64,
    generation: u64,
}

mod ffi {
    use super::*;
    extern "C" {
        pub fn kvspaceListMembers(
            handle: *mut c_void,
            key: *const u8,
            length: u64,
            anchor: *const c_void,
            format: i32,
            listing: *mut Listing,
        ) -> c_int;
        pub fn kvspaceKeyToText(
            key: *const u8,
            length: u64,
            anchor: *const c_void,
            format: i32,
            output_format: i32,
            text: *mut u8,
            capacity: u64,
            used: *mut u64,
        ) -> c_int;
        pub fn kvspaceKeyEncode(
            key: *const u8,
            length: u64,
            anchor: *const c_void,
            format: i32,
            data: *mut u8,
            capacity: u64,
            used: *mut u64,
        ) -> c_int;
        pub fn kvspaceXvalueGetAttr(
            wire: *const u8,
            length: u64,
            tag: u8,
            data: *mut *const u8,
            size: *mut u16,
        ) -> c_int;
        pub fn kvspaceConnect(dsn: *const c_char) -> *mut c_void;
        pub fn kvspaceClose(h: *mut c_void);
        pub fn kvspaceXvalueInProcessAddress(h: *mut c_void) -> *mut u8;
        pub fn kvspaceAnchorOf(
            handle: *mut c_void,
            key: *const u8,
            length: u64,
            anchor: *const Anchor,
            format: i32,
            output: *mut Anchor,
        ) -> i32;
        pub fn kvspaceResolveOffset(
            h: *mut c_void,
            key: *const c_char,
            key_length: u64,
            key_anchor: *const c_void,
            key_format: i32,
            out_value_offset: *mut u64,
        ) -> i32;
        pub fn kvspaceRealloc(
            h: *mut c_void,
            key: *const c_char,
            key_length: u64,
            key_anchor: *const c_void,
            key_format: i32,
            body_length: u64,
            attr_length: u64,
            out_value_offset: *mut u64,
        ) -> i32;
        pub fn kvspaceFree(
            h: *mut c_void,
            key: *const c_char,
            key_length: u64,
            key_anchor: *const c_void,
            key_format: i32,
        ) -> i32;
        pub fn kvspaceCopy(
            h: *mut c_void,
            old_key: *const c_char,
            old_key_length: u64,
            old_key_anchor: *const c_void,
            old_key_format: i32,
            new_key: *const c_char,
            new_key_length: u64,
            new_key_anchor: *const c_void,
            new_key_format: i32,
        ) -> i32;
        pub fn kvspaceMakeIndex(
            h: *mut c_void,
            key: *const c_char,
            key_length: u64,
            key_anchor: *const c_void,
            key_format: i32,
        ) -> i32;
        pub fn kvspaceDeleteTree(
            h: *mut c_void,
            key: *const c_char,
            key_length: u64,
            key_anchor: *const c_void,
            key_format: i32,
        ) -> i32;
        pub fn kvspaceCopyTree(
            h: *mut c_void,
            source_key: *const c_char,
            source_key_length: u64,
            source_key_anchor: *const c_void,
            source_key_format: i32,
            destination_key: *const c_char,
            destination_key_length: u64,
            destination_key_anchor: *const c_void,
            destination_key_format: i32,
        ) -> i32;
    }
}

pub fn binary_path(path: &str) -> Result<Vec<u8>, String> {
    let mut length = 0;
    let encode = |data: *mut u8, capacity, used: &mut u64| unsafe {
        ffi::kvspaceKeyEncode(
            path.as_ptr(),
            path.len() as u64,
            ptr::null(),
            KVSPACE_TEXT_STRICT,
            data,
            capacity,
            used,
        )
    };
    if encode(ptr::null_mut(), 0, &mut length) != 0 {
        return Err(format!("invalid path {path}"));
    }
    let mut bytes = vec![0; length as usize];
    if encode(bytes.as_mut_ptr(), length, &mut length) != 0 {
        return Err(format!("invalid path {path}"));
    }
    Ok(bytes)
}

fn path_text(data: *const u8, length: u64, format: i32) -> String {
    let mut used = 0;
    let render = |text: *mut u8, capacity, used: &mut u64| unsafe {
        ffi::kvspaceKeyToText(
            data,
            length,
            ptr::null(),
            format,
            KVSPACE_TEXT_STRICT,
            text,
            capacity,
            used,
        )
    };
    assert_eq!(render(ptr::null_mut(), 0, &mut used), 0);
    let mut bytes = vec![0; used as usize + 1];
    assert_eq!(render(bytes.as_mut_ptr(), used + 1, &mut used), 0);
    bytes.truncate(used as usize);
    String::from_utf8(bytes).unwrap()
}

pub fn path_from_binary(data: &[u8]) -> String {
    path_text(data.as_ptr(), data.len() as u64, KVSPACE_KEY_BINARY)
}

fn list_members(handle: *mut c_void, prefix: &str) -> Result<Vec<String>, i32> {
    let mut listing = Listing::default();
    let mut members: Vec<Segment> = Vec::new();
    let mut bytes = Vec::new();
    loop {
        let status = unsafe {
            ffi::kvspaceListMembers(
                handle,
                prefix.as_ptr(),
                prefix.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
                &mut listing,
            )
        };
        if listing.count <= listing.member_capacity && listing.bytes <= listing.data_capacity {
            if status == KVSPACE_MISSING && prefix.ends_with('/') {
                return Ok(Vec::new());
            }
            if status != KVSPACE_OK {
                return Err(status);
            }
            return Ok(members
                .iter()
                .take(listing.count as usize)
                .map(|member| {
                    let name = path_text(ptr::from_ref(member).cast(), 1, KVSPACE_KEY_SEGMENTS);
                    name[1..].to_owned()
                })
                .collect());
        }
        members.resize(listing.count as usize, Segment::default());
        bytes.resize(listing.bytes as usize, 0u8);
        listing.members = members.as_mut_ptr();
        listing.member_capacity = listing.count;
        listing.data = bytes.as_mut_ptr();
        listing.data_capacity = listing.bytes;
    }
}

pub const HEAD_LENGTH: usize = 16;
pub const KVSPACE_OK: i32 = 0;
pub const KVSPACE_MISSING: i32 = -2;

pub fn attribute(wire: &[u8], tag: u8) -> Option<&[u8]> {
    let mut data = ptr::null();
    let mut length = 0;
    let status = unsafe {
        ffi::kvspaceXvalueGetAttr(
            wire.as_ptr(),
            wire.len() as u64,
            tag,
            &mut data,
            &mut length,
        )
    };
    if status != KVSPACE_OK || data.is_null() {
        return None;
    }
    Some(unsafe { std::slice::from_raw_parts(data, length as usize) })
}

pub struct KVSpace {
    handle: *mut c_void,
}

fn check(status: i32) -> Result<(), i32> {
    match status {
        KVSPACE_OK => Ok(()),
        error => Err(error),
    }
}

impl KVSpace {
    pub fn connect(address: &str) -> Result<Self, String> {
        let name = CString::new(address).map_err(|error| error.to_string())?;
        let handle = unsafe { ffi::kvspaceConnect(name.as_ptr()) };
        if handle.is_null() {
            return Err(format!("kvspace connect failed: {address}"));
        }
        Ok(Self { handle })
    }

    pub fn handle(&self) -> *mut c_void {
        self.handle
    }

    fn address(&self, offset: u64) -> Result<*mut u8, i32> {
        let base = unsafe { ffi::kvspaceXvalueInProcessAddress(self.handle) };
        if base.is_null() {
            return Err(-5);
        }
        Ok(unsafe { base.add(offset as usize) })
    }

    pub fn anchor_of(&self, directory: &str) -> Result<Anchor, i32> {
        let mut anchor = Anchor::default();
        check(unsafe {
            ffi::kvspaceAnchorOf(
                self.handle,
                directory.as_ptr(),
                directory.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
                &mut anchor,
            )
        })?;
        Ok(anchor)
    }

    fn resolve(&self, key: Key<'_>) -> Result<*mut u8, i32> {
        let (data, length, anchor, format) = key.arguments();
        let mut offset = 0;
        check(unsafe {
            ffi::kvspaceResolveOffset(self.handle, data, length, anchor, format, &mut offset)
        })?;
        self.address(offset)
    }

    pub fn get(&self, key: &str) -> Result<Option<Vec<u8>>, i32> {
        self.get_key(Key::Text(key))
    }

    pub fn get_array(&self, anchor: &Anchor, array: Array<'_>) -> Result<Option<Vec<u8>>, i32> {
        self.get_key(Key::Member(anchor, &array.segment()?))
    }

    fn get_key(&self, key: Key<'_>) -> Result<Option<Vec<u8>>, i32> {
        let address = match self.resolve(key) {
            Err(KVSPACE_MISSING) => return Ok(None),
            result => result?,
        };
        let head = unsafe { std::slice::from_raw_parts(address, HEAD_LENGTH) };
        let body = u64::from_le_bytes(head[..8].try_into().unwrap()) as usize;
        let attributes = u16::from_le_bytes(head[8..10].try_into().unwrap()) as usize;
        Ok(Some(
            unsafe { std::slice::from_raw_parts(address, HEAD_LENGTH + body + attributes) }
                .to_vec(),
        ))
    }

    pub fn set(&self, key: &str, body: &[u8], attributes: &[u8], storage: u8) -> Result<(), i32> {
        self.set_key(Key::Text(key), body, attributes, storage)
    }

    pub fn set_array(
        &self,
        anchor: &Anchor,
        array: Array<'_>,
        body: &[u8],
        attributes: &[u8],
        storage: u8,
    ) -> Result<(), i32> {
        self.set_key(
            Key::Member(anchor, &array.segment()?),
            body,
            attributes,
            storage,
        )
    }

    fn set_key(
        &self,
        key: Key<'_>,
        body: &[u8],
        attributes: &[u8],
        storage: u8,
    ) -> Result<(), i32> {
        if storage > 6 || attributes.len() > u16::MAX as usize {
            return Err(-22);
        }
        let (data, length, anchor, format) = key.arguments();
        let mut offset = 0;
        check(unsafe {
            ffi::kvspaceRealloc(
                self.handle,
                data,
                length,
                anchor,
                format,
                body.len() as u64,
                attributes.len() as u64,
                &mut offset,
            )
        })?;
        let address = self.address(offset)?;
        unsafe {
            *address.add(10) = storage;
            ptr::copy_nonoverlapping(body.as_ptr(), address.add(HEAD_LENGTH), body.len());
            ptr::copy_nonoverlapping(
                attributes.as_ptr(),
                address.add(HEAD_LENGTH + body.len()),
                attributes.len(),
            );
        }
        Ok(())
    }

    pub fn write_body(&self, key: &str, offset: usize, data: &[u8]) -> Result<(), i32> {
        let address = self.resolve(Key::Text(key))?;
        let length = u64::from_le(unsafe { ptr::read_unaligned(address.cast::<u64>()) }) as usize;
        if offset > length || data.len() > length - offset {
            return Err(-22);
        }
        unsafe {
            ptr::copy_nonoverlapping(data.as_ptr(), address.add(HEAD_LENGTH + offset), data.len())
        };
        Ok(())
    }

    pub fn list(&self, prefix: &str) -> Result<Vec<String>, i32> {
        list_members(self.handle, prefix)
    }

    pub fn delete(&self, key: &str) -> Result<(), i32> {
        check(unsafe {
            ffi::kvspaceFree(
                self.handle,
                key.as_ptr().cast(),
                key.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
            )
        })
    }
    pub fn delete_tree(&self, key: &str) -> Result<(), i32> {
        check(unsafe {
            ffi::kvspaceDeleteTree(
                self.handle,
                key.as_ptr().cast(),
                key.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
            )
        })
    }
    pub fn make_index(&self, key: &str) -> Result<(), i32> {
        check(unsafe {
            ffi::kvspaceMakeIndex(
                self.handle,
                key.as_ptr().cast(),
                key.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
            )
        })
    }
    pub fn copy(&self, source: &str, target: &str) -> Result<(), i32> {
        check(unsafe {
            ffi::kvspaceCopy(
                self.handle,
                source.as_ptr().cast(),
                source.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
                target.as_ptr().cast(),
                target.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
            )
        })
    }
    pub fn copy_tree(&self, source: &str, target: &str) -> Result<(), i32> {
        check(unsafe {
            ffi::kvspaceCopyTree(
                self.handle,
                source.as_ptr().cast(),
                source.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
                target.as_ptr().cast(),
                target.len() as u64,
                ptr::null(),
                KVSPACE_TEXT_STRICT,
            )
        })
    }
}

impl Drop for KVSpace {
    fn drop(&mut self) {
        unsafe { ffi::kvspaceClose(self.handle) };
    }
}
