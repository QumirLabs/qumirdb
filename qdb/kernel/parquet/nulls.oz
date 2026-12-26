(block
  (pragma language overloads)

  ;; The NULL rows of a Parquet column. A row has a value when its definition
  ;; level is max_def; a page stores the values without the NULL rows. Levels are
  ;; i16 from Arrow and u32 from decode.oz. NULLs fall at random, so a branch per
  ;; row would mispredict: a comparison is cast instead, true to -1, which is both
  ;; a mask of all ones and a step of the count of values.

  (fun pq_set_bit ((var bitmap <ptr u8>) (var at i64) (var value i64)) (attrs inline)
    (block
      (var byte = (>> at 3))
      (var bit = (<< 1 (& at 7)))
      (var old = (cast (index bitmap byte) i64))
      (if (!= value 0)
        (block (= bitmap [byte] (cast (| old bit) u8)))
        (block (= bitmap [byte] (cast (& old (^ bit 255)) u8))))))

  ;; Writes the validity bits of rows [row, row + n) and returns how many
  ;; are valid.
  (fun pq_write_mask [L] ((var mask <ptr u8>) (var row i64) (var levels <ptr L>)
                          (var n i64) (var max_def L)) -> i64
    (block
      (var valid = 0)
      (var i = 0)
      (while (< i n)
        (block
          (if (&& (== (& (+ row i) 7) 0) (<= (+ i 32) n))
            (block
              (var offset = (* i (call builtin::sizeof levels)))
              (var lanes = (cast (+ (cast levels i64) offset) <ptr <vec L 32>>))
              (var bytes = (cast (+ (cast mask i64) (>> (+ row i) 3)) <ptr <vec u8 4>>))
              (var present = (call builtin::movemask (== (index lanes 0) max_def)))
              (= bytes [0] (bitcast present <vec u8 4>))
              (= valid (+ valid (cast (call builtin::ctpop present) i64)))
              (= i (+ i 32)))
            (block
              (var present = (if (== (index levels i) max_def) 1 0))
              (call pq_set_bit mask (+ row i) present)
              (= valid (+ valid present))
              (= i (+ i 1))))))
      (return valid)))

  ;; The value of a row, or zero for a NULL row. A 16-byte value is a vector, as
  ;; the browser's buffers are aligned to 8 bytes only.
  (fun pq_value_or_zero [T] ((var value T) (var present bool)) -> T (attrs inline)
    (block
      (return (& value (cast present T)))))

  (fun pq_value_or_zero [(const N i64)] ((var value <vec u64 N>) (var present bool)) -> <vec u64 N>
       (attrs inline)
    (block
      (return (& value (cast present u64)))))

  (fun pq_spread_values [T L] ((var values <ptr T>) (var valid i64) (var levels <ptr L>)
                               (var n i64) (var max_def L))
    (block
      (var i = n)
      (while (> valid 0)
        (block
          (= i (- i 1))
          (= values [i] (index values (- valid 1)))
          (= valid (+ valid (cast (== (index levels i) max_def) i64)))))
      (= i 0)
      (while (< i n)
        (block
          (= values [i] (call pq_value_or_zero (index values i) (== (index levels i) max_def)))
          (= i (+ i 1))))))

  ;; The values of n rows, `width` bytes each, were decoded densely into the first
  ;; `valid` slots: moves each to its row, back to front, and zeroes the NULL rows.
  (fun pq_spread_fixed [L] ((var values <ptr u8>) (var width i64) (var valid i64) (var levels <ptr L>)
                            (var n i64) (var max_def L))
    (block
      (if (== width 1)
        (block (call pq_spread_values values valid levels n max_def)))
      (if (== width 2)
        (block (call pq_spread_values (cast values <ptr u16>) valid levels n max_def)))
      (if (== width 4)
        (block (call pq_spread_values (cast values <ptr u32>) valid levels n max_def)))
      (if (== width 8)
        (block (call pq_spread_values (cast values <ptr u64>) valid levels n max_def)))
      (if (== width 16)
        (block (call pq_spread_values (cast values <ptr <vec u64 2>>) valid levels n max_def)))))

  ;; Stores the dictionary entry of each of n rows, from the dense indices of the
  ;; rows that have a value. A NULL row, or one with a zero byte in the selection
  ;; (if not null), takes entries[-1], which holds zero.
  (fun pq_store_indexed [T] ((var entries <ptr T>) (var indices <ptr i32>) (var levels <ptr i16>)
                             (var n i64) (var max_def i16) (var selection <ptr u8>) (var out <ptr T>))
    (block
      (var all = (== (cast selection i64) 0))
      (var next = 0)
      (var i = 0)
      (while (< i n)
        (block
          (var valid = (cast (== (index levels i) max_def) i64))
          (var stored = (if all valid (& valid (cast (!= (index selection i) (: 0 u8)) i64))))
          (= out [i] (index entries (| (cast (index indices next) i64) (^ stored -1))))
          (= next (- next valid))
          (= i (+ i 1))))))

  ;; ---- Entry points of the native scan (qdb/io/parquet/column_scan.cpp) ----

  (fun qdb_parquet_write_mask ((var mask <ptr u8>) (var row i64) (var levels <ptr i16>)
                               (var n i64) (var max_def i64)) -> i64
    (block
      (return (call pq_write_mask mask row levels n (cast max_def i16)))))

  (fun qdb_parquet_spread ((var values <ptr u8>) (var width i64) (var valid i64)
                           (var levels <ptr i16>) (var n i64) (var max_def i64))
    (block
      (call pq_spread_fixed values width valid levels n (cast max_def i16))))

  (fun qdb_parquet_store_indexed ((var entries <ptr u8>) (var width i64) (var indices <ptr i32>)
                                  (var levels <ptr i16>) (var n i64) (var max_def i64)
                                  (var selection <ptr u8>) (var out <ptr u8>))
    (block
      (var level = (cast max_def i16))
      (if (== width 1)
        (block (call pq_store_indexed entries indices levels n level selection out)))
      (if (== width 2)
        (block
          (call pq_store_indexed (cast entries <ptr u16>) indices levels n level selection
                (cast out <ptr u16>))))
      (if (== width 4)
        (block
          (call pq_store_indexed (cast entries <ptr u32>) indices levels n level selection
                (cast out <ptr u32>))))
      (if (== width 8)
        (block
          (call pq_store_indexed (cast entries <ptr u64>) indices levels n level selection
                (cast out <ptr u64>))))
      (if (== width 16)
        (block
          (call pq_store_indexed (cast entries <ptr <vec u64 2>>) indices levels n level selection
                (cast out <ptr <vec u64 2>>)))))))
