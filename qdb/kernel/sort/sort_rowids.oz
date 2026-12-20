(block
  (pragma language overloads)

  ;; Row-id sort helpers. Row ids are packed as (batch << 32) | row, matching
  ;; the native TRowId helpers. The sort kernels below work directly over the
  ;; caller-owned row-id permutation and read key values from TRowSet columns.

  (fun sr_batch_index ((var row_id i64)) -> i64
    (block
      (return (>> row_id (: 32 i64)))))

  (fun sr_row_index ((var row_id i64)) -> i64
    (block
      (return (& row_id (: 4294967295 i64)))))

  (fun sr_column
       ((var store <ptr TRowSet>) (var row_id i64) (var column_idx i64)) -> TColumn
    (block
      (var batch = (index store (call sr_batch_index row_id)))
      (var columns = (field batch Columns))
      (return (index columns column_idx))))

  (fun sr_row_valid
       ((var store <ptr TRowSet>) (var row_id i64) (var column_idx i64)) -> bool
    (block
      (var col = (call sr_column store row_id column_idx))
      (if (== (cast (field col Mask) i64) (: 0 i64))
        (block (return #t)))
      (return (call bitoff
        (field col Mask)
        (call sr_row_index row_id)
        (cast (field col MaskBitOffset) i64)))))

  (fun sr_load_fixed_key [Value]
       ((var store <ptr TRowSet>)
        (var row_id i64)
        (var column_idx i64)
        (var type_witness <ptr Value>)) -> Value
    (block
      (var col = (call sr_column store row_id column_idx))
      (var data = (cast (cast (field col Data) i64) <ptr Value>))
      (return (index data (call sr_row_index row_id)))))

  (fun sr_load_bool_key
       ((var store <ptr TRowSet>) (var row_id i64) (var column_idx i64)) -> u8
    (block
      (var col = (call sr_column store row_id column_idx))
      (if (call bitoff
            (cast (cast (field col Data) i64) <ptr u8>)
            (call sr_row_index row_id)
            (cast (field col DataBitOffset) i64))
        (block (return (: 1 u8))))
      (return (: 0 u8))))

  ;; Fixed-width keys sort (key, row id) arrays: qumir_radix_key runs once per
  ;; row, and each pass reads the keys in order instead of fetching every value
  ;; through its row id. work holds keys and scattered keys of Key (u32 for keys
  ;; of at most 32 bits, else u64), then the scattered ids: RowIdSortOf's slots.

  ;; One stable counting pass over byte `digit` (bits) of keys, scattering keys
  ;; and ids into keys_out and ids_out. When every key has the same byte there,
  ;; it scatters nothing and returns #f.
  (fun sr_keyed_count_pass [Key]
       ((var keys <ptr Key>)
        (var ids <ptr i64>)
        (var keys_out <ptr Key>)
        (var ids_out <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var digit i64)
        (var desc bool)) -> bool
    (block
      (var i = (: 0 i64))
      (while (< i (: 256 i64))
        (block
          (= counts [i] (: 0 u32))
          (= i (+ i (: 1 i64)))))
      (var shift = (cast digit Key))
      (var byte_mask = (cast (: 255 i64) Key))
      (= i (: 0 i64))
      (while (< i n)
        (block
          (var bucket = (cast (& (>> (index keys i) shift) byte_mask) i64))
          (= counts [bucket] (+ (index counts bucket) (: 1 u32)))
          (= i (+ i (: 1 i64)))))

      ;; Exclusive offsets in output order: DESC walks the buckets downwards.
      (var offset = (: 0 u32))
      (= i (: 0 i64))
      (while (< i (: 256 i64))
        (block
          (var bucket = i)
          (if desc
            (block (= bucket (- (: 255 i64) i))))
          (var bucket_rows = (index counts bucket))
          (if (== (cast bucket_rows i64) n)
            (block (return #f)))
          (= counts [bucket] offset)
          (= offset (+ offset bucket_rows))
          (= i (+ i (: 1 i64)))))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (var key = (index keys i))
          (var bucket = (cast (& (>> key shift) byte_mask) i64))
          (var place = (cast (index counts bucket) i64))
          (= keys_out [place] key)
          (= ids_out [place] (index ids i))
          (= counts [bucket] (+ (index counts bucket) (: 1 u32)))
          (= i (+ i (: 1 i64)))))
      (return #t)))

  ;; Stable LSD sort of ids[0, n) by keys over key_bits bits. The passes move
  ;; the arrays back and forth; the sorted ids end in ids, and the sorted keys in
  ;; keys or keys_work, which it returns.
  (fun sr_keyed_sort [Key]
       ((var keys <ptr Key>)
        (var ids <ptr i64>)
        (var keys_work <ptr Key>)
        (var ids_work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var key_bits i64)
        (var desc bool)) -> <ptr Key>
    (block
      (var src_keys = keys)
      (var src_ids = ids)
      (var dst_keys = keys_work)
      (var dst_ids = ids_work)
      (var digit = (: 0 i64))
      (while (< digit key_bits)
        (block
          (if (call sr_keyed_count_pass src_keys src_ids dst_keys dst_ids counts n digit desc)
            (block
              (var keys_tmp = src_keys)
              (= src_keys dst_keys)
              (= dst_keys keys_tmp)
              (var ids_tmp = src_ids)
              (= src_ids dst_ids)
              (= dst_ids ids_tmp)))
          (= digit (+ digit (: 8 i64)))))
      (if (!= (cast src_ids i64) (cast ids i64))
        (block
          (var i = (: 0 i64))
          (while (< i n)
            (block
              (= ids [i] (index src_ids i))
              (= i (+ i (: 1 i64)))))))
      (return src_keys)))

  (fun sort_fixed_rowids [Value Key]
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr u64>)
        (var counts <ptr u32>)
        (var n i64)
        (var key_bits i64)
        (var desc bool)
        (var type_witness <ptr Value>)
        (var key_witness <ptr Key>)
        (var key_bytes i64))
    (block
      (var keys = (cast work <ptr Key>))
      (var keys_work = (cast (+ (cast work i64) (* n key_bytes)) <ptr Key>))
      (var ids_work = (cast (+ (cast work i64) (* n (* key_bytes (: 2 i64)))) <ptr i64>))
      (var i = (: 0 i64))
      (while (< i n)
        (block
          (= keys [i] (cast (call qumir_radix_key
            (call sr_load_fixed_key store (index row_ids i) column_idx type_witness)) Key))
          (= i (+ i (: 1 i64)))))
      (call sr_keyed_sort keys row_ids keys_work ids_work counts n key_bits desc)))

  ;; NULL rows keep their input order at the chosen end, as in the 257-bucket
  ;; passes; only the valid rows are sorted.
  (fun sort_fixed_rowids_nullable [Value Key]
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr u64>)
        (var counts <ptr u32>)
        (var n i64)
        (var key_bits i64)
        (var desc bool)
        (var nulls_first bool)
        (var type_witness <ptr Value>)
        (var key_witness <ptr Key>)
        (var key_bytes i64))
    (block
      (var keys = (cast work <ptr Key>))
      (var keys_work = (cast (+ (cast work i64) (* n key_bytes)) <ptr Key>))
      (var ids_work = (cast (+ (cast work i64) (* n (* key_bytes (: 2 i64)))) <ptr i64>))
      ;; Valid rows go to the front of ids_work, NULL rows to its back.
      (var valid = (: 0 i64))
      (var nulls = (: 0 i64))
      (var i = (: 0 i64))
      (while (< i n)
        (block
          (var row = (index row_ids i))
          (if (call sr_row_valid store row column_idx)
            (block
              (= keys [valid] (cast (call qumir_radix_key
                (call sr_load_fixed_key store row column_idx type_witness)) Key))
              (= ids_work [valid] row)
              (= valid (+ valid (: 1 i64))))
            (block
              (= nulls (+ nulls (: 1 i64)))
              (= ids_work [(- n nulls)] row)))
          (= i (+ i (: 1 i64)))))

      (var valid_base = (: 0 i64))
      (var null_base = valid)
      (if nulls_first
        (block
          (= valid_base nulls)
          (= null_base (: 0 i64))))
      (= i (: 0 i64))
      (while (< i valid)
        (block
          (= row_ids [(+ valid_base i)] (index ids_work i))
          (= i (+ i (: 1 i64)))))
      (= i (: 0 i64))
      (while (< i nulls)
        (block
          (= row_ids [(+ null_base i)] (index ids_work (- (- n (: 1 i64)) i)))
          (= i (+ i (: 1 i64)))))
      (var valid_ids = (cast (+ (cast row_ids i64) (* valid_base (: 8 i64))) <ptr i64>))
      (call sr_keyed_sort keys valid_ids keys_work ids_work counts valid key_bits desc)))

  ;; BinInt (128-bit decimal) radix key for one 64-bit half. A signed 128-bit value
  ;; orders as (Hi signed, Lo unsigned): flip Hi's sign bit, leave Lo as-is. Radix is
  ;; stable + LSD, so sorting by Lo first and Hi last makes Hi the primary key.
  (fun sr_binint_radix_key
       ((var store <ptr TRowSet>)
        (var row_id i64)
        (var column_idx i64)
        (var use_hi bool)) -> u64
    (block
      (var witness = (cast (: 0 i64) <ptr BinInt>))
      (var v = (call sr_load_fixed_key store row_id column_idx witness))
      ;; BinInt is an i128: take its halves with a shift, and flip the sign bit
      ;; of the high half so radix ordering matches signed ordering.
      (var raw = (field v V))
      (if use_hi
        (block
          (return (^ (cast (>> raw (: 64 i128)) u64) (<< (: 1 u64) (: 63 u64))))))
      (return (cast raw u64))))

  (fun sort_binint_rowids_count_pass
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var digit i64)
        (var desc bool)
        (var use_hi bool))
    (block
      (var i i64)
      (= i (: 0 i64))
      (while (< i (: 256 i64))
        (block
          (= counts [i] (: 0 u32))
          (= i (+ i (: 1 i64)))))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row = (index row_ids i))
          (var bucket = (call qumir_radix_digit
            (call sr_binint_radix_key store row column_idx use_hi) digit))
          (if desc
            (block (= bucket (- (: 255 u32) bucket))))
          (var bucket_index = (cast bucket i64))
          (= counts [bucket_index] (+ (index counts bucket_index) (: 1 u32)))
          (= i (+ i (: 1 i64)))))

      (= i (: 1 i64))
      (while (< i (: 256 i64))
        (block
          (= counts [i] (+ (index counts i) (index counts (- i (: 1 i64)))))
          (= i (+ i (: 1 i64)))))

      (= i n)
      (while (> i (: 0 i64))
        (block
          (= i (- i (: 1 i64)))
          (var row = (index row_ids i))
          (var bucket = (call qumir_radix_digit
            (call sr_binint_radix_key store row column_idx use_hi) digit))
          (if desc
            (block (= bucket (- (: 255 u32) bucket))))
          (var bucket_index = (cast bucket i64))
          (var place = (- (index counts bucket_index) (: 1 u32)))
          (= work [(cast place i64)] row)
          (= counts [bucket_index] place)))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (= row_ids [i] (index work i))
          (= i (+ i (: 1 i64)))))))

  (fun sort_binint_rowids
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (var digit i64)
      (= digit (: 0 i64))
      (while (< digit (: 64 i64))
        (block
          (call sort_binint_rowids_count_pass
            store column_idx row_ids work counts n digit desc #f)
          (= digit (+ digit (: 8 i64)))))
      (= digit (: 0 i64))
      (while (< digit (: 64 i64))
        (block
          (call sort_binint_rowids_count_pass
            store column_idx row_ids work counts n digit desc #t)
          (= digit (+ digit (: 8 i64)))))))

  (fun sort_binint_rowids_count_pass_nullable
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var digit i64)
        (var desc bool)
        (var nulls_first bool)
        (var use_hi bool))
    (block
      (var i i64)
      (= i (: 0 i64))
      (while (< i (: 257 i64))
        (block
          (= counts [i] (: 0 u32))
          (= i (+ i (: 1 i64)))))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row = (index row_ids i))
          (var bucket i64)
          (if (! (call sr_row_valid store row column_idx))
            (block
              (if nulls_first
                (block (= bucket (: 0 i64)))
                (block (= bucket (: 256 i64)))))
            (block
              (var digit_bucket = (cast (call qumir_radix_digit
                (call sr_binint_radix_key store row column_idx use_hi) digit) i64))
              (if desc
                (block (= digit_bucket (- (: 255 i64) digit_bucket))))
              (if nulls_first
                (block (= bucket (+ digit_bucket (: 1 i64))))
                (block (= bucket digit_bucket)))))
          (= counts [bucket] (+ (index counts bucket) (: 1 u32)))
          (= i (+ i (: 1 i64)))))

      (= i (: 1 i64))
      (while (< i (: 257 i64))
        (block
          (= counts [i] (+ (index counts i) (index counts (- i (: 1 i64)))))
          (= i (+ i (: 1 i64)))))

      (= i n)
      (while (> i (: 0 i64))
        (block
          (= i (- i (: 1 i64)))
          (var row = (index row_ids i))
          (var bucket i64)
          (if (! (call sr_row_valid store row column_idx))
            (block
              (if nulls_first
                (block (= bucket (: 0 i64)))
                (block (= bucket (: 256 i64)))))
            (block
              (var digit_bucket = (cast (call qumir_radix_digit
                (call sr_binint_radix_key store row column_idx use_hi) digit) i64))
              (if desc
                (block (= digit_bucket (- (: 255 i64) digit_bucket))))
              (if nulls_first
                (block (= bucket (+ digit_bucket (: 1 i64))))
                (block (= bucket digit_bucket)))))
          (var place = (- (index counts bucket) (: 1 u32)))
          (= work [(cast place i64)] row)
          (= counts [bucket] place)))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (= row_ids [i] (index work i))
          (= i (+ i (: 1 i64)))))))

  (fun sort_binint_rowids_nullable
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool)
        (var nulls_first bool))
    (block
      (var digit i64)
      (= digit (: 0 i64))
      (while (< digit (: 64 i64))
        (block
          (call sort_binint_rowids_count_pass_nullable
            store column_idx row_ids work counts n digit desc nulls_first #f)
          (= digit (+ digit (: 8 i64)))))
      (= digit (: 0 i64))
      (while (< digit (: 64 i64))
        (block
          (call sort_binint_rowids_count_pass_nullable
            store column_idx row_ids work counts n digit desc nulls_first #t)
          (= digit (+ digit (: 8 i64)))))))

  (fun sort_bool_rowids_count_pass
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (var i i64)
      (= i (: 0 i64))
      (while (< i (: 256 i64))
        (block
          (= counts [i] (: 0 u32))
          (= i (+ i (: 1 i64)))))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row = (index row_ids i))
          (var bucket = (cast (call sr_load_bool_key store row column_idx) u32))
          (if desc
            (block (= bucket (- (: 255 u32) bucket))))
          (var bucket_index = (cast bucket i64))
          (= counts [bucket_index] (+ (index counts bucket_index) (: 1 u32)))
          (= i (+ i (: 1 i64)))))

      (= i (: 1 i64))
      (while (< i (: 256 i64))
        (block
          (= counts [i] (+ (index counts i) (index counts (- i (: 1 i64)))))
          (= i (+ i (: 1 i64)))))

      (= i n)
      (while (> i (: 0 i64))
        (block
          (= i (- i (: 1 i64)))
          (var row = (index row_ids i))
          (var bucket = (cast (call sr_load_bool_key store row column_idx) u32))
          (if desc
            (block (= bucket (- (: 255 u32) bucket))))
          (var bucket_index = (cast bucket i64))
          (var place = (- (index counts bucket_index) (: 1 u32)))
          (= work [(cast place i64)] row)
          (= counts [bucket_index] place)))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (= row_ids [i] (index work i))
          (= i (+ i (: 1 i64)))))))

  (fun sort_bool_rowids
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call sort_bool_rowids_count_pass store column_idx row_ids work counts n desc)))

  (fun sort_bool_rowids_count_pass_nullable
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool)
        (var nulls_first bool))
    (block
      (var i i64)
      (= i (: 0 i64))
      (while (< i (: 257 i64))
        (block
          (= counts [i] (: 0 u32))
          (= i (+ i (: 1 i64)))))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row = (index row_ids i))
          (var bucket i64)
          (if (! (call sr_row_valid store row column_idx))
            (block
              (if nulls_first
                (block (= bucket (: 0 i64)))
                (block (= bucket (: 256 i64)))))
            (block
              (var digit_bucket = (cast (call sr_load_bool_key store row column_idx) i64))
              (if desc
                (block (= digit_bucket (- (: 255 i64) digit_bucket))))
              (if nulls_first
                (block (= bucket (+ digit_bucket (: 1 i64))))
                (block (= bucket digit_bucket)))))
          (= counts [bucket] (+ (index counts bucket) (: 1 u32)))
          (= i (+ i (: 1 i64)))))

      (= i (: 1 i64))
      (while (< i (: 257 i64))
        (block
          (= counts [i] (+ (index counts i) (index counts (- i (: 1 i64)))))
          (= i (+ i (: 1 i64)))))

      (= i n)
      (while (> i (: 0 i64))
        (block
          (= i (- i (: 1 i64)))
          (var row = (index row_ids i))
          (var bucket i64)
          (if (! (call sr_row_valid store row column_idx))
            (block
              (if nulls_first
                (block (= bucket (: 0 i64)))
                (block (= bucket (: 256 i64)))))
            (block
              (var digit_bucket = (cast (call sr_load_bool_key store row column_idx) i64))
              (if desc
                (block (= digit_bucket (- (: 255 i64) digit_bucket))))
              (if nulls_first
                (block (= bucket (+ digit_bucket (: 1 i64))))
                (block (= bucket digit_bucket)))))
          (var place = (- (index counts bucket) (: 1 u32)))
          (= work [(cast place i64)] row)
          (= counts [bucket] place)))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (= row_ids [i] (index work i))
          (= i (+ i (: 1 i64)))))))

  (fun sort_bool_rowids_nullable
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr i64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool)
        (var nulls_first bool))
    (block
      (call sort_bool_rowids_count_pass_nullable
        store column_idx row_ids work counts n desc nulls_first)))

  (fun sr_col_offset ((var col TColumn) (var i i64)) -> i64
    (block
      (if (== (cast (field col OffsetWidth) i64) (: 4 i64))
        (block
          (var offsets32 = (cast (cast (field col Offsets) i64) <ptr i32>))
          (return (cast (index offsets32 i) i64))))
      (var offsets64 = (cast (cast (field col Offsets) i64) <ptr i64>))
      (return (index offsets64 i))))

  (fun sr_col_begin ((var col TColumn) (var row i64)) -> i64
    (block
      (return (- (call sr_col_offset col row)
                 (call sr_col_offset col (: 0 i64))))))

  (fun sr_col_size ((var col TColumn) (var row i64)) -> i64
    (block
      (return (- (call sr_col_offset col (+ row (: 1 i64)))
                 (call sr_col_offset col row)))))

  ;; MSD radix over 7-byte chunks (McIlroy, Bostic, McIlroy, "Engineering Radix Sort", 1993):
  ;; a chunk's key is its bytes, zero-padded, over the bytes left clipped to 8, so a string
  ;; that ends in the chunk sorts first and only ties with 8 left read the next chunk.
  (fun sr_string_key
       ((var store <ptr TRowSet>) (var column_idx i64) (var row_id i64) (var depth i64)) -> u64
    (block
      (var col = (call sr_column store row_id column_idx))
      (var data = (cast (cast (field col Data) i64) <ptr u8>))
      (var row = (call sr_row_index row_id))
      (var begin = (+ (call sr_col_begin col row) depth))
      (var left = (- (call sr_col_size col row) depth))
      (var limit = left)
      (if (> limit 7)
        (block (= limit 7)))
      (var key = (: 0 u64))
      (var i = 0)
      (while (< i limit)
        (block
          (= key (| (<< key (: 8 u64)) (cast (index data (+ begin i)) u64)))
          (= i (+ i 1))))
      (= key (<< key (cast (* 8 (- 7 limit)) u64)))
      (if (> left 8)
        (block (= left 8)))
      (return (| (<< key (: 8 u64)) (cast left u64)))))

  ;; memcmp + length tie-break of rows a and b past their first `from` bytes, which
  ;; are equal: -1 / 0 / 1.
  (fun sr_sort_compare
       ((var store <ptr TRowSet>) (var column_idx i64) (var a i64) (var b i64) (var from i64)) -> i64
    (block
      (var a_col = (call sr_column store a column_idx))
      (var b_col = (call sr_column store b column_idx))
      (var a_data = (cast (cast (field a_col Data) i64) <ptr u8>))
      (var b_data = (cast (cast (field b_col Data) i64) <ptr u8>))
      (var a_row = (call sr_row_index a))
      (var b_row = (call sr_row_index b))
      (var a_begin = (call sr_col_begin a_col a_row))
      (var b_begin = (call sr_col_begin b_col b_row))
      (var a_size = (call sr_col_size a_col a_row))
      (var b_size = (call sr_col_size b_col b_row))
      (var limit = a_size)
      (if (< b_size limit)
        (block (= limit b_size)))
      (var i = from)
      (while (< i limit)
        (block
          (var a_byte = (cast (index a_data (+ a_begin i)) i64))
          (var b_byte = (cast (index b_data (+ b_begin i)) i64))
          (if (< a_byte b_byte)
            (block (return (: -1 i64))))
          (if (> a_byte b_byte)
            (block (return (: 1 i64))))
          (= i (+ i (: 1 i64)))))
      (if (< a_size b_size)
        (block (return (: -1 i64))))
      (if (> a_size b_size)
        (block (return (: 1 i64))))
      (return (: 0 i64))))

  ;; Stable insertion sort of ids[lo, hi) by their strings past `from` equal bytes.
  (fun sr_string_insertion
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var ids <ptr i64>)
        (var lo i64)
        (var hi i64)
        (var from i64)
        (var desc bool))
    (block
      (var i = (+ lo 1))
      (while (< i hi)
        (block
          (var row = (index ids i))
          (var j = (- i 1))
          (var moving = #t)
          (while (&& (>= j lo) moving)
            (block
              (var cmp = (call sr_sort_compare store column_idx (index ids j) row from))
              (if desc
                (block (= cmp (- 0 cmp))))
              (if (> cmp 0)
                (block
                  (= ids [(+ j 1)] (index ids j))
                  (= j (- j 1)))
                (block (= moving #f)))))
          (= ids [(+ j 1)] row)
          (= i (+ i 1))))))

  ;; Sorts ids[lo, hi) by their chunk keys at `depth` in keys[lo, hi), then each tie with
  ;; 8 bytes left: a short one at once, a longer one later from the stack (lo, hi, depth).
  ;; Returns the new stack top.
  (fun sr_string_sort_range
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var ids <ptr i64>)
        (var keys <ptr u64>)
        (var keys_work <ptr u64>)
        (var ids_work <ptr i64>)
        (var stack <ptr i64>)
        (var top i64)
        (var counts <ptr u32>)
        (var lo i64)
        (var hi i64)
        (var depth i64)
        (var desc bool)) -> i64
    (block
      (var n = (- hi lo))
      (var at = (* lo 8))
      (var sorted = (call sr_keyed_sort
        (cast (+ (cast keys i64) at) <ptr u64>)
        (cast (+ (cast ids i64) at) <ptr i64>)
        (cast (+ (cast keys_work i64) at) <ptr u64>)
        (cast (+ (cast ids_work i64) at) <ptr i64>)
        counts n 64 desc))
      (var next = (+ depth 7))
      (var a = 0)
      (while (< a n)
        (block
          (var key = (index sorted a))
          (var b = (+ a 1))
          (while (&& (< b n) (== (index sorted b) key))
            (block (= b (+ b 1))))
          (if (&& (== (& key (: 255 u64)) (: 8 u64)) (> (- b a) 1))
            (block
              ;; McIlroy et al. 1993, section 3: cutoffs of 10 to 50 work well, the value is not
              ;; critical. 32 is not tuned; it also bounds the stack in sr_string_sort.
              (if (<= (- b a) 32)
                (block
                  (call sr_string_insertion store column_idx ids (+ lo a) (+ lo b) next desc))
                (block
                  (= stack [top] (+ lo a))
                  (= stack [(+ top 1)] (+ lo b))
                  (= stack [(+ top 2)] next)
                  (= top (+ top 3))))))
          (= a b)))
      (return top)))

  ;; Stable sort of ids[0, n) with their first chunk keys in work[0, n). work has stride
  ;; slots each for the keys, their scatter copy, the scattered ids and the stack, whose
  ;; runs are disjoint and longer than 32, so it never holds more than stride / 11 slots.
  (fun sr_string_sort
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var ids <ptr i64>)
        (var work <ptr u64>)
        (var stride i64)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      ;; The same insertion cutoff as in sr_string_sort_range.
      (if (<= n 32)
        (block
          (call sr_string_insertion store column_idx ids 0 n 0 desc)
          (return)))
      (var keys = work)
      (var keys_work = (cast (+ (cast work i64) (* stride 8)) <ptr u64>))
      (var ids_work = (cast (+ (cast work i64) (* stride 16)) <ptr i64>))
      (var stack = (cast (+ (cast work i64) (* stride 24)) <ptr i64>))
      (var top = (call sr_string_sort_range store column_idx ids keys keys_work ids_work
        stack 0 counts 0 n 0 desc))
      (while (> top 0)
        (block
          (= top (- top 3))
          (var lo = (index stack top))
          (var hi = (index stack (+ top 1)))
          (var depth = (index stack (+ top 2)))
          (var i = lo)
          (while (< i hi)
            (block
              (= keys [i] (call sr_string_key store column_idx (index ids i) depth))
              (= i (+ i 1))))
          (= top (call sr_string_sort_range store column_idx ids keys keys_work ids_work
            stack top counts lo hi depth desc))))))

  ;; Entry: stable sort of row_ids[0, n) by one string column. `work` must hold 32 * n
  ;; bytes.
  (fun sort_string_rowids
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr u64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (var i = 0)
      (while (< i n)
        (block
          (= work [i] (call sr_string_key store column_idx (index row_ids i) 0))
          (= i (+ i 1))))
      (call sr_string_sort store column_idx row_ids work n counts n desc)))

  ;; NULL rows keep their input order at the chosen end, as in sort_fixed_rowids_nullable;
  ;; only the valid rows are sorted.
  (fun sort_string_rowids_nullable
       ((var store <ptr TRowSet>)
        (var column_idx i64)
        (var row_ids <ptr i64>)
        (var work <ptr u64>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool)
        (var nulls_first bool))
    (block
      ;; Valid rows go to the front of ids_work, NULL rows to its back.
      (var ids_work = (cast (+ (cast work i64) (* n 16)) <ptr i64>))
      (var valid = 0)
      (var nulls = 0)
      (var i = 0)
      (while (< i n)
        (block
          (var row = (index row_ids i))
          (if (call sr_row_valid store row column_idx)
            (block
              (= work [valid] (call sr_string_key store column_idx row 0))
              (= ids_work [valid] row)
              (= valid (+ valid 1)))
            (block
              (= nulls (+ nulls 1))
              (= ids_work [(- n nulls)] row)))
          (= i (+ i 1))))

      (var valid_base = 0)
      (var null_base = valid)
      (if nulls_first
        (block
          (= valid_base nulls)
          (= null_base 0)))
      (= i 0)
      (while (< i valid)
        (block
          (= row_ids [(+ valid_base i)] (index ids_work i))
          (= i (+ i 1))))
      (= i 0)
      (while (< i nulls)
        (block
          (= row_ids [(+ null_base i)] (index ids_work (- (- n 1) i)))
          (= i (+ i 1))))
      (var valid_ids = (cast (+ (cast row_ids i64) (* valid_base 8)) <ptr i64>))
      (call sr_string_sort store column_idx valid_ids work n counts valid desc)))
)
