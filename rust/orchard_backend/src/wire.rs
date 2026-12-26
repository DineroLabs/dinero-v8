//! Bounded wire primitives and stable backend status codes.

use std::panic::{catch_unwind, AssertUnwindSafe};

// Draft protocol/ABI-v1 limit; do not increase without a versioned codec and ABI review.
pub const MAX_ACTIONS: usize = 8;
pub(crate) const MAX_BUNDLE_BYTES: usize = 64 * 1024;
pub(crate) const MAX_MONEY: u64 = 26_542_800_000_000_000;

#[repr(i32)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Status {
    NullArgument = 1,
    Limit = 2,
    Truncated = 3,
    Format = 4,
    Encoding = 5,
    Proof = 6,
    SpendSignature = 7,
    BindingSignature = 8,
    Panic = 9,
    TrailingBytes = 10,
    Money = 11,
    DuplicateNullifier = 12,
    BalanceMismatch = 13,
}

pub(crate) struct Reader<'a> {
    bytes: &'a [u8],
    offset: usize,
}

impl<'a> Reader<'a> {
    pub(crate) fn new(bytes: &'a [u8]) -> Self {
        Self { bytes, offset: 0 }
    }

    pub(crate) fn take(&mut self, len: usize) -> Result<&'a [u8], Status> {
        let end = self.offset.checked_add(len).ok_or(Status::Limit)?;
        let result = self.bytes.get(self.offset..end).ok_or(Status::Truncated)?;
        self.offset = end;
        Ok(result)
    }

    pub(crate) fn array<const N: usize>(&mut self) -> Result<[u8; N], Status> {
        self.take(N)?.try_into().map_err(|_| Status::Truncated)
    }

    pub(crate) fn byte(&mut self) -> Result<u8, Status> {
        Ok(self.array::<1>()?[0])
    }

    pub(crate) fn u32(&mut self) -> Result<u32, Status> {
        Ok(u32::from_le_bytes(self.array::<4>()?))
    }

    pub(crate) fn i64(&mut self) -> Result<i64, Status> {
        Ok(i64::from_le_bytes(self.array::<8>()?))
    }

    pub(crate) fn finish(&self) -> Result<(), Status> {
        if self.offset == self.bytes.len() {
            Ok(())
        } else {
            Err(Status::TrailingBytes)
        }
    }
}

pub(crate) fn boundary(f: impl FnOnce() -> Result<(), Status>) -> i32 {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(())) => 0,
        Ok(Err(status)) => status as i32,
        Err(payload) => {
            // Dropping an arbitrary panic payload can itself panic. Avoid a
            // second unwind escaping this C boundary; leaking a panic payload
            // is preferable to unwinding through foreign code.
            std::mem::forget(payload);
            Status::Panic as i32
        }
    }
}
