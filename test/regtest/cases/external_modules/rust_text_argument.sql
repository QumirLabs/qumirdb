-- A TEXT argument reaches Rust as StringView: a byte pointer and a length.
-- The is_null tests let LLVM drop the null-dereference panics of a Rust debug
-- build, which the browser cannot link (#1188).
CREATE MODULE text_fns LANGUAGE rust AS $$
#[repr(C)]
pub struct StringView { pub data: *const u8, pub size: i64 }
// Byte i of s, or -1 past its end.
fn byte(s: &StringView, i: i64) -> i64 {
  let p = s.data.wrapping_add(i as usize);
  if i < s.size && !p.is_null() { unsafe { *p as i64 } } else { -1 }
}
#[no_mangle]
pub extern "C" fn first_byte(s: StringView) -> i64 {
  byte(&s, 0)
}
// UTF-8 characters: the bytes that do not continue a sequence.
#[no_mangle]
pub extern "C" fn char_count(s: StringView) -> i64 {
  let mut n = 0i64;
  let mut i = 0i64;
  while i < s.size {
    if byte(&s, i) & 0xC0 != 0x80 {
      n = n.wrapping_add(1);
    }
    i = i.wrapping_add(1);
  }
  n
}
$$;
CREATE FUNCTION first_byte(s TEXT) RETURNS BIGINT SET MODULE TO text_fns;
CREATE FUNCTION char_count(s VARCHAR) RETURNS BIGINT SET MODULE TO text_fns;
-- A literal '' has a null data pointer; lower() gives a computed string.
SELECT id, first_byte(s) AS b, char_count(s) AS c,
       first_byte('') AS e, char_count(lower(s)) AS l
FROM t;
