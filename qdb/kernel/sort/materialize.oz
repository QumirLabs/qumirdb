(block
  (pragma language overloads)

  (fun sort_materialize_record_owner
       ((var out <ref TRowSet>) (var owner_idx i64) (var ptr <ptr i8>))
    (block
      (var owners = (cast (field out Private) <ptr i64>))
      (= owners [owner_idx] (cast ptr i64))))

  (fun sort_materialize_begin
       ((var column_count i64)
        (var owned_ptr_count i64)
        (var n i64)
        (var out <ref TRowSet>)) -> <ptr TColumn>
    (block
      (var alloc_column_count = column_count)
      (if (< alloc_column_count (: 1 i64))
        (block (= alloc_column_count (: 1 i64))))
      (var owners =
        (cast (call qdb_alloc (* (+ owned_ptr_count (: 2 i64)) (: 8 i64)))
              <ptr i64>))
      ;; 56 is sizeof(TColumn): oz has no sizeof, the static_assert in qdb/io/io.h guards it.
      (var columns =
        (cast (call qdb_alloc (* alloc_column_count (: 56 i64)))
              <ptr TColumn>))
      (= owners [(: 0 i64)] owned_ptr_count)
      (= owners [(: 1 i64)] (cast columns i64))
      ;; No taken inputs (DestroyKernelOwnedRowSet).
      (= owners [(+ owned_ptr_count (: 1 i64))] (: 0 i64))
      (field_assign out Columns columns)
      (field_assign out ColumnCount column_count)
      (field_assign out RowCount n)
      (field_assign out Selection (cast (: 0 i64) <ptr u8>))
      (field_assign out Destroy (cast (: 0 i64) <ptr i64>))
      (field_assign out Private owners)
      (field_assign out RefCount (: 1 i64))
      (return columns)))

  (fun sort_materialize_mask_bytes ((var n i64)) -> i64
    (block
      (return (>> (+ n (: 7 i64)) (: 3 i64)))))

  (fun sort_materialize_fixed_column [Value]
       ((var store <ptr TRowSet>)
        (var row_ids <ptr i64>)
        (var start i64)
        (var n i64)
        (var src_col_idx i64)
        (var out_col <ref TColumn>)
        (var out <ref TRowSet>)
        (var data_owner_idx i64)
        (var mask_owner_idx i64)
        (var value_bytes i64)
        (var type_witness <ptr Value>))
    (block
      (var data =
        (cast (call qdb_alloc (* n value_bytes))
              <ptr Value>))
      (var mask =
        (cast (call qdb_alloc (call sort_materialize_mask_bytes n)) <ptr u8>))
      (call sort_materialize_record_owner out data_owner_idx (cast data <ptr i8>))
      (call sort_materialize_record_owner out mask_owner_idx (cast mask <ptr i8>))
      (field_assign out_col Data (cast data <ptr i8>))
      (field_assign out_col DataBitOffset (: 0 i32))
      (field_assign out_col Mask mask)
      (field_assign out_col MaskBitOffset (: 0 i32))
      (field_assign out_col Offsets (cast (: 0 i64) <ptr i64>))
      (field_assign out_col OffsetWidth (: 0 u8))

      (var i i64)
      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row_id = (index row_ids (+ start i)))
          (var valid = (call sr_row_valid store row_id src_col_idx))
          (call qdb_bitmap_set_valid mask i valid)
          (if valid
            (block
              (= data [i]
                 (call sr_load_fixed_key store row_id src_col_idx type_witness)))
            (block
              (= data [i] (cast (: 0 i64) Value))))
          (= i (+ i (: 1 i64)))))))

  (fun sort_materialize_binint_column
       ((var store <ptr TRowSet>)
        (var row_ids <ptr i64>)
        (var start i64)
        (var n i64)
        (var src_col_idx i64)
        (var out_col <ref TColumn>)
        (var out <ref TRowSet>)
        (var data_owner_idx i64)
        (var mask_owner_idx i64))
    (block
      (var data =
        (cast (call qdb_alloc (* n (: 16 i64)))
              <ptr BinInt>))
      (var mask =
        (cast (call qdb_alloc (call sort_materialize_mask_bytes n)) <ptr u8>))
      (call sort_materialize_record_owner out data_owner_idx (cast data <ptr i8>))
      (call sort_materialize_record_owner out mask_owner_idx (cast mask <ptr i8>))
      (field_assign out_col Data (cast data <ptr i8>))
      (field_assign out_col DataBitOffset (: 0 i32))
      (field_assign out_col Mask mask)
      (field_assign out_col MaskBitOffset (: 0 i32))
      (field_assign out_col Offsets (cast (: 0 i64) <ptr i64>))
      (field_assign out_col OffsetWidth (: 0 u8))

      (var zero =
        (cast (struct ((V (: 0 i128)))) BinInt))
      (var witness = (cast (: 0 i64) <ptr BinInt>))
      (var i i64)
      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row_id = (index row_ids (+ start i)))
          (var valid = (call sr_row_valid store row_id src_col_idx))
          (call qdb_bitmap_set_valid mask i valid)
          (if valid
            (block
              (= data [i]
                 (call sr_load_fixed_key store row_id src_col_idx witness)))
            (block
              (= data [i] zero)))
          (= i (+ i (: 1 i64)))))))

  (fun sort_materialize_bool_column
       ((var store <ptr TRowSet>)
        (var row_ids <ptr i64>)
        (var start i64)
        (var n i64)
        (var src_col_idx i64)
        (var out_col <ref TColumn>)
        (var out <ref TRowSet>)
        (var data_owner_idx i64)
        (var mask_owner_idx i64))
    (block
      (var byte_count = (call sort_materialize_mask_bytes n))
      (var data = (cast (call qdb_alloc byte_count) <ptr u8>))
      (var mask = (cast (call qdb_alloc byte_count) <ptr u8>))
      (call sort_materialize_record_owner out data_owner_idx (cast data <ptr i8>))
      (call sort_materialize_record_owner out mask_owner_idx (cast mask <ptr i8>))
      (field_assign out_col Data (cast data <ptr i8>))
      (field_assign out_col DataBitOffset (: 0 i32))
      (field_assign out_col Mask mask)
      (field_assign out_col MaskBitOffset (: 0 i32))
      (field_assign out_col Offsets (cast (: 0 i64) <ptr i64>))
      (field_assign out_col OffsetWidth (: 0 u8))

      (var i i64)
      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row_id = (index row_ids (+ start i)))
          (var valid = (call sr_row_valid store row_id src_col_idx))
          (call qdb_bitmap_set_valid mask i valid)
          (if valid
            (block
              (var value = (call sr_load_bool_key store row_id src_col_idx))
              (call qdb_bitmap_set_valid data i (!= value (: 0 u8))))
            (block
              (call qdb_bitmap_set_valid data i #f)))
          (= i (+ i (: 1 i64)))))))

  (fun sort_materialize_string_column
       ((var store <ptr TRowSet>)
        (var row_ids <ptr i64>)
        (var start i64)
        (var n i64)
        (var src_col_idx i64)
        (var out_col <ref TColumn>)
        (var out <ref TRowSet>)
        (var offsets_owner_idx i64)
        (var data_owner_idx i64)
        (var mask_owner_idx i64))
    (block
      (var offsets =
        (cast (call qdb_alloc (* (+ n (: 1 i64)) (: 8 i64))) <ptr i64>))
      (var mask =
        (cast (call qdb_alloc (call sort_materialize_mask_bytes n)) <ptr u8>))
      (call sort_materialize_record_owner out offsets_owner_idx (cast offsets <ptr i8>))
      (call sort_materialize_record_owner out mask_owner_idx (cast mask <ptr i8>))
      (= offsets [(: 0 i64)] (: 0 i64))

      (var i i64)
      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row_id = (index row_ids (+ start i)))
          (var len i64)
          (= len (: 0 i64))
          (if (call sr_row_valid store row_id src_col_idx)
            (block
              (var src_col = (call sr_column store row_id src_col_idx))
              (= len (call sr_col_size src_col (call sr_row_index row_id)))))
          (= offsets [(+ i (: 1 i64))] (+ (index offsets i) len))
          (= i (+ i (: 1 i64)))))

      (var data =
        (cast (call qdb_alloc (index offsets n)) <ptr u8>))
      (call sort_materialize_record_owner out data_owner_idx (cast data <ptr i8>))
      (field_assign out_col Data (cast data <ptr i8>))
      (field_assign out_col DataBitOffset (: 0 i32))
      (field_assign out_col Mask mask)
      (field_assign out_col MaskBitOffset (: 0 i32))
      (field_assign out_col Offsets offsets)
      (field_assign out_col OffsetWidth (: 8 u8))

      (= i (: 0 i64))
      (while (< i n)
        (block
          (var row_id = (index row_ids (+ start i)))
          (var valid = (call sr_row_valid store row_id src_col_idx))
          (call qdb_bitmap_set_valid mask i valid)
          (if valid
            (block
              (var src_col = (call sr_column store row_id src_col_idx))
              (var row = (call sr_row_index row_id))
              (var begin = (call sr_col_begin src_col row))
              (var len = (call sr_col_size src_col row))
              (var dst =
                (cast (+ (cast data i64) (index offsets i)) <ptr u8>))
              (var src =
                (cast (+ (cast (field src_col Data) i64) begin) <ptr u8>))
              (var copied i64)
              (= copied (call qdb_string_copy_bytes dst src len))))
          (= i (+ i (: 1 i64)))))))
)
