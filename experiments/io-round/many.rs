
// Private benchmark. All handles refer to distinct, locked files. Recheck
// emptiness before reserving one dense span. Keep aligned whole pages out.
#[repr(C)]
pub struct Piece {
    h: u32,
    len: u32,
    at: u32,
    rc: i32,
}

#[no_mangle]
pub unsafe extern "C" fn pack_reserve(ctx: u32, v: *const Piece, n: usize) -> i64 {
    let _g = Guard::new(ctx);
    if n == 0 || n > 256 || clone_of(ctx) { return -22; }
    let Some(files) = files_of(ctx) else { return -5 };
    let mut size = 0;
    for e in core::slice::from_raw_parts(v, n) {
        if e.at != size || e.len == 0 || e.len > 4088 { return -22; }
        let Some(fd) = files.get(e.h as usize) else { return -5 };
        if fd.map.len() != 0 { return -11; }
        size += (e.len + 7) & !7;
    }
    // Only individual files require page alignment. A batch's aggregate
    // size is not a reason to realign its start.
    let Some(ptr) = ctx_field!(ctx, data_next) else { return -5 };
    let off = *ptr;
    let Some(end) = off.checked_add(size as u64) else { return -12 };
    if end >= BASE_LIMIT { return -12; }
    *ptr = end;
    off as i64
}

#[no_mangle]
pub unsafe extern "C" fn pack_commit(ctx: u32, v: *mut Piece, n: usize, start: u64, done: usize) {
    let _g = Guard::new(ctx);
    // The buffered write has already published the size. No size change.
    for e in core::slice::from_raw_parts_mut(v, n) {
        if (e.at + e.len) as usize > done { break; }
        e.rc = -5;
        let Some(fd) = files_of(ctx).and_then(|f| f.get_mut(e.h as usize)) else { continue };
        if fd.map.len() == 0 {
            e.rc = match fd.map.insert_ctx(0, start + e.at as u64, e.len as u64, &ctx) {
                Ok(_) => 0,
                Err(err) => errno(err) as i32,
            };
        }
    }
}
