-- Integer overflow in a Rust function wraps on every target instead of panicking.
CREATE MODULE wrapping LANGUAGE rust AS $$
#[no_mangle]
pub extern "C" fn past_max(a: f64) -> i64 {
  i64::MAX + a as i64
}
$$;
CREATE FUNCTION past_max(a DOUBLE) RETURNS BIGINT
SET MODULE TO wrapping SET SYMBOL TO past_max;
SELECT a, past_max(a) FROM t;
