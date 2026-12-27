//! Regression tests for decisions shared by both platform adapters.
use midisplay_runtime::{
    media_clock::{MediaClock, SIZE},
    native_state::*,
};

#[test]
fn path_rejects_unmatched_response_and_expires_after_sleep() {
    let mut sink = MediaClock::new("aaaaaaaa-0000-0000-0000-000000000000", 1, 0).unwrap();
    let mut source = MediaClock::new("bbbbbbbb-0000-0000-0000-000000000000", 2, 1).unwrap();
    let mut frame = [0; 40];
    frame[11] = 2;
    frame[24..28].copy_from_slice(&30000u32.to_be_bytes());
    let mut request = [0; SIZE];
    let mut response = [0; SIZE];
    assert_eq!(sink.receive(&mut frame, 1000, 1000, &mut request), Some(3));
    assert_eq!(&frame[24..28], &[0; 4]);
    assert_eq!(
        source.receive(&mut request, 51100, 51110, &mut response),
        Some(2)
    );
    let mut unmatched = response;
    unmatched[47] ^= 1;
    // Authenticated probe reply with mismatched pending t1 is ignored routinely (Some(0)),
    // without consuming pending or calibrating the path.
    assert_eq!(
        sink.receive(&mut unmatched, 1210, 1210, &mut request),
        Some(0)
    );
    let mut probe_frame = frame;
    probe_frame[16..24].copy_from_slice(&52000i64.to_be_bytes());
    probe_frame[24..28].copy_from_slice(&30000u32.to_be_bytes());
    assert_eq!(
        sink.receive(&mut probe_frame, 1215, 1215, &mut request),
        Some(1)
    );
    assert_eq!(&probe_frame[24..28], &[0; 4]);
    assert_eq!(&probe_frame[16..24], &1215i64.to_be_bytes());
    assert_eq!(
        sink.receive(&mut response, 1210, 1210, &mut request),
        Some(0)
    );
    frame[16..24].copy_from_slice(&52000i64.to_be_bytes());
    frame[24..28].copy_from_slice(&30000u32.to_be_bytes());
    assert_eq!(sink.receive(&mut frame, 2100, 2100, &mut request), Some(1));
    assert_eq!(&frame[16..24], &2000i64.to_be_bytes());
    assert_eq!(&frame[24..28], &30000u32.to_be_bytes());
    assert_eq!(
        sink.receive(&mut frame, 9000000, 9000000, &mut request),
        Some(3)
    );
    assert_eq!(&frame[24..28], &[0; 4]);
    assert_eq!(&frame[16..24], &9000000i64.to_be_bytes());
}

#[test]
fn keyboard_edges_watermark_and_time_boundaries() {
    assert_eq!(key(0xe0, true, false, false, false), 3);
    assert_eq!(key(0xe0, true, true, true, false), 1);
    assert_eq!(key(0xe0, false, true, true, false), 1);
    assert_eq!(key(0xe0, false, false, true, false), 2);
    assert_eq!(key(4, true, true, true, false), 3);
    assert_eq!(key(4, true, false, false, true), 1);
    assert!(active(500000, 0));
    assert!(!active(500001, 0));
    assert!(!active(0, 1));
    assert!(!ready(1999, 0, 0, 64, false));
    assert!(ready(2000, 0, 0, 64, false));
    assert!(ready(1, 0, 0, 65, false));
    assert!(ready(1, 0, 0, 1, true));
    assert_eq!(hold(i64::MAX), 8000);
    assert_eq!(race(i64::MAX), 60000);
}

#[test]
fn transfer_counts_must_match_before_commit() {
    assert!(validate_end(0, 0, 0, 0, 0, 0, true));
    assert!(validate_end(123, 1, 123, 1, 0, 0, false));
    assert!(!validate_end(123, 1, 120, 1, 120, 1, true));
    assert!(!validate_end(123, 1, 123, 1, 124, 1, true));
    assert!(!validate_end(123, 1, 123, 2, 123, 2, true));
    assert!(!validate_end(123, -1, 123, -1, 123, -1, true));
    for state in [ACTIVE, PREPARING, AWAIT_ACK] {
        let paused = transfer(state, 5);
        assert_eq!(transfer(paused, 5), 0);
        assert_eq!(transfer(paused, 8), state);
        assert_eq!(transfer(paused, CANCELLED), CANCELLED);
        assert_eq!(transfer(paused, FAILED), FAILED);
    }
}
