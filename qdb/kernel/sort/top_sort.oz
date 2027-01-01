(block
  (pragma language overloads)

  ;; The top-sort of kernel/state/sort.oz. It calls functions the query's program
  ;; makes: qdb_top_sort_temp_before_state, sort_materialize_row_ids, heap_less.

  ;; Picks the first limit rows of the kept rows and of the sorted row ids of a
  ;; batch: pick_src 0 and the kept row, or 1 and the batch row. Returns their count.
  (fun qdb_top_sort_merge_picks
       ((var state <ptr TRowSet>)
        (var batch <ptr TRowSet>)
        (var temp_row_ids <ptr i64>)
        (var temp_n i64)
        (var pick_src <ptr u8>)
        (var pick_idx <ptr u32>)
        (var limit i64)) -> i64
    (block
      (var state_rs = (index state 0))
      (var state_n = (field state_rs RowCount))
      (var left = 0)
      (var right = 0)
      (var out = 0)
      (while (&& (< out limit) (|| (< left state_n) (< right temp_n)))
        (block
          (var take_batch = (< right temp_n))
          (var row = 0)
          (if take_batch
            (block
              (= row (& (index temp_row_ids right) 0xFFFFFFFF))
              (if (< left state_n)
                (block
                  (= take_batch (call qdb_top_sort_temp_before_state state batch left row))))))
          (if take_batch
            (block
              (= pick_src [out] (: 1 u8))
              (= pick_idx [out] (cast row u32))
              (= right (+ right 1)))
            (block
              (= pick_src [out] (: 0 u8))
              (= pick_idx [out] (cast left u32))
              (= left (+ left 1))))
          (= out (+ out 1))))
      (return out)))

  ;; The rest of sort_update once the batch's row ids are sorted: gathers the
  ;; picked rows of both into out_rowset.
  (fun qdb_top_sort_merge
       ((var state <ptr TRowSet>)
        (var batch <ptr TRowSet>)
        (var row_ids <ptr i64>)
        (var n i64)
        (var pick_src <ptr u8>)
        (var pick_idx <ptr u32>)
        (var limit i64)
        (var out_rowset <ref TRowSet>)) -> i64
    (block
      (var out_count = (call qdb_top_sort_merge_picks state batch row_ids n pick_src pick_idx limit))
      (if (<= out_count 0)
        (block (return 0)))
      (var materialize_store =
        (cast (call qdb_alloc (* 2 (call builtin::sizeof (cast 0 <ptr TRowSet>)))) <ptr TRowSet>))
      (= materialize_store [0] (index state 0))
      (= materialize_store [1] (index batch 0))
      (var i = 0)
      (while (< i out_count)
        (block
          (= row_ids [i] (| (<< (cast (index pick_src i) i64) 32) (cast (index pick_idx i) i64)))
          (= i (+ i 1))))
      (var materialized = (call sort_materialize_row_ids materialize_store row_ids 0 out_count out_rowset))
      (call qdb_free (cast materialize_store <ptr i8>))
      (return materialized)))

  (fun sort_select
       ((var store <ptr TRowSet>)
        (var row_ids <ptr i64>)
        (var size i64)
        (var limit i64)) -> i64
    (block
      (return (call heap_top_k row_ids size limit store))))
)
