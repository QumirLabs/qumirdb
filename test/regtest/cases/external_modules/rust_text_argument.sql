-- A TEXT argument reaches Rust as StringView: a byte pointer and a length.
CREATE MODULE text_fns LANGUAGE rust AS $$
#[repr(C)]
pub struct StringView { pub data: *const u8, pub size: i64 }
fn bytes(s: &StringView) -> &[u8] {
  if s.size == 0 { &[] } else { unsafe { std::slice::from_raw_parts(s.data, s.size as usize) } }
}
#[no_mangle]
pub extern "C" fn first_byte(s: StringView) -> i64 {
  bytes(&s).first().map_or(-1, |b| *b as i64)
}
// UTF-8 characters: the bytes that do not continue a sequence.
#[no_mangle]
pub extern "C" fn char_count(s: StringView) -> i64 {
  bytes(&s).iter().filter(|b| **b & 0xC0 != 0x80).count() as i64
}
$$;
CREATE FUNCTION first_byte(s TEXT) RETURNS BIGINT SET MODULE TO text_fns;
CREATE FUNCTION char_count(s VARCHAR) RETURNS BIGINT SET MODULE TO text_fns;
SELECT id, first_byte(s) AS b, char_count(s) AS c FROM t;
