//! Native 0x32 v2 records are not v3 records. In particular bit 1 is
//! swapCmdCtrl, not an actor extension, and kind 4 means key, not wheel.
pub const LIMIT: usize = 128;
pub const TIMED: u16 = 8;

pub struct Batch<'a> {
    pub session: u32,
    pub flags: u16,
    pub count: usize,
    pub base: i64,
    pub lease: i64,
    pub seq: u32,
    records: &'a [u8],
    offsets: &'a [u8],
}

impl<'a> Batch<'a> {
    pub fn parse(bytes: &'a [u8]) -> Option<Self> {
        let header = bytes.get(..8)?;
        let count = u16::from_be_bytes(header[4..6].try_into().ok()?) as usize;
        let flags = u16::from_be_bytes(header[6..8].try_into().ok()?);
        let timed = flags & TIMED != 0;
        let end = 8 + count * 12;
        let expected = end + if timed { 20 + count * 4 } else { 0 };
        if count > LIMIT || bytes.len() != expected {
            return None;
        }
        let records = &bytes[8..end];
        if records.chunks_exact(12).any(|r| !(1..=4).contains(&r[0])) {
            return None;
        }
        let mut result = Self {
            session: u32::from_be_bytes(header[..4].try_into().ok()?),
            flags,
            count,
            base: 0,
            lease: 0,
            seq: 0,
            records,
            offsets: &[],
        };
        if timed {
            let t = &bytes[end..];
            result.base = i64::from_be_bytes(t[..8].try_into().ok()?);
            result.lease = i64::from_be_bytes(t[8..16].try_into().ok()?);
            result.seq = u32::from_be_bytes(t[16..20].try_into().ok()?);
            result.offsets = &t[20..];
        }
        Some(result)
    }

    pub fn records(&self) -> impl Iterator<Item = (u8, u8, u16, i32, i32, u32)> + '_ {
        self.records.chunks_exact(12).enumerate().map(|(i, r)| {
            let offset = self
                .offsets
                .get(i * 4..i * 4 + 4)
                .map_or(0, |v| u32::from_be_bytes([v[0], v[1], v[2], v[3]]));
            (
                r[0],
                r[1],
                u16::from_be_bytes([r[2], r[3]]),
                i32::from_be_bytes([r[4], r[5], r[6], r[7]]),
                i32::from_be_bytes([r[8], r[9], r[10], r[11]]),
                offset,
            )
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn native_layout_is_distinct_and_exact() {
        let mut frame = vec![
            0, 0, 0, 3, 0, 1, 0, 10, 4, 1, 0, 6, 255, 255, 255, 255, 0, 0, 0, 0,
        ];
        frame.extend_from_slice(&[0; 24]);
        frame[43] = 17;
        let batch = Batch::parse(&frame).unwrap();
        assert_eq!(batch.records().next(), Some((4, 1, 6, -1, 0, 17)));
        for n in 0..frame.len() {
            assert!(Batch::parse(&frame[..n]).is_none());
        }
        frame[8] = 5;
        assert!(Batch::parse(&frame).is_none());
        assert!(Batch::parse(&[0, 0, 0, 1, 0, 0, 0, 1]).is_some());
    }
}
