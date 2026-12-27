use kvspace::{attribute, binary_path, path_from_binary, KVSpace, HEAD_LENGTH, KVSPACE_MISSING};

#[test]
fn typed_paths() {
    assert_eq!(binary_path("/").unwrap(), [0x80, 0]);
    assert_eq!(binary_path("/a").unwrap(), [0x11, b'a']);
    assert_eq!(binary_path("/a/").unwrap(), [0x91, b'a']);
    assert_eq!(binary_path("/@uint8:47/").unwrap(), [0x86, 47]);
    for path in [
        "/",
        "/x/@int64:65",
        "/x/65",
        "/x/%40int64:65",
        "/vthread/@uint64:4294967343/@uint32:1/",
    ] {
        assert_eq!(path_from_binary(&binary_path(path).unwrap()), path);
    }
    assert!(binary_path("/x/@uint8:256").is_err());
}

#[test]
#[should_panic]
fn empty_binary_is_not_an_absolute_path() {
    path_from_binary(&[]);
}

#[test]
fn storage_and_attributes() {
    let directory = std::env::temp_dir().join(format!("kvspace-wire-{}", std::process::id()));
    std::fs::create_dir(&directory).unwrap();
    let address = format!("shm://{}/store", directory.display());
    let space = KVSpace::connect(&address).unwrap();
    let body = 42i64.to_le_bytes();
    let attributes = [9, 2, 0, 17, 18];
    for storage in 0..=6 {
        space.set("/x", &body, &attributes, storage).unwrap();
        let wire = space.get("/x").unwrap().unwrap();
        assert_eq!(wire[10], storage);
        assert_eq!(&wire[11..HEAD_LENGTH], &[0; 5]);
        assert_eq!(&wire[HEAD_LENGTH..HEAD_LENGTH + 8], &body);
        assert_eq!(attribute(&wire, 9), Some(&[17, 18][..]));
    }
    assert!(space.set("/x", &body, &[], 7).is_err());
    space.set("/x", &body, &[], 0).unwrap();
    assert!(space.write_body("/x", 7, &[1, 2]).is_err());
    space.write_body("/x", 0, &[43]).unwrap();
    space.copy("/x", "/y").unwrap();
    drop(space);
    let reopened = KVSpace::connect(&address).unwrap();
    assert_eq!(
        &reopened.get("/y").unwrap().unwrap()[HEAD_LENGTH..],
        &43i64.to_le_bytes()
    );
    assert_eq!(reopened.get("/x"), reopened.get("/y"));
    reopened.delete("/x").unwrap();
    assert_eq!(reopened.delete("/x"), Err(KVSPACE_MISSING));
    assert_eq!(reopened.get("/x"), Ok(None));
    drop(reopened);
    std::fs::remove_dir_all(directory).unwrap();
}

#[test]
fn mixed_members() {
    let directory = std::env::temp_dir().join(format!("kvspace-members-{}", std::process::id()));
    std::fs::create_dir(&directory).unwrap();
    let space = KVSpace::connect(&format!("shm://{}/store", directory.display())).unwrap();
    space.make_index("/t/").unwrap();
    space.set("/t", b"keep", &[], 0).unwrap();
    assert_eq!(space.list("/t"), Err(-20));
    assert_eq!(space.delete_tree("/t"), Err(-22));
    assert_eq!(space.copy_tree("/t/", "/copy"), Err(-22));
    let mut names = [
        "65",
        "@int64:65",
        "%40int64:65",
        "@bool:true",
        "@float64.e11m52:0x8000000000000000",
    ];
    names.sort();
    for (index, name) in names.iter().enumerate() {
        space
            .set(&format!("/t/{name}"), &[index as u8], &[], 0)
            .unwrap();
    }
    space.copy_tree("/t/", "/copy/").unwrap();
    space.delete_tree("/t/").unwrap();
    assert_eq!(space.get("/copy").unwrap(), None);
    assert_eq!(&space.get("/t").unwrap().unwrap()[HEAD_LENGTH..], b"keep");
    let mut copied = space.list("/copy/").unwrap();
    copied.sort();
    assert_eq!(copied, names);
    for (index, name) in copied.iter().enumerate() {
        assert_eq!(
            space.get(&format!("/copy/{name}")).unwrap().unwrap()[HEAD_LENGTH],
            index as u8
        );
    }
    drop(space);
    std::fs::remove_dir_all(directory).unwrap();
}
