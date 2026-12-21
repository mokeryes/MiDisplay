use midisplay_runtime::file_chunk::{transform, HEADER, MAX};

/// Transform a complete 0x28 frame. Returns 0 on any error. No raw fallback.
/// # Safety
/// Input and output must be valid non-overlapping buffers of the declared sizes.
#[no_mangle]
pub unsafe extern "C" fn md_file_chunk_v3(
    input: *const u8,
    len: usize,
    output: *mut u8,
    cap: usize,
    decode: u8,
) -> usize {
    if input.is_null() || output.is_null() || len > MAX + HEADER || decode > 1 {
        return 0;
    }
    std::panic::catch_unwind(|| {
        // SAFETY: disjoint caller buffers per ABI contract.
        let (src, dst) = unsafe {
            (
                std::slice::from_raw_parts(input, len),
                std::slice::from_raw_parts_mut(output, cap.min(MAX + HEADER)),
            )
        };
        transform(src, dst, decode == 1).unwrap_or(0)
    })
    .unwrap_or(0)
}
